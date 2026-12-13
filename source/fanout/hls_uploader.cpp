// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Pat Carter

#include "fanout/hls_uploader.h"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "httplib.h"

// An hls output PUTs to an https ingest, so the TLS build flag is not
// optional here: without it httplib throws the moment it dials one and the
// session dies on its output thread. Catch the misconfiguration at build time.
#if !defined(CPPHTTPLIB_OPENSSL_SUPPORT)
#error "hls_uploader.cpp needs CPPHTTPLIB_OPENSSL_SUPPORT: build with OpenSSL (libssl-dev) so https ingests can be dialled"
#endif

namespace
{
namespace fs = std::filesystem;

constexpr std::string_view k_segment_suffix = ".ts";
// The content type of an MPEG-TS segment. The ingest reads the bytes, not the
// header, but a PUT with no body type is a needless protocol deviation.
constexpr std::string_view k_segment_content_type = "video/mp2t";

struct segment
{
  std::uint64_t index = 0;
  fs::path path;
};

// `00042.ts` -> 42. Anything else in the spool directory is not a segment this
// uploader wrote (splitmuxsink's temporary file, a stray editor backup) and is
// ignored rather than published.
auto parse_segment_index(const std::string& name, std::uint64_t& out) -> bool
{
  const std::string_view view {name};
  if (view.size() <= k_segment_suffix.size()
      || view.substr(view.size() - k_segment_suffix.size())
          != k_segment_suffix)
  {
    return false;
  }
  const std::string_view digits =
      view.substr(0, view.size() - k_segment_suffix.size());
  std::uint64_t value = 0;
  for (const char chr : digits) {
    if (chr < '0' || chr > '9') {
      return false;
    }
    value = value * 10 + static_cast<std::uint64_t>(chr - '0');
  }
  out = value;
  return true;
}

// The segments that are complete and ready to publish, oldest first.
//
// splitmuxsink writes `%05d.ts` in order and opens the next file when a
// fragment ends, so the highest-numbered file is the one still being written:
// everything the ingest can accept is below it. Sorting is on the numeric index
// rather than the name, so a run long enough to reach a 6-digit index does not
// sort behind the 5-digit ones.
auto complete_segments(const std::string& dir) -> std::vector<segment>
{
  std::vector<segment> segments;
  std::error_code ec;
  fs::directory_iterator it {dir, ec};
  const fs::directory_iterator end;
  while (!ec && it != end) {
    std::error_code entry_ec;
    if (it->is_regular_file(entry_ec)) {
      segment seg;
      if (parse_segment_index(it->path().filename().string(), seg.index)) {
        seg.path = it->path();
        segments.push_back(std::move(seg));
      }
    }
    it.increment(ec);
  }
  std::ranges::sort(segments, {}, &segment::index);
  if (!segments.empty()) {
    segments.pop_back();
  }
  return segments;
}

auto read_file(const fs::path& path, std::string& out) -> bool
{
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  out.assign(std::istreambuf_iterator<char>(in),
             std::istreambuf_iterator<char>());
  return !in.bad();
}

// The ingest base URL splits into the origin httplib::Client dials and the
// request target every PUT repeats. Both halves come from the operator's URL
// verbatim: the query carries the ingest's own auth parameters, and rewriting
// or re-encoding it would break them.
auto split_base_url(const std::string& url,
                    std::string& origin,
                    std::string& target) -> bool
{
  const std::size_t scheme = url.find("://");
  if (scheme == std::string::npos) {
    return false;
  }
  const std::size_t slash = url.find('/', scheme + 3);
  origin = (slash == std::string::npos) ? url : url.substr(0, slash);
  target = (slash == std::string::npos) ? std::string {} : url.substr(slash);
  return !origin.empty();
}
}  // namespace

hls_uploader::hls_uploader(std::string base_url,
                           std::string spool_dir,
                           std::atomic<uint64_t>* bytes_published,
                           std::atomic<uint64_t>* frames_published,
                           publish_fn on_publish,
                           log_fn log,
                           timing time)
    : m_base_url(std::move(base_url))
    , m_spool(std::move(spool_dir))
    , m_bytes(bytes_published)
    , m_frames(frames_published)
    , m_on_publish(std::move(on_publish))
    , m_log(std::move(log))
    , m_time(time)
{
  std::string origin;
  if (!split_base_url(m_base_url, origin, m_target)) {
    fail("hls: unusable ingest URL (no scheme)");
    return;
  }
  // httplib reports an unsupported scheme by throwing, and a build without
  // OpenSSL cannot dial https at all: that is a failed attempt with a reason,
  // not a process that terminates on the output's thread.
  try {
    m_client = std::make_unique<httplib::Client>(origin);
  } catch (const std::exception& ex) {
    fail(std::format("hls: cannot dial the ingest ({})", ex.what()));
    return;
  }
  m_client->set_connection_timeout(m_time.put_timeout);
  m_client->set_read_timeout(m_time.put_timeout);
  m_client->set_write_timeout(m_time.put_timeout);
  // One PUT per segment, minutes apart: a pooled connection would only add a
  // stale-socket failure mode to a request that is idempotent on its own.
  m_client->set_keep_alive(false);
}

hls_uploader::~hls_uploader()
{
  stop();
}

void hls_uploader::start()
{
  if (m_thread.joinable() || failed()) {
    return;
  }
  m_thread = std::thread([this]() -> void { run(); });
}

void hls_uploader::stop()
{
  m_stop.store(true, std::memory_order_relaxed);
  if (m_thread.joinable()) {
    m_thread.join();
  }
}

auto hls_uploader::last_error() const -> std::string
{
  std::lock_guard<std::mutex> guard(m_mutex);
  return m_last_error_text;
}

auto hls_uploader::request_target(const std::string& segment_name) const
  -> std::string
{
  std::string target = m_target.empty() ? std::string {"/"} : m_target;

  // YouTube Studio's HLS ingest URL is handed out with an empty `file=`
  // parameter already present (.../http_upload_hls?...&copy=...&file=), and the
  // per-segment upload is meant to fill that parameter in. Appending a second
  // `&file=` leaves the value after an empty one, so Google reads the empty
  // first and the segment lands under no name: the PUT returns 2xx but nothing
  // ever plays. Replace the value of an existing `file=` parameter instead; only
  // when there is none is one appended. Only a query parameter is matched, and
  // only at the start of the query or after an `&`, so a path or another
  // parameter's value that merely contains "file=" is untouched.
  static constexpr std::string_view k_key = "file=";
  std::size_t key = std::string::npos;
  if (std::size_t q = target.find('?'); q != std::string::npos) {
    key = target.find(k_key, q);
    while (key != std::string::npos && key != q + 1 && target[key - 1] != '&') {
      key = target.find(k_key, key + k_key.size());
    }
  }
  if (key != std::string::npos) {
    const std::size_t value_begin = key + k_key.size();
    const std::size_t value_end = target.find('&', value_begin);
    target.replace(value_begin,
                   value_end == std::string::npos ? std::string::npos
                                                   : value_end - value_begin,
                   segment_name);
    return target;
  }
  target.push_back(target.find('?') == std::string::npos ? '?' : '&');
  target += k_key;
  target += segment_name;
  return target;
}

void hls_uploader::schedule_retry(std::chrono::steady_clock::time_point now,
                                  std::string reason)
{
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    m_last_error_text = std::move(reason);
  }
  if (m_log) {
    m_log(last_error());
  }
  if (m_backoff == std::chrono::milliseconds::zero()) {
    m_backoff = m_time.backoff_initial;
  } else {
    m_backoff = std::min(m_backoff * 2, m_time.backoff_cap);
  }
  m_next_attempt = now + m_backoff;
}

void hls_uploader::fail(std::string reason)
{
  {
    std::lock_guard<std::mutex> guard(m_mutex);
    m_last_error_text = std::move(reason);
  }
  m_failed.store(true, std::memory_order_relaxed);
  if (m_log) {
    m_log(last_error());
  }
}

// The two windows that end the attempt. Both run only while a complete segment
// is waiting to upload: an idle spool (the segmenter has not finished the next
// fragment, or the ingest is simply keeping up) is not a stall, and failing on
// it tore a healthy pipeline down between segments. The windows are measured
// from the last accepted segment, so an ingest that answers a burst of 5xx and
// then recovers resets them on the next 2xx rather than being torn down: the
// retry ladder spaces attempts at most backoff_cap apart, well inside
// stall_window, so a reachable-but-busy ingest is retried, not rebuilt.
auto hls_uploader::check_watchdogs(std::chrono::steady_clock::time_point now,
                                   bool has_backlog) -> bool
{
  if (m_watch_started == std::chrono::steady_clock::time_point {}) {
    return false;  // nothing has been produced yet: idle, not stalled
  }
  if (!has_backlog) {
    // The uploader has drained everything the segmenter has written. Whatever
    // it accepted last, there is nothing waiting now, so a quiet window is the
    // output keeping up, not the ingest having stopped. Rebase the clock so a
    // fresh backlog starts its own window rather than inheriting an idle gap.
    m_last_ok = now;
    return false;
  }
  if (!m_published.load(std::memory_order_relaxed)) {
    if (now - m_watch_started > m_time.connect_window) {
      fail("hls: the ingest accepted no segment within the connect window");
      return true;
    }
    return false;
  }
  if (now - m_last_ok > m_time.stall_window) {
    fail("hls: the ingest stopped accepting segments");
    return true;
  }
  return false;
}

void hls_uploader::poll_once()
{
  if (failed()) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();

  const std::vector<segment> ready = complete_segments(m_spool);
  if (!ready.empty()
      && m_watch_started == std::chrono::steady_clock::time_point {})
  {
    m_watch_started = now;
    m_last_ok = now;
  }
  if (check_watchdogs(now, !ready.empty())) {
    return;
  }
  if (ready.empty() || now < m_next_attempt) {
    return;
  }

  const segment& head = ready.front();
  const std::string name = head.path.filename().string();
  std::string body;
  if (!read_file(head.path, body)) {
    // Half-written or rotated away between the scan and the read: leave it for
    // the next pass rather than failing a segment that may be fine by then.
    schedule_retry(now, std::format("hls: segment {} is unreadable", name));
    return;
  }

  httplib::Result res;
  try {
    res = m_client->Put(
        request_target(name).c_str(), body, k_segment_content_type.data());
  } catch (const std::exception& ex) {
    schedule_retry(now, std::format("hls: PUT {} failed: {}", name, ex.what()));
    return;
  }
  if (!res) {
    schedule_retry(now,
                   std::format("hls: PUT {} failed: {}",
                               name,
                               httplib::to_string(res.error())));
    return;
  }
  if (res->status >= 200 && res->status < 300) {
    std::error_code ec;
    fs::remove(head.path, ec);
    if (m_bytes != nullptr) {
      m_bytes->fetch_add(body.size(), std::memory_order_relaxed);
    }
    if (m_frames != nullptr) {
      m_frames->fetch_add(1, std::memory_order_relaxed);
    }
    m_uploaded.fetch_add(1, std::memory_order_relaxed);
    m_last_ok = now;
    m_backoff = std::chrono::milliseconds::zero();
    m_next_attempt = std::chrono::steady_clock::time_point {};
    if (!m_published.exchange(true, std::memory_order_relaxed)) {
      if (m_log) {
        m_log(std::format("hls: the ingest accepted the first segment ({})",
                          name));
      }
      if (m_on_publish) {
        m_on_publish();
      }
    }
    return;
  }
  // Every other answer is retried: an hls ingest has no terminal code (a wrong
  // URL is a 4xx an operator fixes by re-posting /start, and the watchdogs end
  // the attempt in the meantime if nothing is ever accepted).
  schedule_retry(now,
                 std::format("hls: PUT {} rejected with HTTP {}", name,
                             res->status));
}

void hls_uploader::run()
{
  while (!m_stop.load(std::memory_order_relaxed)) {
    poll_once();
    const auto deadline = std::chrono::steady_clock::now() + m_time.poll;
    while (!m_stop.load(std::memory_order_relaxed)
           && std::chrono::steady_clock::now() < deadline)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
}
