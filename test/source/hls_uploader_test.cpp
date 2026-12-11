// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Pat Carter

// hls_uploader against a real HTTP server (cpp-httplib), driven one poll pass
// at a time so the ordering, the URL form and the retry/delete rules are
// asserted rather than inferred from timing.
//
// The ingest contract under test: segments go out oldest-first, each as
// `<base-url>?...&file=<segment>`, a 2xx deletes the file and counts it, a 5xx
// leaves it in place for the next attempt, and the first 2xx is what confirms
// the publish. Pure logic plus httplib — no GStreamer — so it runs in the
// tests-only lane.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>

#include "fanout/hls_uploader.h"

namespace
{
auto expect(bool cond, const char* what) -> void
{
  if (!cond) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    std::exit(1);
  }
}

struct recorded
{
  std::string target;
  std::string body;
};

struct test_server
{
  httplib::Server srv;
  std::mutex mutex;
  std::vector<recorded> requests;
  // Answers this many PUTs with 503 before accepting any again.
  std::atomic<int> reject_next {0};
  std::thread thread;
  int port = 0;

  auto start() -> bool
  {
    srv.Put("/http_upload_hls",
            [this](const httplib::Request& req, httplib::Response& res)
            {
              {
                std::lock_guard<std::mutex> guard(mutex);
                requests.push_back({req.target, req.body});
              }
              if (reject_next.load() > 0) {
                reject_next.fetch_sub(1);
                res.status = 503;
                return;
              }
              res.status = 200;
            });
    port = srv.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
      return false;
    }
    thread = std::thread([this]() -> void { srv.listen_after_bind(); });
    srv.wait_until_ready();
    return true;
  }

  auto stop() -> void
  {
    srv.stop();
    if (thread.joinable()) {
      thread.join();
    }
  }

  auto snapshot() -> std::vector<recorded>
  {
    std::lock_guard<std::mutex> guard(mutex);
    return requests;
  }

  auto clear() -> void
  {
    std::lock_guard<std::mutex> guard(mutex);
    requests.clear();
  }
};

auto write_segment(const std::filesystem::path& dir,
                   const std::string& name,
                   const std::string& body) -> void
{
  std::ofstream out(dir / name, std::ios::binary);
  out.write(body.data(), static_cast<std::streamsize>(body.size()));
}

// Zero backoff makes the retry ladder immediate; the watchdogs are parked far
// out so only the case under test can fail the uploader.
auto fast_timing() -> hls_uploader::timing
{
  hls_uploader::timing time;
  time.poll = std::chrono::milliseconds {5};
  time.put_timeout = std::chrono::seconds {2};
  time.connect_window = std::chrono::seconds {60};
  time.stall_window = std::chrono::seconds {60};
  time.backoff_initial = std::chrono::milliseconds {0};
  time.backoff_cap = std::chrono::milliseconds {0};
  return time;
}
}  // namespace

auto main() -> int
{
  test_server server;
  if (!server.start()) {
    std::fprintf(stderr, "FAIL: could not bind the test server\n");
    return 1;
  }

  std::error_code ec;
  const std::filesystem::path spool =
      std::filesystem::temp_directory_path(ec) / "obr-hls-uploader-test";
  std::filesystem::remove_all(spool, ec);
  std::filesystem::create_directories(spool, ec);
  expect(!ec, "spool directory created");

  const std::string base_url = "http://127.0.0.1:" + std::to_string(server.port)
      + "/http_upload_hls?key=secret123&bitrate=6000";

  std::atomic<uint64_t> bytes {0};
  std::atomic<uint64_t> frames {0};
  std::atomic<int> publishes {0};

  hls_uploader uploader(
      base_url,
      spool.string(),
      &bytes,
      &frames,
      [&publishes]() -> void { publishes.fetch_add(1); },
      [](const std::string& msg) -> void
      { std::fprintf(stderr, "  uploader: %s\n", msg.c_str()); },
      fast_timing());

  // Nothing produced yet: an idle spool is not a stalled uploader.
  uploader.poll_once();
  expect(!uploader.failed(), "an empty spool does not fail the uploader");

  // Three segments on disk, the highest still being written: only the two
  // below it are complete and publishable.
  write_segment(spool, "00000.ts", "segment-zero");
  write_segment(spool, "00001.ts", "segment-one");
  write_segment(spool, "00002.ts", "segment-two");

  uploader.poll_once();
  uploader.poll_once();

  std::vector<recorded> got = server.snapshot();
  expect(got.size() == 2, "two complete segments were PUT");
  expect(got[0].target
             == "/http_upload_hls?key=secret123&bitrate=6000&file=00000.ts",
         "the first PUT repeats the ingest query and names the segment");
  expect(got[1].target
             == "/http_upload_hls?key=secret123&bitrate=6000&file=00001.ts",
         "the second PUT follows it in name order");
  expect(got[0].body == "segment-zero" && got[1].body == "segment-one",
         "each PUT carries its segment's bytes");
  expect(!std::filesystem::exists(spool / "00000.ts")
             && !std::filesystem::exists(spool / "00001.ts"),
         "an accepted segment is deleted from the spool");
  expect(std::filesystem::exists(spool / "00002.ts"),
         "the segment still being written is left alone");
  expect(bytes.load() == 12 + 11, "accepted bytes are counted");
  expect(frames.load() == 2, "accepted segments are counted as frames");
  expect(publishes.load() == 1, "the first 2xx confirms the publish once");
  expect(!uploader.failed(), "a publishing uploader is not failed");

  // A rejected segment stays in the spool and is retried; the accept that
  // follows deletes it and does not confirm the publish a second time.
  server.clear();
  server.reject_next.store(1);
  write_segment(spool, "00003.ts", "segment-three");
  write_segment(spool, "00004.ts", "segment-four");

  uploader.poll_once();
  got = server.snapshot();
  expect(got.size() == 1
             && got[0].target.find("file=00002.ts") != std::string::npos,
         "the oldest complete segment is the one attempted");
  expect(std::filesystem::exists(spool / "00002.ts"),
         "a 5xx leaves the segment in the spool");
  expect(frames.load() == 2, "a rejected segment is not counted");
  expect(!uploader.failed(), "a 5xx alone does not end the attempt");

  uploader.poll_once();
  got = server.snapshot();
  expect(got.size() == 2
             && got[1].target.find("file=00002.ts") != std::string::npos,
         "the same segment is retried before any later one");
  expect(!std::filesystem::exists(spool / "00002.ts"),
         "the retry's 2xx deletes the segment");
  expect(frames.load() == 3, "the accepted retry is counted");
  expect(publishes.load() == 1, "publish is confirmed only once");

  // The connect window: nothing is ever accepted, so the attempt must end
  // rather than retry forever with no media on the ingest.
  {
    std::atomic<uint64_t> bytes2 {0};
    std::atomic<uint64_t> frames2 {0};
    hls_uploader::timing time = fast_timing();
    time.connect_window = std::chrono::seconds {0};
    hls_uploader dead(base_url,
                      spool.string(),
                      &bytes2,
                      &frames2,
                      []() -> void {},
                      [](const std::string&) -> void {},
                      time);
    server.reject_next.store(1000);
    dead.poll_once();
    std::this_thread::sleep_for(std::chrono::milliseconds {2});
    dead.poll_once();
    expect(dead.failed(),
           "no accepted segment inside the connect window fails the attempt");
    expect(dead.last_error().find("connect window") != std::string::npos,
           "the failure names the connect window");
    server.reject_next.store(0);
  }

  // The YouTube Studio URL shape: the ingest base URL already carries an empty
  // `file=` parameter (...&copy=...&file=), so the per-segment upload must fill
  // that parameter in, not append a second one. A duplicated `&file=` leaves an
  // empty value first, which Google accepts (2xx) but never plays.
  {
    server.clear();
    std::atomic<uint64_t> bytes4 {0};
    std::atomic<uint64_t> frames4 {0};
    const std::filesystem::path yt = spool / "youtube";
    std::filesystem::create_directories(yt, ec);
    const std::string yt_url = "http://127.0.0.1:"
        + std::to_string(server.port)
        + "/http_upload_hls?cid=abc&copy=1&file=";
    hls_uploader u(yt_url,
                   yt.string(),
                   &bytes4,
                   &frames4,
                   []() -> void {},
                   [](const std::string&) -> void {},
                   fast_timing());
    write_segment(yt, "00000.ts", "yt-zero");
    write_segment(yt, "00001.ts", "yt-one");
    u.poll_once();
    std::vector<recorded> yg = server.snapshot();
    expect(yg.size() == 1, "one segment PUT against the YouTube-style URL");
    expect(yg[0].target == "/http_upload_hls?cid=abc&copy=1&file=00000.ts",
           "the empty file= parameter is filled, not duplicated");
    expect(yg[0].target.find("file=&file=") == std::string::npos,
           "no duplicate empty file= parameter is emitted");
  }

  // The clean shutdown path: a started uploader stops without publishing
  // anything it was not given.
  {
    std::atomic<uint64_t> bytes3 {0};
    std::atomic<uint64_t> frames3 {0};
    const std::filesystem::path quiet = spool / "quiet";
    std::filesystem::create_directories(quiet, ec);
    hls_uploader started(base_url,
                         quiet.string(),
                         &bytes3,
                         &frames3,
                         []() -> void {},
                         [](const std::string&) -> void {},
                         fast_timing());
    started.start();
    std::this_thread::sleep_for(std::chrono::milliseconds {20});
    started.stop();
    expect(!started.failed(), "an idle running uploader stops cleanly");
  }

  server.stop();
  std::filesystem::remove_all(spool, ec);
  std::puts("hls_uploader_test: ALL OK");
  return 0;
}
