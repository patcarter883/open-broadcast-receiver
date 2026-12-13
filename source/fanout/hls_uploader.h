// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Pat Carter

#ifndef OPEN_BROADCAST_RECEIVER_SOURCE_FANOUT_HLS_UPLOADER_H
#define OPEN_BROADCAST_RECEIVER_SOURCE_FANOUT_HLS_UPLOADER_H

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace httplib
{
class Client;
}  // namespace httplib

// hls_uploader — the publishing half of an `hls` output.
//
// The output's pipeline ends in splitmuxsink, which writes 2 s MPEG-TS segments
// into a per-output spool directory. This is their consumer: a dedicated thread
// that hands the oldest complete segment to the ingest with one HTTP PUT
// (`<base-url>` + `&file=<segment-name>`), in name order — an ingest
// reassembles the playlist in arrival order — and deletes the file once the
// ingest answers 2xx.
//
// The segment files are the whole interface to GStreamer, so the publishing
// path has no pipeline state of its own: it can be driven against a plain HTTP
// server (test/source/hls_uploader_test.cpp) and it outlives nothing, because a
// failed attempt destroys it along with the pipeline that wrote the segments.
//
// Failure classes: a request that fails or is answered with a non-2xx is
// retried forever on the 1 s -> x2 -> 30 s ladder (an ingest outage must ride
// out, exactly like every other output). Two watchdogs end the attempt instead,
// so the worker rebuilds this output alone: no 2xx within the connect window
// before the first publish, and no 2xx within the stall window after it.
class hls_uploader
{
public:
  // The first accepted segment retires the connect window for this attempt
  // (output::confirm_publish). Called once, on the uploader's own thread.
  using publish_fn = std::function<void()>;
  using log_fn = std::function<void(const std::string&)>;

  // Every interval is injectable so a test runs the shipped code at test speed
  // rather than sleeping through production windows.
  struct timing
  {
    std::chrono::milliseconds poll {100};           // spool scan period
    std::chrono::milliseconds put_timeout {5000};   // one segment, whole request
    // The two windows bound how long a *waiting backlog* may go unaccepted.
    // They are sized to comfortably outlast the retry ladder below: an ingest
    // that answers a burst of 5xx is reachable and being retried, not wedged,
    // so the ladder (which spaces attempts up to backoff_cap apart) must be
    // able to finish and succeed before either window elapses. A 2 s segment
    // with 15 000 kbps of media is one PUT; several can fail and recover
    // inside these budgets without the whole transcode pipeline being rebuilt.
    std::chrono::milliseconds connect_window {60'000};  // backlog unaccepted, never published
    std::chrono::milliseconds stall_window {45'000};    // backlog unaccepted, already publishing
    std::chrono::milliseconds backoff_initial {1000};
    // Capped low so the gap between retries stays far below stall_window and a
    // recovered ingest is retried promptly rather than after a 30 s wait.
    std::chrono::milliseconds backoff_cap {10000};
  };

  // `base_url` is the complete ingest URL (/start outputs[].url): scheme,
  // authority, path and the query that carries the ingest's auth parameters.
  // `bytes_published`/`frames_published` are the output's publish counters; a
  // segment counts as `frames`, its byte length as `bytes`.
  hls_uploader(std::string base_url,
               std::string spool_dir,
               std::atomic<uint64_t>* bytes_published,
               std::atomic<uint64_t>* frames_published,
               publish_fn on_publish,
               log_fn log,
               timing time);
  ~hls_uploader();
  hls_uploader(const hls_uploader&) = delete;
  auto operator=(const hls_uploader&) -> hls_uploader& = delete;

  void start();
  void stop();

  // One poll pass, on the calling thread: evaluate the watchdogs, then PUT the
  // oldest complete segment if the retry ladder allows it. Public so a test can
  // step the publisher deterministically.
  void poll_once();

  [[nodiscard]] auto failed() const noexcept -> bool
  {
    return m_failed.load(std::memory_order_relaxed);
  }
  [[nodiscard]] auto last_error() const -> std::string;
  [[nodiscard]] auto uploaded_segments() const noexcept -> uint64_t
  {
    return m_uploaded.load(std::memory_order_relaxed);
  }

private:
  void run();
  [[nodiscard]] auto request_target(const std::string& segment_name) const
      -> std::string;
  void schedule_retry(std::chrono::steady_clock::time_point now,
                      std::string reason);
  void fail(std::string reason);
  [[nodiscard]] auto check_watchdogs(
      std::chrono::steady_clock::time_point now, bool has_backlog) -> bool;

  std::string m_base_url;
  std::string m_target;  // path + query of m_base_url, repeated by every PUT
  std::string m_spool;
  std::atomic<uint64_t>* m_bytes = nullptr;
  std::atomic<uint64_t>* m_frames = nullptr;
  publish_fn m_on_publish;
  log_fn m_log;
  timing m_time;

  std::unique_ptr<httplib::Client> m_client;
  std::thread m_thread;
  std::atomic<bool> m_stop {false};
  std::atomic<bool> m_failed {false};
  std::atomic<bool> m_published {false};
  std::atomic<uint64_t> m_uploaded {0};

  mutable std::mutex m_mutex;  // guards m_last_error_text
  std::string m_last_error_text;

  // Watchdog clocks: the first segment the spool produced starts them (an
  // output with nothing to upload is idle, not stalled), and the last accepted
  // segment is what the stall window is measured from.
  std::chrono::steady_clock::time_point m_watch_started {};
  std::chrono::steady_clock::time_point m_last_ok {};
  std::chrono::steady_clock::time_point m_next_attempt {};
  std::chrono::milliseconds m_backoff {0};
};

#endif  // OPEN_BROADCAST_RECEIVER_SOURCE_FANOUT_HLS_UPLOADER_H
