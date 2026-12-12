// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Pat Carter

#ifndef OPEN_BROADCAST_RECEIVER_SOURCE_FANOUT_DECODER_H
#define OPEN_BROADCAST_RECEIVER_SOURCE_FANOUT_DECODER_H

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gst/gst.h>

#include "fanout/es_ring.h"
#include "fanout/frame_ring.h"
#include "fanout/pts_synth.h"
#include "fanout/ring.h"
#include "lib/lib.h"

// decoder — the single shared decode stage of the opt-in transcode tier
// (schema_version 3). It is a ts_ring consumer whose pipeline ends in an
// appsink; a feeder thread pulls each decoded buffer and publishes it whole to
// the frame_ring that every transcode output pulls from. Ingest is decoded
// ONCE regardless of how many transcode outputs exist (D-T3).
//
// Constructed ONLY when at least one output requests transcode; a copy-only
// session never builds this stage and pays nothing. Audio is NOT decoded here:
// AAC for an RTMP transcode output is copied from the ts_ring by that output.
//
// A decoder failure is contained: the feeder logs and stops producing, the
// session and copy outputs are unaffected, and transcode outputs simply idle.
// An ingest that is not the codec /start declared is not a decoder failure and
// is not retried: the pad is refused the moment tsdemux exposes it, the reason
// names both codecs, the stage stops and the session carries it as its last
// error (fanout/source_codec.h).
// Which decoder: hardware first (the driver is asked to hold on the GPU), with
// the software decoder for the same codec as the last resort. The parser's
// output is pinned to the sink caps the decoder declares, so the stream is
// produced in the layout the hardware decoder takes instead of whatever
// av1parse defaults to. An attempt whose caps cannot be met, that posts an
// error, or that produces no frame once it has been given a real slice of the
// stream is torn down and the next entry in the chain is built -- with the
// reason naming the field the decoder refused when the caps are what failed.
// The no-frame decision is data-armed (fanout/decode_health.h): it requires a
// minimum volume of fed TS and of demuxed video buffers before it may fire, and
// the window grows with the bytes that have arrived, so a slow ingest cannot be
// mistaken for a broken decoder.
// Where each tsdemux src pad goes. Both destinations exist in the bin from
// build_pipeline(): tsdemux returns GST_FLOW_NOT_LINKED while it has no linked
// src pad, and the live ingest exposes its AUDIO pad before its video pad, so
// every non-video pad needs somewhere to go the moment it appears.
//
// `other` is a funnel, not a single sink: it accepts one request pad per
// non-video stream (audio, subtitles, anything else) and the pipeline never has
// to have an element added to it from a streaming thread.
struct pad_targets {
  GstElement* video = nullptr;  // transcode branch: queue -> parser -> decoder
  GstElement* other = nullptr;  // funnel every non-video pad is linked into
  class decoder* owner = nullptr;  // reports a refused video pad's caps
  // The demux pad currently feeding `video`. An encoder restart changes its
  // PIDs, so tsdemux announces a REPLACEMENT video pad; the old one must be
  // retired or the branch keeps a dead pad linked and decoded never advances.
  GstPad* video_pad = nullptr;
  std::mutex* lock = nullptr;  // serialises concurrent pad-added callbacks
};

class decoder
{
public:
  using log_fn = std::function<void(const std::string&)>;
  // Reported once with a bounded reason when the stage is finished for good
  // (no decoder left, or the ingest is not the declared codec). The session
  // records it so /status names why transcode outputs are idle.
  using fail_fn = std::function<void(const std::string&)>;

  // `ring` must outlive this object (owned by main alongside the session).
  // `es_video`, when non-null, is the standby stage's video access-unit ring:
  // the stage then feeds the SAME parse/decode chain from compressed AUs and
  // the ts_ring is never read (no tsdemux, no tsparse — the demux has already
  // happened, once, in the stage). Null is the ts_ring path, unchanged.
  decoder(ts_ring& ring,
          codec in_codec,
          log_fn log,
          fail_fn on_fail = {},
          es_ring* es_video = nullptr);
  ~decoder();
  decoder(const decoder&) = delete;
  auto operator=(const decoder&) -> decoder& = delete;
  decoder(decoder&&) = delete;
  auto operator=(decoder&&) -> decoder& = delete;

  // Attach a ts_ring cursor, build the decode pipeline and launch the feeder
  // thread. Returns false if no ring slot is free or no attempt could be built;
  // the session still runs (copy outputs are independent).
  auto start() -> bool;

  // Stop the feeder, destroy the pipeline, close the frame_ring (waking every
  // transcode consumer) and detach the cursor. Idempotent.
  auto stop() -> void;

  // The shared hand-off to transcode outputs. Never empty: the object only
  // exists when one is needed.
  [[nodiscard]] auto frames() noexcept -> frame_ring& { return m_frames; }

  [[nodiscard]] auto failed() const noexcept -> bool
  {
    return m_failed.load(std::memory_order_relaxed);
  }

  // One sample of the staged counters and the state the pipeline reached. The
  // periodic log line renders the same data; this accessor exists so a test can
  // assert on it instead of parsing text.
  struct stage_counters {
    std::uint64_t in_chunks = 0;
    std::uint64_t demux_buffers = 0;
    std::uint64_t decoder_buffers = 0;
    std::uint64_t sink_buffers = 0;
    GstState state = GST_STATE_VOID_PENDING;
    bool stalled = false;
    bool failed = false;
  };

  [[nodiscard]] auto counters() const -> stage_counters;
  // The decoder element of the attempt currently (or last) running. Copied
  // under the name lock: the feeder thread replaces it when it degrades.
  [[nodiscard]] auto decoder_element() const -> std::string
  {
    const std::scoped_lock lock {m_name_mutex};
    return m_decoder_name;
  }

  // True while the running attempt is not the hardware-preferred first entry.
  [[nodiscard]] auto using_fallback() const noexcept -> bool
  {
    return m_using_fallback.load(std::memory_order_relaxed);
  }

  // Test hook: retire the first attempt as if its decoder had failed, without
  // waiting for a real driver fault. The rebuild path taken is the same one a
  // NOT_NEGOTIATED or a silent no-frame decoder takes.
  auto simulate_first_attempt_failure() -> void { m_simulate_failure = true; }

  // Entry point of the parser's caps-event probe: records the caps the parser
  // produced (once per attempt) and, when the running decoder's sink template
  // cannot intersect them, the reason -- which the feeder thread turns into the
  // rebuild. Called from a streaming thread.
  auto observe_source_caps(GstCaps* caps) -> void;

  // Called from the demuxer's pad-added handler for a video pad, before the
  // branch is linked. False means the pad is not the codec /start declared:
  // the stage is marked failed, the reason is logged with both values, and the
  // pad is left unlinked so the branch does not spend an attempt on a stream it
  // cannot parse. Called from a streaming thread.
  auto accept_video_pad(const GstCaps* caps) -> bool;

  // The bounded reason `accept_video_pad` refused the ingest, empty when it did
  // not. Copied under the same lock the writer holds.
  [[nodiscard]] auto codec_mismatch_reason() const -> std::string;

private:
  auto worker() -> void;
  auto build_pipeline(std::string& err, const std::string& decoder_name) -> bool;
  auto destroy_pipeline() -> void;
  auto publish_sample(GstSample* sample) -> void;
  // Build, launch and time one attempt from m_chain. On false nothing is left
  // running and the next attempt may be tried.
  auto start_attempt(std::size_t index, std::string& err) -> bool;
  // Retire the running attempt with `reason`, then try every remaining decoder
  // in m_chain in order. Returns false when the chain is exhausted, having
  // marked the stage failed.
  auto degrade(const std::string& reason) -> bool;
  // Bus ERROR / no-frame timeout for the running attempt; promotes to the next
  // decoder when one remains. Returns true when the pipeline was replaced.
  auto check_attempt_health() -> bool;
  // Attach the buffer-count probes: demux output, decoder output, appsink input.
  auto attach_probes(const char* parser_name, const char* decoder_name) -> void;
  // One compact line per k_stats_period with the stage counters, the decoder in
  // use and the state the pipeline actually reached.
  auto log_stats() -> void;
  auto log(const std::string& msg) const -> void;

  ts_ring& m_ring;
  codec m_in_codec;
  log_fn m_log;
  fail_fn m_on_fail;
  // Standby stage's video AU ring (null = ts_ring path). When set, the feed
  // step reads whole AUs from it and hands them straight to the parser.
  es_ring* m_es = nullptr;
  int m_es_consumer = -1;
  // One AU, sized for the worst case rather than the 32 KiB TS chunk: an IDR at
  // 4K is megabytes, and es_ring::read skips an AU that does not fit whole.
  std::vector<std::uint8_t> m_es_buf;

  // Set once when the demuxer exposes a video pad the declared codec does not
  // describe. The attempt is not rebuilt: no decoder in the chain can parse
  // another codec.
  std::atomic_bool m_codec_mismatch {false};
  mutable std::mutex m_mismatch_mutex;
  std::string m_mismatch_reason;

  // Owned ring. Sized at the minimum capacity to bound every consumer's
  // read buffer (frame_ring::read requires a capacity()-sized destination);
  // a frame larger than 16 MiB (beyond 4K NV12) is dropped whole by design.
  frame_ring m_frames {frame_ring::k_min_bytes};

  int m_consumer = -1;
  std::thread m_thread;
  std::atomic_bool m_stopping {false};
  std::atomic_bool m_failed {false};
  std::atomic_bool m_using_fallback {false};

  // Decoders the registry has for m_in_codec, hardware first; m_attempt indexes
  // it. The name is kept as a string, not a pointer, because the attempt is torn
  // down and rebuilt between attempts.
  std::vector<std::string> m_chain;
  std::size_t m_attempt = 0;
  std::string m_decoder_name;
  mutable std::mutex m_name_mutex;  // guards m_decoder_name for the accessor
  // Both health clocks are armed by data arriving, never by pipeline build: the
  // stream can start seconds after /start, and a window that expires before any
  // data arrives would call a healthy decoder dead. 0 means "not armed yet".
  // m_attempt_start_ns is the no-decoded-frame clock, armed at the first video
  // buffer tsdemux hands the branch; m_attempt_feed_start_ns is the
  // no-video-from-tsdemux clock, armed at the first TS chunk fed to this attempt.
  std::atomic<std::int64_t> m_attempt_start_ns {0};
  std::atomic<std::int64_t> m_attempt_feed_start_ns {0};
  // Counter values at the moment the attempt was built, so each clock measures
  // progress made by THIS attempt rather than by any that preceded it. The byte
  // base is what the data-armed no-frame decision measures its minimum against.
  std::atomic<std::uint64_t> m_attempt_base_in {0};
  std::atomic<std::uint64_t> m_attempt_base_bytes {0};
  std::atomic<std::uint64_t> m_attempt_base_demux {0};
  std::atomic<std::uint64_t> m_attempt_base_decoder {0};
  bool m_simulate_failure = false;

  // Decode-stage counters, read only by the periodic line: TS chunks pushed into
  // the demux appsrc, buffers out of tsdemux, buffers out of the decoder, and
  // buffers arriving at the appsink.
  std::atomic<std::uint64_t> m_in_chunks {0};
  std::atomic<std::uint64_t> m_in_bytes {0};
  std::atomic<std::uint64_t> m_demux_buffers {0};
  std::atomic<std::uint64_t> m_decoder_buffers {0};
  std::atomic<std::uint64_t> m_sink_buffers {0};
  // Set while the decode appsrc sits at its byte limit; the feed thread keeps
  // polling rather than blocking, so this only drives the stall report.
  std::atomic_bool m_stalled {false};
  std::chrono::steady_clock::time_point m_stall_since {};

  GstElement* m_pipeline = nullptr;
  // Guards m_pipeline across threads: stop() runs on the control thread while
  // the feeder thread retires an attempt, and pipeline() hands out a reference
  // so a caller can use the pipeline after the lock is released.
  mutable std::mutex m_pipe_mutex;

  [[nodiscard]] auto pipeline() const -> GstElement*;
  GstElement* m_appsrc = nullptr;  // ref held via gst_bin_get_by_name
  GstElement* m_appsink = nullptr;
  // The running decoder's sink template caps, and the caps the parser produced
  // on this attempt. m_caps_refusal is written by the streaming thread and
  // consumed by the feeder, which owns the rebuild.
  GstCaps* m_decoder_caps = nullptr;
  std::atomic_bool m_caps_reported {false};
  std::mutex m_caps_mutex;
  std::string m_caps_refusal;
  // Kept alive for the lifetime of the pad-added signal connection, which is passed
  // a pointer to this rather than to one element, because both destinations are
  // needed to keep tsdemux flowing.
  pad_targets m_pad_targets;
  // Serialises the demux pad-added callbacks so a re-describe cannot interleave
  // with the first link; also owned by m_pad_targets so the callback can lock.
  std::mutex m_pad_mutex;
  GstBus* m_bus = nullptr;
  // Monotonic timeline for the frames this stage publishes; survives decoder
  // rebuilds so a re-attempt never rewinds the destination's clock.
  pts_synth m_pts;
};

// Build the decode stage: appsrc -> tsparse -> tsdemux -> (pad-added routing)
// -> vqueue -> parser -> decoder -> NV12 appsink, with the drop funnel sinking
// every non-video demux pad. `source_parser` and `decoder` are the concrete
// element names chosen from the shared alternatives lists (lib.h). The demuxer
// is deliberately left unlinked: build_pipeline() routes its src pads by caps,
// so no template link can hand the audio pad to the video branch. Returns the
// assembled pipeline (the caller owns it) or nullptr with `err` set.
auto decoder_template(codec in_codec,
                      const char* source_parser,
                      const char* decoder,
                      std::string& err) -> GstElement*;

// The ES-input counterpart of decoder_template (standby enabled): appsrc ->
// queue -> parser -> decoder -> NV12 appsink, with no tsparse and no tsdemux.
// The demux already happened once in the standby stage, so this stage is handed
// compressed access units and only parses/decodes them. Returns the assembled
// pipeline or nullptr with `err` set.
auto decoder_es_template(codec in_codec,
                         const char* source_parser,
                         const char* decoder,
                         std::string& err) -> GstElement*;

// The string mirrors of the two templates above, retained for tests that reason
// about the description text. The build functions are the product's path.
auto decoder_template_string(codec in_codec,
                             const char* source_parser,
                             const char* decoder) -> std::string;
auto decoder_es_template_string(codec in_codec,
                                const char* source_parser,
                                const char* decoder) -> std::string;

// The caps `decoder` declares on its sink pad, reduced to the fields it fixes
// to a single value (vaav1dec: profile=main, alignment=frame; av1dec:
// alignment=tu). The decode branch pins exactly these between the parser and
// the decoder, so the parser is told which layout to produce instead of
// negotiating its default and letting the decoder refuse it. Empty when the
// element is not in the registry.
auto decoder_branch_caps(const char* decoder) -> std::string;

#endif  // OPEN_BROADCAST_RECEIVER_SOURCE_FANOUT_DECODER_H
