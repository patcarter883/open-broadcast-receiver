// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Pat Carter

#include "fanout/output.h"

#include "fanout/appsrc_cap.h"
#include "pipeline/pipeline_builder.h"
#include "fanout/hls_uploader.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gst/app/gstappsrc.h>
#include <gst/video/video.h>

namespace
{
constexpr std::chrono::milliseconds k_read_timeout {100};
constexpr std::size_t k_read_chunk = 32 * 1024;
constexpr std::chrono::seconds k_backoff_initial {1};
constexpr std::chrono::seconds k_backoff_cap {30};
// A connection that survives this long resets the backoff to initial — a
// mid-event platform blip after hours of streaming restarts fast again.
constexpr std::chrono::seconds k_stable_after {30};
// The transcode video appsrc is capped in FRAMES, not bytes; the sizing itself
// is in fanout/appsrc_cap.h so it can be asserted without GStreamer. This is
// only the pre-caps default the element carries until the first decoded frame
// says how large a frame is.
constexpr guint64 k_appsrc_default_bytes = appsrc_cap::k_floor_bytes;
// How long the transit buffer may stay pinned at its limit before the sink is
// treated as stalled and the attempt is rebuilt.
constexpr auto k_stall_timeout = std::chrono::seconds(5);
// Buffers that must arrive at the destination sink's sink pad before the attempt
// counts as publishing. The sink holds the first buffer for the RTMP handshake,
// chunk-size and publish exchange; a second buffer reaching the pad means that
// exchange returned and the server accepted media. One buffer is not proof: it
// is the one being held.
constexpr guint64 k_publish_confirm_buffers = 2;
// Period of the transcode feed's accounting line.
constexpr auto k_feed_stats_period = std::chrono::seconds(2);
// The audio format an RTMP transcode output publishes: AAC-LC, 48 kHz stereo.
// The source is resampled and remixed into it, so the values are a destination
// contract rather than an assumption about the ingest.
constexpr int k_audio_rate = 48000;
constexpr int k_audio_channels = 2;
constexpr int k_audio_bitrate_bps = 128000;
// An hls segment is 2 s of media, in nanoseconds. splitmuxsink cuts on
// keyframes, so this is the segment's upper bound rather than its exact length.
constexpr std::uint64_t k_hls_segment_ns = 2'000'000'000ULL;

// The appsrcs of a standby-enabled output (see es_input_spec). block=false for
// the same reason the ts path's are: a stalled sink must not park the feed
// thread inside push_buffer, where no stall/audio check can run.
constexpr std::string_view k_es_video_appsrc =
    "appsrc name=osrc is-live=true do-timestamp=true format=time "
    "block=false max-bytes=4194304 ";
// Audio AUs are AAC — the ingest's audio ES as the stage parsed it — so media
// type and mpegversion are all that can be declared. aacparse settles ADTS vs
// raw from the bytes themselves and emits the raw frames the muxers need.
constexpr std::string_view k_es_audio_appsrc =
    "appsrc name=asrc is-live=true do-timestamp=true format=time "
    "block=false max-bytes=4194304 "
    "caps=audio/mpeg,mpegversion=4,stream-format=adts,parsed=true ";
constexpr std::string_view k_es_audio_tail =
    "queue name=aq ! aacparse name=aparse ! capsfilter name=acaps "
    "caps=audio/mpeg,mpegversion=4,stream-format=raw ";
// The largest access unit an es_ring read will accept. An IDR at 4K in a
// high-bitrate ingest is megabytes, and es_ring::read skips an AU that does not
// fit whole — so this is sized for the worst case rather than the average, and
// it is only ever one buffer per stream per output.
constexpr std::size_t k_es_video_au_max = 8U * 1024U * 1024U;
constexpr std::size_t k_es_audio_au_max = 256U * 1024U;

auto now_ms() -> int64_t
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// F4 defence-in-depth: strip the stream key / SRT streamid from any text
// before it is logged or exposed via /stats last_error. The key is set as a
// pipeline PROPERTY (never in a URI), so sink error text should not contain it
// — but redact regardless so a future GStreamer element/version can't regress
// the "the key is never logged" invariant (lib.h/CONTRACT §2/§9). Guarded on a
// sane secret length so a short/empty key can't blank unrelated text.
auto redact_secret(std::string text, const std::string& secret) -> std::string
{
  if (secret.size() < 4) {
    return text;
  }
  constexpr std::string_view k_mask = "[REDACTED]";
  for (std::string::size_type pos = text.find(secret); pos != std::string::npos;
       pos = text.find(secret, pos + k_mask.size())) {
    text.replace(pos, secret.size(), k_mask);
  }
  return text;
}

// Elements each template needs (TRANSPORT_PROFILE §1.2 element_unavailable)
// now live in lib (required_elements) so the preflight is unit-testable
// without GStreamer; see also registry_has_element below.

auto has_property(GstElement* elem, const char* name) -> bool
{
  return g_object_class_find_property(G_OBJECT_GET_CLASS(elem), name)
      != nullptr;
}

// Real registry probe for the element preflight: exact factory existence.
auto registry_has_element(const char* name) -> bool
{
  GstElementFactory* factory = gst_element_factory_find(name);
  if (factory == nullptr) {
    return false;
  }
  gst_object_unref(factory);
  return true;
}

auto count_buffer_probe(GstPad* /*pad*/, GstPadProbeInfo* /*info*/, gpointer data)
    -> GstPadProbeReturn
{
  static_cast<std::atomic<uint64_t>*>(data)->fetch_add(
      1, std::memory_order_relaxed);
  return GST_PAD_PROBE_PASS;
}

// Counts what the destination sink actually takes: buffer bytes and buffer
// count at the protocol element's sink pad. These are the bytes the sink is
// handed, after the muxer (container framing, not raw decoded frames) and
// before the protocol's own chunk/TCP overhead.
auto count_published_probe(GstPad* /*pad*/,
                           GstPadProbeInfo* info,
                           gpointer data) -> GstPadProbeReturn
{
  auto* counters = static_cast<sink_publish_counters*>(data);
  GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
  if (buf != nullptr) {
    counters->bytes->fetch_add(gst_buffer_get_size(buf),
                               std::memory_order_relaxed);
    counters->frames->fetch_add(1, std::memory_order_relaxed);
  }
  return GST_PAD_PROBE_PASS;
}

}  // namespace


// The elements that make up an RTMP output's audio branch. A bus error whose
// source is one of these is an audio failure: audio is optional and video is
// not, so such an error retires the branch instead of the attempt.
auto is_audio_branch_element(std::string_view element_name) -> bool
{
  static constexpr std::string_view k_names[] = {
      "aq", "aparse", "adec", "aconv", "aresample", "aenc", "aencparse",
      "acaps"};
  return std::ranges::any_of(
      k_names, [element_name](std::string_view name)
      { return name == element_name; });
}

auto classify_drain_hold(std::chrono::milliseconds held, bool published)
    -> drain_verdict
{
  if (published) {
    return held > output_timing::stall_timeout ? drain_verdict::stalled
                                              : drain_verdict::keep_waiting;
  }
  // Nothing has published yet: the buffer is held by the connect exchange, and
  // the only failure is a connect that never completes.
  return held > output_timing::connect_timeout
      ? drain_verdict::publish_not_established
      : drain_verdict::keep_waiting;
}

output::output(output_config cfg,
               ts_ring& ring,
               frame_ring* frames,
               log_fn log,
               repin_fn repin,
               es_sources es)
    : m_cfg {std::move(cfg)}
    , m_ring {ring}
    , m_frames {frames}
    , m_log {std::move(log)}
    , m_es {es}
    , m_repin {std::move(repin)}
{
  if (m_es.enabled()) {
    m_es_video_buf.resize(k_es_video_au_max);
    if (m_es.audio != nullptr) {
      m_es_audio_buf.resize(k_es_audio_au_max);
    }
  }
}

output::~output()
{
  stop();
}

auto output::dropped_aus() const -> uint64_t
{
  // Read through the ring's own per-consumer accessors: an output that was
  // lapped reports ITS slip, not the session's, and the number is the same one
  // the ring's producer-side accounting kept while it was dropping.
  uint64_t dropped = 0;
  if (m_es.video != nullptr && m_es_video_consumer >= 0) {
    dropped += m_es.video->dropped_aus(m_es_video_consumer);
  }
  if (m_es.audio != nullptr && m_es_audio_consumer >= 0) {
    dropped += m_es.audio->dropped_aus(m_es_audio_consumer);
  }
  return dropped;
}

auto output::log(const std::string& msg) const -> void
{
  if (m_log) {
    // Per CONTRACT §2/§9 nothing here may contain the stream key; callers
    // only pass template/host/state text.
    m_log("[output " + m_cfg.id + "] " + msg);
  }
}

auto output::state_name() const -> const char*
{
  switch (m_state.load(std::memory_order_acquire)) {
    case run_state::starting:
      return "starting";
    case run_state::running:
      return "running";
    case run_state::reconnecting:
      return "reconnecting";
    case run_state::error:
      return "error";
    case run_state::stopped:
      return "stopped";
  }
  return "stopped";
}

auto output::connected_s() const -> int64_t
{
  const int64_t since = m_running_since_ms.load(std::memory_order_relaxed);
  if (since == 0
      || m_state.load(std::memory_order_acquire) != run_state::running)
  {
    return 0;
  }
  return (now_ms() - since) / 1000;
}

auto output::last_error() const -> std::string
{
  std::lock_guard<std::mutex> guard(m_err_mutex);
  return m_last_error;
}

auto output::pipeline() const -> GstElement*
{
  std::lock_guard<std::mutex> guard(m_pipe_mutex);
  if (m_pipeline == nullptr) {
    return nullptr;
  }
  return GST_ELEMENT(gst_object_ref(m_pipeline));
}

auto output::current_target_kbps() const -> int
{
  return m_publish_confirmed.load(std::memory_order_acquire)
      ? derive_transcode_bitrate_kbps(m_cfg.transcode.bitrate_kbps)
      : derive_transcode_bootstrap_kbps(m_cfg.transcode.bitrate_kbps);
}

auto output::apply_encoder_bitrate(int target_kbps) -> void
{
  if (target_kbps <= 0) {
    return;  // no statement about rate: leave the encoder at its own default
  }
  const int applied = m_applied_bitrate_kbps.load(std::memory_order_relaxed);
  if (!bitrate_change_is_material(applied, target_kbps)) {
    return;
  }

  // The pipeline belongs to the worker thread; take a reference under the same
  // mutex pipeline() uses, then touch the encoder outside it. If no attempt is
  // live, the value is picked up by the next build's target computation.
  GstElement* venc = nullptr;
  {
    std::lock_guard<std::mutex> guard(m_pipe_mutex);
    if (m_pipeline != nullptr && m_encoder != nullptr) {
      venc = GST_ELEMENT(gst_object_ref(m_encoder));
    }
  }
  if (venc != nullptr) {
    if (has_property(venc, "bitrate")) {
      g_object_set(venc, "bitrate", static_cast<gint>(target_kbps), nullptr);
      m_applied_bitrate_kbps.store(target_kbps, std::memory_order_relaxed);
      log(std::format("bitrate {} -> {} kbps (declared {} kbps)\n", applied,
                      target_kbps, m_cfg.transcode.bitrate_kbps));
    }
    gst_object_unref(venc);
  }
}

auto output::confirm_publish() -> void
{
  if (m_publish_confirmed.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  if (m_cfg.transcode.target == transcode_target::none) {
    return;  // copy-only: no encoder to ramp
  }
  const int bootstrap = m_applied_bitrate_kbps.load(std::memory_order_relaxed);
  const int steady =
      derive_transcode_bitrate_kbps(m_cfg.transcode.bitrate_kbps);
  if (steady > 0 && bitrate_change_is_material(bootstrap, steady)) {
    log(std::format("publish confirmed; ramping encoder from the connect "
                    "bootstrap to {} kbps\n",
                    steady));
  }
  apply_encoder_bitrate(steady);
}

auto output::set_last_error(const std::string& err) -> void
{
  std::lock_guard<std::mutex> guard(m_err_mutex);
  m_last_error = err;
}

auto output::encoder_name() const -> std::string
{
  std::lock_guard<std::mutex> guard(m_enc_mutex);
  return m_encoder_name;
}

auto output::set_state(run_state next) -> void
{
  m_state.store(next, std::memory_order_release);
  if (next == run_state::running) {
    m_running_since_ms.store(now_ms(), std::memory_order_relaxed);
  } else {
    m_running_since_ms.store(0, std::memory_order_relaxed);
  }
}

auto output::first_missing_element(output_proto proto,
                                   const transcode_config& transcode,
                                   codec in_codec)
    -> std::optional<missing_requirement>
{
  return first_missing_requirement(
      required_elements(proto, transcode, in_codec), &registry_has_element);
}

// ---------------------------------------------------------------------------
// Pipeline construction (TRANSPORT_PROFILE §3.5)
// ---------------------------------------------------------------------------

// The RTMP audio branch, shared by the copy and transcode templates so the two
// cannot drift. It ends at `acaps`; the muxer's audio pad is requested only when
// the source TS exposes an audio pad (attach_audio_branch), so a video-only
// ingest never hands flvmux an audio pad to wait on.
//
// Copy: the source AAC is passed through. aacparse turns the ADTS the demux
// produces into the raw AAC flvmux carries, with the source's own rate, channel
// count and AudioSpecificConfig in the caps — nothing about the ingest is
// assumed and nothing is re-encoded.
//
// Transcode: the source audio is decoded and resampled into the declared output
// format, so an ingest at any rate or channel count (OBS sets the rate per
// session) negotiates instead of being refused. The AudioSpecificConfig flvmux
// needs comes from avenc_aac's own caps, so it always describes the samples
// actually published.
auto rtmp_audio_branch(bool transcode) -> std::string
{
  if (!transcode) {
    return "queue name=aq ! aacparse name=aparse "
           "! capsfilter name=acaps "
           "caps=audio/mpeg,mpegversion=4,stream-format=raw ";
  }
  return std::format(
      "queue name=aq ! aacparse name=aparse ! avdec_aac name=adec "
      "! audioconvert name=aconv ! audioresample name=aresample "
      "! audio/x-raw,rate={},channels={} "
      "! avenc_aac name=aenc bitrate={} ! aacparse name=aencparse "
      "! capsfilter name=acaps "
      "caps=audio/mpeg,mpegversion=4,stream-format=raw ",
      k_audio_rate, k_audio_channels, k_audio_bitrate_bps);
}

// The compressed-stream shape of a copy output once the standby slate is on.
// Which parser sits in front of the muxer follows the DECLARED ingest codec
// (/start source.codec) — the same codec the ts path's own h264parse assumes.
struct es_video_chain
{
  const char* parser;
  const char* appsrc_caps;  // what the video AU appsrc declares
  const char* mux_caps;     // what the carrier muxer must receive
  const char* flv_mux;      // rtmp/rtmps muxer for this codec
  bool config_interval;     // parser accepts config-interval=-1
};

constexpr auto es_chain_for(codec c) -> es_video_chain
{
  switch (c) {
    case codec::h265:
      // Enhanced FLV (eflvmux) is the only FLV muxer that carries HEVC, and it
      // wants the hvc1 sample entry the existing transcode tier already states.
      return {"h265parse", "video/x-h265",
              "video/x-h265,stream-format=hvc1,alignment=au", "eflvmux", true};
    case codec::av1:
      // av1parse has no config-interval property. AV1 over flv is refused at
      // /start (validate_transcode_targets), so the rtmp/rtmps entry below is
      // unreachable and only the TS carriers use this row.
      return {"av1parse", "video/x-av1", "video/x-av1", "flvmux", false};
    case codec::h264:
    default:
      return {"h264parse", "video/x-h264",
              "video/x-h264,stream-format=avc,alignment=au", "flvmux", true};
  }
}

// The caps a copy output's parser is asked to emit in front of its carrier
// muxer. `es_chain_for().mux_caps` states the sample-entry form (h264 `avc`,
// h265 `hvc1`), which is what flvmux/eflvmux accept. mpegtsmux -- the srt, rist
// and hls carrier, whether fed directly or proxied by splitmuxsink -- accepts
// only `byte-stream`, so a copy output on a TS carrier that pinned the
// sample-entry form failed to link at build time ("no common format") and an
// hls output retried forever writing nothing. This picks the form per carrier.
auto es_mux_caps(codec c, bool mpegts) -> const char*
{
  if (!mpegts) {
    return es_chain_for(c).mux_caps;
  }
  switch (c) {
    case codec::h265:
      return "video/x-h265,stream-format=byte-stream,alignment=au";
    case codec::av1:
      return "video/x-av1";
    case codec::h264:
    default:
      return "video/x-h264,stream-format=byte-stream,alignment=au";
  }
}

// The element an output's audio branch requests its audio pad from. `mux` is
// the explicit muxer of the FLV and TS templates; an hls output has none,
// because its muxer is the segmenter's own (splitmuxsink muxer=mpegtsmux), so
// the segmenter is what an audio branch links into.
// The caps the string mirror spells for the audio branch appsrc/tail, shared
// with the tests that assert stage/output framing agreement.
constexpr std::string_view k_es_audio_appsrc_caps =
    "audio/mpeg,mpegversion=4,stream-format=adts,parsed=true";
constexpr std::string_view k_acaps_caps =
    "audio/mpeg,mpegversion=4,stream-format=raw";

// Add the audio branch (aq -> aacparse -> [transcode chain] -> acaps). When
// `head` is given it is linked into aq (the ES-ring case: an audio appsrc);
// when it is null aq's sink is left open for the demuxer's pad-added handler.
// Nothing here reaches the muxer: acaps is linked by the caller.
auto add_audio_branch(pipeline_builder& b, bool transcode,
                      GstElement* head = nullptr) -> bool
{
  GstElement* aq = b.add("queue", "aq");
  GstElement* parse = b.add("aacparse", "aparse");
  GstElement* acaps = b.add("capsfilter", "acaps");
  if (aq == nullptr || parse == nullptr || acaps == nullptr) {
    return false;
  }
  b.set_caps(acaps, "caps", k_acaps_caps.data());
  if (head != nullptr && !b.link(head, aq)) {
    return false;
  }
  if (!b.link(aq, parse)) {
    return false;
  }
  if (!transcode) {
    return b.link(parse, acaps);
  }
  GstElement* adec = b.add("avdec_aac", "adec");
  GstElement* aconv = b.add("audioconvert", "aconv");
  GstElement* aresample = b.add("audioresample", "aresample");
  GstElement* raws = b.add("capsfilter", nullptr);
  GstElement* aenc = b.add("avenc_aac", "aenc");
  GstElement* aencparse = b.add("aacparse", "aencparse");
  if (adec == nullptr || aconv == nullptr || aresample == nullptr
      || raws == nullptr || aenc == nullptr || aencparse == nullptr) {
    return false;
  }
  const std::string raw_caps = std::format("audio/x-raw,rate={},channels={}",
                                           k_audio_rate, k_audio_channels);
  b.set_caps(raws, "caps", raw_caps.c_str());
  b.set(aenc, "bitrate", k_audio_bitrate_bps);
  return b.link(parse, adec) && b.link(adec, aconv)
      && b.link(aconv, aresample) && b.link(aresample, raws)
      && b.link(raws, aenc) && b.link(aenc, aencparse)
      && b.link(aencparse, acaps);
}

// Add an appsrc with the shared live/no-block configuration.
auto add_appsrc(pipeline_builder& b, const char* name, const char* caps)
    -> GstElement*
{
  GstElement* src = b.add("appsrc", name);
  if (src == nullptr) {
    return nullptr;
  }
  b.set(src, "is-live", true);
  b.set(src, "format", "time");
  b.set(src, "block", false);
  b.set(src, "max-bytes", static_cast<guint64>(4194304));
  b.set_caps(src, "caps", caps);
  return src;
}

// Splitmuxsink segmenter (muxer=mpegtsmux) named hsink, plus the shared ddrop
// funnel. Returns the segmenter so a video/audio branch can request its pads.
auto add_hls_segmenter(pipeline_builder& b,
                       const std::string& dir,
                       std::string& err) -> GstElement*
{
  GstElement* hsink = b.add("splitmuxsink", "hsink");
  GstElement* ddrop = b.add("funnel", "ddrop");
  GstElement* drop_sink = b.add("fakesink", nullptr);
  if (hsink == nullptr || ddrop == nullptr || drop_sink == nullptr) {
    b.finish(err);
    return nullptr;
  }
  b.set(hsink, "muxer-factory", "mpegtsmux");
  const std::string location = dir + "/%05d.ts";
  b.set(hsink, "location", location.c_str());
  b.set(hsink, "max-size-time", static_cast<guint64>(k_hls_segment_ns));
  b.set(drop_sink, "sync", false);
  b.set(drop_sink, "async", false);
  if (!b.link(ddrop, drop_sink)) {
    b.finish(err);
    return nullptr;
  }
  return hsink;
}

// The shared drop funnel (ddrop -> fakesink sync=false async=false).
auto add_drop_funnel(pipeline_builder& b) -> bool
{
  GstElement* ddrop = b.add("funnel", "ddrop");
  GstElement* drop_sink = b.add("fakesink", nullptr);
  if (ddrop == nullptr || drop_sink == nullptr) {
    return false;
  }
  b.set(drop_sink, "sync", false);
  b.set(drop_sink, "async", false);
  return b.link(ddrop, drop_sink);
}

// The video tail shared by transcode outputs: head -> queue -> [vapostproc ->
// size] -> NV12 pin -> encoder -> parser(config-interval=-1) -> mux_caps.
// Returns the tail capsfilter (whose src the caller links into the muxer).
// The capsfilter between the parser and the muxer must state the stream-format
// the MUXER accepts, and the two muxer families disagree: flvmux/eflvmux take
// the sample-entry form (h264 `avc`, h265 `hvc1`) and mpegtsmux -- the srt,
// rist and hls carrier, directly or proxied by splitmuxsink -- takes
// `byte-stream`. Pinning one format for every carrier left the MPEG-TS outputs
// unlinkable at build time ("no common format"), so an hls output failed before
// a single segment was written and retried forever. params: alignment and
// profile are stated too, because two encoder defaults depend on the profile.
auto transcode_video_caps(transcode_target target, bool mpegts) -> const char*
{
  if (target == transcode_target::h265) {
    return mpegts
        ? "video/x-h265,stream-format=byte-stream,alignment=au,profile=main"
        : "video/x-h265,stream-format=hvc1,alignment=au,profile=main";
  }
  return mpegts
      ? "video/x-h264,stream-format=byte-stream,alignment=au,profile=high"
      : "video/x-h264,stream-format=avc,alignment=au,profile=high";
}

auto add_transcode_video(pipeline_builder& b,
                         GstElement* head,
                         const transcode_config& transcode,
                         const char* encoder,
                         const char* parser,
                         const char* mux_caps,
                         std::string& err,
                         GstElement** out_encoder) -> GstElement*
{
  GstElement* queue = b.add("queue", nullptr);
  GstElement* enc = b.add(encoder, "venc");
  GstElement* parse = b.add(parser, nullptr);
  GstElement* tail = b.add("capsfilter", nullptr);
  if (queue == nullptr || enc == nullptr || parse == nullptr
      || tail == nullptr) {
    b.finish(err);
    return nullptr;
  }
  // The encoder is created here but its handle is worth more than a by-name
  // lookup later: bitrate retuning and probe attachment both need it, and one
  // of those runs on another thread. Hand it back rather than throw it away.
  if (out_encoder != nullptr) {
    *out_encoder = enc;
  }
  b.set(parse, "config-interval", -1);
  b.set_caps(tail, "caps", mux_caps);
  if (!b.link(head, queue)) {
    b.finish(err);
    return nullptr;
  }
  GstElement* prev = queue;
  const bool scaled = transcode.scale_width > 0 && transcode.scale_height > 0;
  if (scaled) {
    GstElement* scale = b.add("vapostproc", nullptr);
    if (scale == nullptr || !b.link(prev, scale)) {
      b.finish(err);
      return nullptr;
    }
    prev = scale;
  }
  // The encoder is handed 4:2:0 8-bit and nothing else; an output size is
  // folded into the same filter, so a destination gets the size it was
  // promised rather than the ingest size.
  const std::string raw_caps = std::format(
      "video/x-raw,{}format=NV12",
      scaled ? std::format("width={},height={},", transcode.scale_width,
                           transcode.scale_height)
             : std::string {});
  GstElement* raw = b.add("capsfilter", nullptr);
  if (raw == nullptr) {
    b.finish(err);
    return nullptr;
  }
  b.set_caps(raw, "caps", raw_caps.c_str());
  if (!b.link(prev, raw) || !b.link(raw, enc) || !b.link(enc, parse)
      || !b.link(parse, tail)) {
    b.finish(err);
    return nullptr;
  }
  return tail;
}

auto muxer_element(GstElement* pipeline) -> GstElement*
{
  if (pipeline == nullptr) {
    return nullptr;
  }
  GstElement* mux = gst_bin_get_by_name(GST_BIN(pipeline), "mux");
  if (mux == nullptr) {
    mux = gst_bin_get_by_name(GST_BIN(pipeline), "hsink");
  }
  return mux;
}


// The tail every hls template ends in. splitmuxsink is the destination: it cuts
// the transport stream into `<dir>/%05d.ts` fragments and its own muxer
// (mpegtsmux) is what the video chain and the audio branch link into. There is
// no `mux` element and no `osink` in an hls pipeline — the spool directory is
// the destination and the uploader is what drains it.
auto hls_segmenter(const std::string& dir) -> std::string
{
  return std::format(
      "splitmuxsink name=hsink muxer=mpegtsmux location={}/%05d.ts "
      "max-size-time={} "
      "funnel name=ddrop ! fakesink sync=false async=false",
      dir, k_hls_segment_ns);
}

auto hls_spool_dir(std::string_view output_id) -> std::string
{
  std::error_code ec;
  const std::filesystem::path root = std::filesystem::temp_directory_path(ec);
  if (ec) {
    return {};
  }
  // The id is operator-supplied text, not a path: every character a filename
  // need not carry becomes '_', and a name made only of dots cannot address the
  // spool root or its parent.
  std::string name;
  name.reserve(output_id.size());
  for (const char chr : output_id) {
    const bool safe = (chr >= 'a' && chr <= 'z') || (chr >= 'A' && chr <= 'Z')
        || (chr >= '0' && chr <= '9') || chr == '-' || chr == '_'
        || chr == '.';
    name.push_back(safe ? chr : '_');
  }
  if (name.empty() || name == "." || name == "..") {
    name = "_";
  }
  return (root / "obr-hls" / name).string();
}

auto output_template_string(output_proto proto,
                     const transcode_config& transcode,
                     const char* encoder,
                     const es_input_spec& es,
                     const std::string& hls_dir) -> std::string
{
  // block=false on purpose: with block=true a sink that stops draining parks
  // the feed thread INSIDE push_buffer forever, so the stall/audio checks below
  // never run and nothing ever reconnects. Dropping under pressure is the
  // correct behaviour for a live output.
  constexpr std::string_view k_appsrc =
      "appsrc name=osrc is-live=true do-timestamp=true format=time "
      "block=false max-bytes=4194304 ";
  // caps=video/mpegts,systemstream=true is MANDATORY here: this appsrc feeds a
  // tsparse, and tsparse will not link to an uncaps'd source. Without it the
  // audio branch dies silently, the muxer stays capless on its audio pad and
  // never emits, so the sink never prerolls and the publish looks frozen.
  constexpr std::string_view k_audio_appsrc =
      "appsrc name=asrc is-live=true do-timestamp=false format=time "
      "block=false max-bytes=4194304 caps=video/mpegts,systemstream=true ";

  // An hls template is a segmenter pointed at a directory. With no directory
  // there is nothing to build, and no graph is better than one that writes to a
  // path the caller never configured (build_pipeline reports it).
  if (proto == output_proto::hls && hls_dir.empty()) {
    return {};
  }

  if (transcode.target == transcode_target::none && es.enabled) {
    // Standby enabled. The stage has already parsed the ingest once and
    // published whole access units, so a copy output remuxes them itself: there
    // is no tsparse and no tsdemux anywhere below. Timestamps and the keyframe
    // flag travel with each AU (au_meta) and are set on the buffer by the feed
    // thread, so the parser is only asked to convert the framing
    // (byte-stream/AU -> the sample-entry form the muxer writes) and to repeat
    // the sequence header (config-interval=-1) as the original demux path did.
    const es_video_chain chain = es_chain_for(es.video_codec);
    const std::string vci =
        chain.config_interval ? " config-interval=-1" : "";
    switch (proto) {
      case output_proto::srt:
      case output_proto::rist: {
        // REMUX, not byte passthrough — the deliberate difference from the
        // disabled path above. The ES ring holds access units, not a transport
        // stream: the ingest TS the disabled path forwards is what the standby
        // stage consumed to produce these AUs, and while the slate is on air
        // there is no live TS behind it at all. Re-muxing gives the carrier a
        // well-formed TS either way, and is what lets the same pipeline carry
        // live and slate media without knowing which it is.
        const std::string audio = es.audio
            ? std::format("{}! {}! mux. ", k_es_audio_appsrc, k_es_audio_tail)
            : std::string {};
        const std::string sink = proto == output_proto::srt
            ? "! srtsink name=osink wait-for-connection=false"
            : "! ristsink name=osink";
        return std::format(
            "{}caps={} ! {}{} ! {} ! mux. {}mpegtsmux name=mux alignment=7 {}",
            k_es_video_appsrc, chain.appsrc_caps, chain.parser, vci,
            es_mux_caps(es.video_codec, /*mpegts=*/true), audio, sink);
      }
      case output_proto::rtmp:
      case output_proto::rtmps: {
        // The audio branch ends at `acaps` and is linked to the muxer at build
        // time — the audio es_ring existing IS the evidence the session carries
        // audio. Keeping the pad unrequested until then is what lets flvmux
        // publish video on its first frame (a requested, capless audio pad
        // holds it in PAUSED with no error anywhere).
        const std::string audio = es.audio
            ? std::format("{}! {}", k_es_audio_appsrc, k_es_audio_tail)
            : std::string {};
        return std::format(
            "{}caps={} ! {}{} ! {} ! mux. {}"
            "{} name=mux streamable=true latency=1000000000 "
            "! rtmp2sink name=osink async-connect=true "
            "funnel name=ddrop ! fakesink sync=false async=false",
            k_es_video_appsrc, chain.appsrc_caps, chain.parser, vci,
            chain.mux_caps, audio, chain.flv_mux);
      }
      case output_proto::hls: {
        // The same remux as the srt/rist ES branch — the ring holds access
        // units, not a transport stream — with the segmenter as the carrier.
        // The audio branch stops at `acaps` because the audio es_ring existing
        // IS the evidence audio exists, so the segmenter's audio pad is
        // requested at build time (attach_es_audio_branch).
        const std::string audio = es.audio
            ? std::format("{}! {}", k_es_audio_appsrc, k_es_audio_tail)
            : std::string {};
        return std::format("{}caps={} ! {}{} ! {} ! hsink.video {}{}",
                           k_es_video_appsrc,
                           chain.appsrc_caps,
                           chain.parser,
                           vci,
                           es_mux_caps(es.video_codec, /*mpegts=*/true),
                           audio,
                           hls_segmenter(hls_dir));
      }
    }
    return {};
  }

  if (transcode.target == transcode_target::none) {
    // Copy-only templates — byte-identical to the pre-transcode tier. An rtmp
    // copy keeps legacy flvmux; only h265 transcode opts into eflvmux.
    switch (proto) {
      case output_proto::srt:
        return std::string {k_appsrc}
            + "! tsparse alignment=7 "
              "! srtsink name=osink wait-for-connection=false";
      case output_proto::rist:
        return std::string {k_appsrc}
            + "! tsparse alignment=7 ! ristsink name=osink";
      case output_proto::rtmp:
      case output_proto::rtmps:
        // The demuxer is left unchained: a `d.` link binds whichever pad
        // tsdemux announces first, and a TS may announce its audio pad first.
        // The branches are named and demux_pad_added links each pad to the
        // branch its caps belong to: video/x-h264 -> vq, audio/mpeg -> aq,
        // everything else -> the ddrop funnel.
        //
        // The audio branch ends at `acaps` and is attached to the muxer only
        // when the source TS exposes an audio pad, so flvmux never holds a
        // capless audio pad and video publishes on the first frame.
        return std::string {k_appsrc}
            + "! tsparse set-timestamps=true alignment=7 "
              "! tsdemux name=d "
              "queue name=vq ! h264parse config-interval=-1 "
              "! video/x-h264,stream-format=avc,alignment=au ! mux. "
            + rtmp_audio_branch(false)
            + "flvmux name=mux streamable=true latency=1000000000 "
              "! rtmp2sink name=osink async-connect=true "
              "funnel name=ddrop ! fakesink sync=false async=false";
      case output_proto::hls:
        // Copy: the parser is chosen by the DECLARED ingest codec and the
        // elementary stream goes into mpegtsmux untouched — an H.265 ingest
        // reaching an HLS destination without a re-encode is the point of this
        // type. The shape mirrors the rtmp copy branch: the demuxer is
        // unchained so demux_pad_added routes each pad to its branch, and the
        // audio branch is attached only when the TS exposes an audio pad.
        return std::format(
            "{}! tsparse set-timestamps=true alignment=7 ! tsdemux name=d "
            "queue name=vq ! {} config-interval=-1 ! {} ! hsink.video "
            "{}{}",
            k_appsrc,
            es_chain_for(es.video_codec).parser,
            es_mux_caps(es.video_codec, /*mpegts=*/true),
            rtmp_audio_branch(false),
            hls_segmenter(hls_dir));
    }
    return {};
  }

  // Transcode targets are h264, h265 and av1. av1 is representable, but only over
  // the MPEG-TS carriers: flvmux/eflvmux expose no video/x-av1 caps, so
  // validate_transcode_targets refuses av1 -> rtmp/rtmps at /start and it can
  // never reach the rtmp cases below.
  const std::string enc = encoder != nullptr ? encoder : "";
  const std::string parse = transcode_target_parser(transcode.target);

  // The encoder is handed 4:2:0 8-bit and nothing else. Every destination this
  // product serves is 4:2:0, the decode stage publishes NV12, and the two
  // encoders' sink caps are wide (x264enc lists Y444/I422/I420_10LE, vah264enc
  // lists the VA memory variants of the same set) -- so an unconstrained link
  // lets negotiation pick a 4:4:4 or 10-bit layout, and the muxer then carries a
  // High 4:4:4 10-bit stream that the destination cannot decode. The filter
  // states the format rather than converting it: a stream that does not satisfy
  // it fails to negotiate instead of silently changing profile. Placed after the
  // scaler so the scaler's own output is constrained by it too.
  constexpr std::string_view k_raw_prefix = "video/x-raw,";

  // An output size is applied to the RAW frames BEFORE the encoder, so the
  // destination receives the size it was promised rather than the ingest size.
  //
  // Scaling runs on the GPU (vapostproc), which accepts plain system-memory frames
  // and uploads internally -- so the frame ring stays a GStreamer-free byte arena
  // and needs no change. Measured on the 1080p-upscale this tier actually performs
  // (600 frames = 10 s of video, wall/video, below 1.0 is faster than realtime):
  //
  //                1080p->1440p   1080p->2160p
  //   CPU bilinear      0.71           1.13   <- fails realtime
  //   CPU lanczos       0.71           1.21   <- fails realtime
  //   GPU vapostproc    0.44           0.75
  //
  // Two conclusions. The CPU scaler CANNOT hold realtime when the ladder is climbed
  // to 2160p, so this is what makes that tier possible rather than an optimisation
  // of it. And the GPU is ~40% faster at 1440p too, where the CPU was only just
  // keeping ahead. vapostproc selects its own filtering, so the separate
  // videoscale method=lanczos choice disappears with it.
  //
  // The size is applied to frames on their way INTO the encoder, so a destination
  // receives the size it was promised rather than the ingest size.
  // gst_parse_launch cannot carry two adjacent `video/x-raw,...` capsfilters --
  // it reads the bare second one as an element named "video" -- so the scaler
  // size and the format pin must be ONE filter, not the two they would each
  // emit.
  std::string scale;
  std::string size;
  if (transcode.scale_width > 0 && transcode.scale_height > 0) {
    scale = "vapostproc ! ";
    size = std::format("width={},height={},", transcode.scale_width,
                       transcode.scale_height);
  }
  const std::string k_raw_nv12 =
      std::format("{}{}format=NV12 ! ", k_raw_prefix, size);

  switch (proto) {
    case output_proto::rtmp:
    case output_proto::rtmps: {
      const char* mux = transcode_muxer(proto, transcode.target);
      // The profile is stated in caps, not a property: the VA encoders expose no
      // profile property at all (vah264enc's and vah265enc's GStreamer property
      // lists are identical and contain none), so caps are the only way. It has to
      // be stated because two defaults depend on it -- `cabac` is true and
      // "requires main profile at least", `dct8x8` is true and "requires high
      // profile at least" -- so with no profile requested, both defaults ran
      // against a profile that may not have permitted them. h264 asks for high
      // (the superset, and what YouTube accepts); h265 asks for main, the
      // interoperable choice for HEVC.
      const std::string vcaps =
          transcode_video_caps(transcode.target, /*mpegts=*/false);
      // Standby enabled: the encode chain is identical; only the audio source
      // changes. The per-output tsdemux is gone because the stage already
      // parsed the audio AUs and publishes them into the audio es_ring, and
      // `acaps` is linked to the muxer at build time. Video still comes from
      // the shared frame ring, so nothing about the encoder changes.
      if (es.enabled) {
        const std::string audio = es.audio
            ? std::format("{}! {}", k_es_audio_appsrc, rtmp_audio_branch(true))
            : std::string {};
        return std::format(
            "{}! queue ! {}{}{} name=venc ! {} config-interval=-1 ! {} ! mux. "
            "{}{} name=mux streamable=true "
            "! rtmp2sink name=osink async-connect=true sync=false "
            "funnel name=ddrop ! fakesink sync=false async=false",
            k_appsrc, scale, k_raw_nv12, enc, parse, vcaps, audio, mux);
      }
      // Encoded video is driven from the shared frame ring; audio is read from
      // the ts_ring and re-encoded into the declared output format by the
      // branch (see rtmp_audio_branch). h265 uses the Enhanced FLV muxer
      // (eflvmux) — legacy flvmux cannot carry H.265.
      //
      // Audio is optional and video is not: the branch is attached only when the
      // source TS exposes an audio pad, and an error raised inside it degrades
      // the output to video-only instead of retiring the attempt
      // (degrade_audio_branch). Nothing in the branch asserts a property of the
      // ingest: the declared 48 kHz stereo is what the branch CONVERTS to.
      return std::format(
          "{}! queue ! {}{}{} name=venc ! {} config-interval=-1 ! {} ! mux. "
          "{}! tsparse set-timestamps=true alignment=7 ! tsdemux name=ad "
          "{}"
          "{} name=mux streamable=true "
          // The transcode sink does not sync to the pipeline clock. Its input is
          // a live drop-oldest ring: pacing the encoder by the output clock
          // makes every transient downstream delay a permanent deficit, because
          // the frames needed to catch up have already been dropped by the
          // ring. The media is live, so its pacing comes from ingest.
          "! rtmp2sink name=osink async-connect=true sync=false "
          "funnel name=ddrop ! fakesink sync=false async=false",
          k_appsrc,
          scale,
          k_raw_nv12,
          enc,
          parse,
          vcaps,
          k_audio_appsrc,
          rtmp_audio_branch(true),
          mux);
    }
    case output_proto::srt: {
      // Re-encoded video to a fresh TS. AAC is carried only on the rtmp path;
      // the srt/rist transcode chain is video-only.
      // enable-custom-mappings is set ONLY for av1: mpegtsmux has no standard
      // stream_type for it ("custom mappings for which there are no official
      // specifications"), so without the flag the mux never negotiates. Setting
      // it for h264/h265 would change their stream_type mapping for no reason.
      const char* custom = transcode.target == transcode_target::av1
          ? " enable-custom-mappings=true" : "";
      return std::format(
          "{}! queue ! {}{}{} name=venc ! {} config-interval=-1 ! {} "
          "! mpegtsmux alignment=7{} "
          "! srtsink name=osink wait-for-connection=false",
          k_appsrc,
          scale,
          k_raw_nv12,
          enc,
          parse,
          transcode_video_caps(transcode.target, /*mpegts=*/true),
          custom);
    }
    case output_proto::rist: {
      const char* custom = transcode.target == transcode_target::av1
          ? " enable-custom-mappings=true" : "";
      return std::format(
          "{}! queue ! {}{}{} name=venc ! {} config-interval=-1 ! {} "
          "! mpegtsmux alignment=7{} ! ristsink name=osink",
          k_appsrc,
          scale,
          k_raw_nv12,
          enc,
          parse,
          transcode_video_caps(transcode.target, /*mpegts=*/true),
          custom);
    }
    case output_proto::hls: {
      // Video: the same decode -> convert -> encode chain as every other
      // carrier, then the target's parser (config-interval repeats the
      // sequence header, so a segment that begins mid-GOP still decodes) and
      // the segmenter. h264/h265 only: av1 -> hls is refused at /start.
      //
      // Audio is optional and video is not, exactly as on the rtmp path: it is
      // attached when the source TS exposes an audio pad (or offered from the
      // audio es_ring under standby) and an error inside it degrades the output
      // to video-only rather than retiring the attempt.
      const std::string audio = es.enabled
          ? (es.audio
                 ? std::format("{}! {}", k_es_audio_appsrc,
                               rtmp_audio_branch(true))
                 : std::string {})
          : std::string {k_audio_appsrc}
              + "! tsparse set-timestamps=true alignment=7 "
                "! tsdemux name=ad "
              + rtmp_audio_branch(true);
      return std::format(
          "{}! queue ! {}{}{} name=venc ! {} config-interval=-1 ! {} "
          "! hsink.video {}{}",
          k_appsrc, scale, k_raw_nv12, enc, parse,
          transcode_video_caps(transcode.target, /*mpegts=*/true), audio,
          hls_segmenter(hls_dir));
    }
  }
  return {};
}

// ---------------------------------------------------------------------------
// Graph construction (the product's build path)
// ---------------------------------------------------------------------------
//
// output_template() assembles every output shape element-by-element. Each link
// is stated explicitly, so the class of bug this migration exists to remove --
// gst_parse_launch treating an unlinked `queue` as a separate chain head and
// building a branch attached to nothing -- is not expressible here. The shapes
// match output_template_string() exactly; pipeline_build_test holds the two in
// step.
//
// The muxer's video/audio pads are REQUEST pads. Video is requested and linked
// here at build time; audio is deliberately left for attach_*_audio_branch to
// request, because a starved audio pad holds flvmux in PAUSED with no error.
auto output_template(output_proto proto,
                     const transcode_config& transcode,
                     const char* encoder,
                     const es_input_spec& es,
                     const std::string& hls_dir,
                     std::string& err,
                     GstElement** out_encoder) -> GstElement*
{
  // A segmenter needs a directory to write into; with none there is nothing to
  // build, and no graph is better than one writing to an unconfigured path.
  if (out_encoder != nullptr) {
    *out_encoder = nullptr;
  }
  if (proto == output_proto::hls && hls_dir.empty()) {
    err = "hls output has no spool directory";
    return nullptr;
  }

  constexpr const char* k_mpegts_caps = "video/mpegts,systemstream=true";
  pipeline_builder b;
  const bool es_mode = transcode.target == transcode_target::none && es.enabled;

  // ---- Standby-enabled copy: remux access units from the es_ring ----------
  if (es_mode) {
    const es_video_chain chain = es_chain_for(es.video_codec);
    GstElement* osrc = add_appsrc(b, "osrc", chain.appsrc_caps);
    GstElement* parse = b.add(chain.parser, nullptr);
    GstElement* vcap = b.add("capsfilter", nullptr);
    if (osrc == nullptr || parse == nullptr || vcap == nullptr) {
      b.finish(err);
      return nullptr;
    }
    b.set(parse, "config-interval", -1);
    // The carrier muxer decides the parser's output framing: flvmux/eflvmux
    // take the sample-entry form, the MPEG-TS carriers (srt, rist, hls) take
    // byte-stream. Pinning the sample-entry form for every carrier left the TS
    // outputs unlinkable at build time ("no common format").
    const bool mpegts = proto == output_proto::srt
        || proto == output_proto::rist || proto == output_proto::hls;
    b.set_caps(vcap, "caps", es_mux_caps(es.video_codec, mpegts));
    if (!b.link(osrc, parse) || !b.link(parse, vcap)) {
      b.finish(err);
      return nullptr;
    }
    switch (proto) {
      case output_proto::srt:
      case output_proto::rist: {
        GstElement* mux = b.add("mpegtsmux", "mux");
        GstElement* sink = b.add(proto == output_proto::srt ? "srtsink"
                                                           : "ristsink",
                                 "osink");
        if (mux == nullptr || sink == nullptr) {
          b.finish(err);
          return nullptr;
        }
        b.set(mux, "alignment", 7);
        if (proto == output_proto::srt) {
          b.set(sink, "wait-for-connection", false);
        }
        if (!b.link(vcap, mux) || !b.link(mux, sink)) {
          b.finish(err);
          return nullptr;
        }
        GstElement* acaps = nullptr;
        if (es.audio) {
          GstElement* asrc = add_appsrc(b, "asrc",
                                        k_es_audio_appsrc_caps.data());
          if (asrc == nullptr || !add_audio_branch(b, true, asrc)) {
            b.finish(err);
            return nullptr;
          }
          acaps = b.find("acaps");
          if (acaps == nullptr
              || !b.link_into_request(acaps, mux, {"sink_%d"})) {
            b.finish(err);
            return nullptr;
          }
        }
        return b.finish(err);
      }
      case output_proto::rtmp:
      case output_proto::rtmps: {
        GstElement* mux = b.add(chain.flv_mux, "mux");
        GstElement* sink = b.add("rtmp2sink", "osink");
        if (mux == nullptr || sink == nullptr) {
          b.finish(err);
          return nullptr;
        }
        b.set(mux, "streamable", true);
        b.set(mux, "latency", static_cast<guint64>(1000000000));
        b.set(sink, "async-connect", true);
        if (!b.link(vcap, mux) || !b.link(mux, sink)) {
          b.finish(err);
          return nullptr;
        }
        if (es.audio) {
          GstElement* asrc = add_appsrc(b, "asrc",
                                        k_es_audio_appsrc_caps.data());
          if (asrc == nullptr || !add_audio_branch(b, true, asrc)) {
            b.finish(err);
            return nullptr;
          }
        }
        if (!add_drop_funnel(b)) {
          b.finish(err);
          return nullptr;
        }
        return b.finish(err);
      }
      case output_proto::hls: {
        GstElement* hsink = add_hls_segmenter(b, hls_dir, err);
        if (hsink == nullptr
            || !b.link_into_request(vcap, hsink, {"video"})) {
          b.finish(err);
          return nullptr;
        }
        if (es.audio) {
          GstElement* asrc = add_appsrc(b, "asrc",
                                        k_es_audio_appsrc_caps.data());
          if (asrc == nullptr || !add_audio_branch(b, true, asrc)) {
            b.finish(err);
            return nullptr;
          }
        }
        return b.finish(err);
      }
    }
    return nullptr;
  }

  // ---- Copy-only (no re-encode) ------------------------------------------
  if (transcode.target == transcode_target::none) {
    switch (proto) {
      case output_proto::srt:
      case output_proto::rist: {
        GstElement* osrc = add_appsrc(b, "osrc", k_mpegts_caps);
        GstElement* tsparse = b.add("tsparse", nullptr);
        GstElement* sink = b.add(proto == output_proto::srt ? "srtsink"
                                                           : "ristsink",
                                 "osink");
        if (osrc == nullptr || tsparse == nullptr || sink == nullptr) {
          b.finish(err);
          return nullptr;
        }
        b.set(tsparse, "alignment", 7);
        if (proto == output_proto::srt) {
          b.set(sink, "wait-for-connection", false);
        }
        if (!b.link(osrc, tsparse) || !b.link(tsparse, sink)) {
          b.finish(err);
          return nullptr;
        }
        return b.finish(err);
      }
      case output_proto::rtmp:
      case output_proto::rtmps: {
        GstElement* osrc = add_appsrc(b, "osrc", k_mpegts_caps);
        GstElement* tsparse = b.add("tsparse", nullptr);
        GstElement* demux = b.add("tsdemux", "d");
        GstElement* vq = b.add("queue", "vq");
        GstElement* vparse = b.add("h264parse", nullptr);
        GstElement* vcap = b.add("capsfilter", nullptr);
        GstElement* mux = b.add("flvmux", "mux");
        GstElement* sink = b.add("rtmp2sink", "osink");
        if (osrc == nullptr || tsparse == nullptr || demux == nullptr
            || vq == nullptr || vparse == nullptr || vcap == nullptr
            || mux == nullptr || sink == nullptr) {
          b.finish(err);
          return nullptr;
        }
        b.set(tsparse, "set-timestamps", true);
        b.set(tsparse, "alignment", 7);
        b.set(vparse, "config-interval", -1);
        b.set_caps(vcap, "caps",
                   "video/x-h264,stream-format=avc,alignment=au");
        b.set(mux, "streamable", true);
        b.set(mux, "latency", static_cast<guint64>(1000000000));
        b.set(sink, "async-connect", true);
        // The demuxer is left unlinked; demux_pad_added routes each announced
        // pad by caps to vq / aq / the ddrop funnel.
        if (!b.link(osrc, tsparse) || !b.link(tsparse, demux)
            || !b.link(vq, vparse) || !b.link(vparse, vcap)
            || !b.link_into_request(vcap, mux, {"video"})
            || !b.link(mux, sink) || !add_audio_branch(b, false)
            || !add_drop_funnel(b)) {
          b.finish(err);
          return nullptr;
        }
        return b.finish(err);
      }
      case output_proto::hls: {
        const es_video_chain chain = es_chain_for(es.video_codec);
        GstElement* osrc = add_appsrc(b, "osrc", k_mpegts_caps);
        GstElement* tsparse = b.add("tsparse", nullptr);
        GstElement* demux = b.add("tsdemux", "d");
        GstElement* vq = b.add("queue", "vq");
        GstElement* vparse = b.add(chain.parser, nullptr);
        GstElement* vcap = b.add("capsfilter", nullptr);
        if (osrc == nullptr || tsparse == nullptr || demux == nullptr
            || vq == nullptr || vparse == nullptr || vcap == nullptr) {
          b.finish(err);
          return nullptr;
        }
        b.set(tsparse, "set-timestamps", true);
        b.set(tsparse, "alignment", 7);
        b.set(vparse, "config-interval", -1);
        b.set_caps(vcap, "caps", es_mux_caps(es.video_codec, /*mpegts=*/true));
        GstElement* hsink = add_hls_segmenter(b, hls_dir, err);
        if (hsink == nullptr
            || !b.link(osrc, tsparse) || !b.link(tsparse, demux)
            || !b.link(vq, vparse) || !b.link(vparse, vcap)
            || !b.link_into_request(vcap, hsink, {"video"})
            || !add_audio_branch(b, false)) {
          b.finish(err);
          return nullptr;
        }
        return b.finish(err);
      }
    }
    return nullptr;
  }

  // ---- Transcode ---------------------------------------------------------
  const char* enc = encoder != nullptr ? encoder : "";
  const char* parser = transcode_target_parser(transcode.target);

  switch (proto) {
    case output_proto::rtmp:
    case output_proto::rtmps: {
      const char* mux_name = transcode_muxer(proto, transcode.target);
      GstElement* osrc = add_appsrc(b, "osrc", k_mpegts_caps);
      if (osrc == nullptr) {
        b.finish(err);
        return nullptr;
      }
      GstElement* tail = add_transcode_video(
          b, osrc, transcode, enc, parser,
          transcode_video_caps(transcode.target, /*mpegts=*/false), err, out_encoder);
      GstElement* mux = b.add(mux_name, "mux");
      GstElement* sink = b.add("rtmp2sink", "osink");
      if (tail == nullptr || mux == nullptr || sink == nullptr) {
        b.finish(err);
        return nullptr;
      }
      b.set(mux, "streamable", true);
      b.set(sink, "async-connect", true);
      b.set(sink, "sync", false);
      if (!b.link_into_request(tail, mux, {"video"}) || !b.link(mux, sink)) {
        b.finish(err);
        return nullptr;
      }
      if (es.enabled) {
        if (es.audio) {
          GstElement* asrc = add_appsrc(b, "asrc",
                                        k_es_audio_appsrc_caps.data());
          if (asrc == nullptr || !add_audio_branch(b, true, asrc)) {
            b.finish(err);
            return nullptr;
          }
        }
      } else {
        GstElement* asrc = add_appsrc(b, "asrc", k_mpegts_caps);
        GstElement* atsparse = b.add("tsparse", nullptr);
        GstElement* ademux = b.add("tsdemux", "ad");
        if (asrc == nullptr || atsparse == nullptr || ademux == nullptr) {
          b.finish(err);
          return nullptr;
        }
        b.set(atsparse, "set-timestamps", true);
        b.set(atsparse, "alignment", 7);
        if (!b.link(asrc, atsparse) || !b.link(atsparse, ademux)
            || !add_audio_branch(b, true)) {
          b.finish(err);
          return nullptr;
        }
      }
      if (!add_drop_funnel(b)) {
        b.finish(err);
        return nullptr;
      }
      return b.finish(err);
    }
    case output_proto::srt:
    case output_proto::rist: {
      GstElement* osrc = add_appsrc(b, "osrc", k_mpegts_caps);
      if (osrc == nullptr) {
        b.finish(err);
        return nullptr;
      }
      GstElement* tail = add_transcode_video(
          b, osrc, transcode, enc, parser,
          transcode_video_caps(transcode.target, /*mpegts=*/true), err, out_encoder);
      GstElement* mux = b.add("mpegtsmux", nullptr);
      GstElement* sink = b.add(proto == output_proto::srt ? "srtsink"
                                                         : "ristsink",
                               "osink");
      if (tail == nullptr || mux == nullptr || sink == nullptr) {
        b.finish(err);
        return nullptr;
      }
      b.set(mux, "alignment", 7);
      if (transcode.target == transcode_target::av1) {
        b.set(mux, "enable-custom-mappings", true);
      }
      if (proto == output_proto::srt) {
        b.set(sink, "wait-for-connection", false);
      }
      if (!b.link(tail, mux) || !b.link(mux, sink)) {
        b.finish(err);
        return nullptr;
      }
      return b.finish(err);
    }
    case output_proto::hls: {
      GstElement* osrc = add_appsrc(b, "osrc", k_mpegts_caps);
      if (osrc == nullptr) {
        b.finish(err);
        return nullptr;
      }
      GstElement* tail = add_transcode_video(
          b, osrc, transcode, enc, parser,
          transcode_video_caps(transcode.target, /*mpegts=*/true), err, out_encoder);
      GstElement* hsink = add_hls_segmenter(b, hls_dir, err);
      if (tail == nullptr || hsink == nullptr
          || !b.link_into_request(tail, hsink, {"video"})) {
        b.finish(err);
        return nullptr;
      }
      if (es.enabled) {
        if (es.audio) {
          GstElement* asrc = add_appsrc(b, "asrc",
                                        k_es_audio_appsrc_caps.data());
          if (asrc == nullptr || !add_audio_branch(b, true, asrc)) {
            b.finish(err);
            return nullptr;
          }
        }
      } else {
        GstElement* asrc = add_appsrc(b, "asrc", k_mpegts_caps);
        GstElement* atsparse = b.add("tsparse", nullptr);
        GstElement* ademux = b.add("tsdemux", "ad");
        if (asrc == nullptr || atsparse == nullptr || ademux == nullptr) {
          b.finish(err);
          return nullptr;
        }
        b.set(atsparse, "set-timestamps", true);
        b.set(atsparse, "alignment", 7);
        if (!b.link(asrc, atsparse) || !b.link(atsparse, ademux)
            || !add_audio_branch(b, true)) {
          b.finish(err);
          return nullptr;
        }
      }
      return b.finish(err);
    }
  }
  return nullptr;
}

auto output::build_pipeline(std::string& err) -> bool
{
  // The parse string carries NO secrets and NO customer URLs — the sink is
  // created unconfigured (name=osink) and its connect properties are set via
  // g_object_set below. That keeps pipeline strings loggable by definition.
  const bool is_transcode =
      m_cfg.transcode.target != transcode_target::none;
  std::string chosen_encoder;
  if (is_transcode) {
    if (m_frames == nullptr) {
      err = "transcode output has no frame ring";
      return false;
    }
    const auto enc = choose_present(
        transcode_encoder_alternatives(m_cfg.transcode.target),
        &registry_has_element);
    if (!enc) {
      // Preflighted at /start; a race is treated as a retryable build failure.
      err = "no transcode encoder available";
      return false;
    }
    chosen_encoder = *enc;
  }

  const bool is_hls = m_cfg.type == output_proto::hls;
  if (is_hls) {
    // A spool per attempt, emptied first: a segment left behind by an earlier
    // attempt (or an earlier session with the same output id) must never be
    // published as if it were current media, and splitmuxsink numbers from
    // 00000 every time.
    m_hls_spool = hls_spool_dir(m_cfg.id);
    std::error_code ec;
    if (!m_hls_spool.empty()) {
      std::filesystem::remove_all(m_hls_spool, ec);
      std::filesystem::create_directories(m_hls_spool, ec);
    }
    if (m_hls_spool.empty() || ec) {
      err = "hls output has no usable spool directory";
      m_hls_spool.clear();
      return false;
    }
  }

  std::string build_err;
  GstElement* venc = nullptr;
  GstElement* built = output_template(
      m_cfg.type,
      m_cfg.transcode,
      is_transcode ? chosen_encoder.c_str() : nullptr,
      m_es.spec(),
      m_hls_spool,
      build_err,
      is_transcode ? &venc : nullptr);
  {
    std::lock_guard<std::mutex> guard(m_pipe_mutex);
    m_pipeline = built;
  }
  if (m_pipeline == nullptr) {
    err = build_err.empty() ? "could not build the output pipeline" : build_err;
    destroy_pipeline();
    return false;
  }

  m_appsrc = gst_bin_get_by_name(GST_BIN(m_pipeline), "osrc");
  // Cache the encoder the builder handed back, owning a ref like m_appsrc. It
  // is read from the worker thread (probe attachment) and from main.cpp's
  // retarget path, so a stable handle is what the by-name lookups replaced.
  m_encoder = venc != nullptr ? GST_ELEMENT(gst_object_ref(venc)) : nullptr;
  // An hls output has no destination sink element: its destination is the spool
  // directory the segmenter writes into, and what confirms the publish is the
  // uploader's first accepted PUT rather than a buffer reaching a sink pad.
  GstElement* sink =
      is_hls ? nullptr : gst_bin_get_by_name(GST_BIN(m_pipeline), "osink");
  if (m_appsrc == nullptr || (!is_hls && sink == nullptr)) {
    if (sink != nullptr) {
      gst_object_unref(sink);
    }
    err = is_hls ? "pipeline is missing osrc"
                 : "pipeline is missing osrc/osink";
    destroy_pipeline();
    return false;
  }

  gst_app_src_set_max_bytes(GST_APP_SRC(m_appsrc), k_appsrc_default_bytes);

  // Every muxer that takes audio gets its AUs from `asrc`: a transcode output
  // re-encodes them, a copy output in ES mode remuxes them. The cut appsrc only
  // exists when the session has audio, so a video-only session looks exactly
  // like the ts path's video-only case to the muxer.
  if (is_transcode || (m_es.enabled() && m_es.audio != nullptr)) {
    m_audio_appsrc = gst_bin_get_by_name(GST_BIN(m_pipeline), "asrc");
    if (m_audio_appsrc != nullptr) {
      gst_app_src_set_max_bytes(GST_APP_SRC(m_audio_appsrc),
                                k_appsrc_default_bytes);
    }
  }

  if (is_transcode) {
    // The feed thread waits on this mutex when the video appsrc is at its cap;
    // a buffer leaving the appsrc is the event that frees room, so the wait is
    // the pipeline's own pace rather than a timer.
    GstPad* osrc_pad = gst_element_get_static_pad(m_appsrc, "src");
    if (osrc_pad != nullptr) {
      gst_pad_add_probe(osrc_pad, GST_PAD_PROBE_TYPE_BUFFER,
                        &output::appsrc_drained, this, nullptr);
      gst_object_unref(osrc_pad);
    }
    // ---- Encoder tuning: the relay's own mechanics -------------------------
    // This is the RELAY's business, not policy: it is about making the hardware
    // encoder behave correctly for live fan-out. Bitrate and GOP stay the portal's
    // decision (the portal posts them; the relay only carries them).
    //
    // Every set is guarded by has_property, because the three hardware encoders
    // differ -- vaav1enc has no b-frames property, for instance -- and an
    // unguarded set would abort the pipeline for one target while working for
    // another.
    // Take a ref so the existing unref at the end of this block stays correct;
    // the handle itself is the one build cached, not a fresh by-name lookup.
    GstElement* venc = m_encoder != nullptr
        ? GST_ELEMENT(gst_object_ref(m_encoder)) : nullptr;
    if (venc != nullptr) {
      // The target this attempt starts with: the bootstrap rate, which is the
      // declared rate when the link has not been measured and a rate the transit
      // buffer can hold for longer than the publish handshake when it has.
      // confirm_publish() moves the encoder to the measured-link target once the
      // sink has accepted media; until then a rebuild never opens at a rate that
      // fills the buffer inside the handshake.
      const int target_kbps = current_target_kbps();

      // Rate control: CBR. This is also the element default, but it is set
      // explicitly because the whole point of the tier is a predictable stream per
      // destination, and a default is not a guarantee.
      if (has_property(venc, "rate-control")) {
        g_object_set(venc, "rate-control", 2 /* cbr */, nullptr);
      }
      // bitrate=0 means "auto-calculate", which the encoder resolves to a
      // near-lossless rate -- measured at ~440 Mbps for 720p, which starved the
      // other outputs of frames. A CBR encoder with no bitrate is not a
      // configuration, so refuse the silence: log it loudly and leave the encoder
      // alone rather than pretend a target was set.
      if (target_kbps != 0) {
        if (has_property(venc, "bitrate")) {
          g_object_set(venc,
                       "bitrate",
                       static_cast<gint>(target_kbps),
                       nullptr);
          m_applied_bitrate_kbps.store(target_kbps, std::memory_order_relaxed);
        }
      } else {
        m_applied_bitrate_kbps.store(0, std::memory_order_relaxed);
        log(std::format(
            "output {}: no measured link and no bitrate_kbps; the hardware "
            "encoder will auto-calculate a near-lossless rate\n",
            m_cfg.id));
      }
      // Live fan-out: no B-frames and no B-pyramid. Both add encode latency and
      // reordering delay for a stream whose only purpose is to be relayed now.
      if (has_property(venc, "b-frames")) {
        g_object_set(venc, "b-frames", 0, nullptr);
      }
      if (has_property(venc, "b-pyramid")) {
        g_object_set(venc, "b-pyramid", FALSE, nullptr);
      }
      // target-usage 1..7, higher is faster and lower is better quality. Set to
      // the vendor's balanced default (4) explicitly rather than inherited.
      //
      // Measured on this driver (amd VAAPI, RX 9070): 4 and 7 produce
      // byte-identical output in identical time, so the setting is inert here and
      // choosing 7 bought nothing. It is NOT inert on every VAAPI driver, so the
      // value is pinned deliberately rather than left to whatever the driver
      // happens to default to. Do not push it to 1: measured, it OVERRAN the
      // requested bitrate by 24% (37.2 Mbps against a 30 Mbps target), which on a
      // live uplink is exactly the overshoot the rate is there to prevent.
      //
      // Bitrate, not this knob, is what sets picture quality under CBR.
      if (has_property(venc, "target-usage")) {
        g_object_set(venc, "target-usage", 4, nullptr);
      }
      if (m_cfg.transcode.gop != 0 && has_property(venc, "key-int-max")) {
        g_object_set(venc,
                     "key-int-max",
                     static_cast<guint>(m_cfg.transcode.gop),
                     nullptr);
      }
      // Report what was ACTUALLY applied. The bitrate is the one setting whose
      // absence is invisible: the encoder just runs at its auto rate, the output
      // still looks healthy, and the only symptom is the byte rate -- which is
      // exactly how a silent miss here hides. The VA device is reported for the
      // same reason: libva takes the first render node, and on a multi-GPU host
      // naming the node is how an operator can tell which card is encoding.
      {
        gint applied_bitrate = -1;
        guint applied_gop = 0;
        if (has_property(venc, "bitrate")) {
          g_object_get(venc, "bitrate", &applied_bitrate, nullptr);
        }
        if (has_property(venc, "key-int-max")) {
          g_object_get(venc, "key-int-max", &applied_gop, nullptr);
        }
        gchar* va_device = nullptr;
        if (has_property(venc, "device-path")) {
          g_object_get(venc, "device-path", &va_device, nullptr);
        }
        log(std::format(
            "output {}: encoder {} bitrate={} kbps gop={} (connect target "
            "{}/gop {}, declared {} kbps) hardware-required, "
            "va-device={}\n",
            m_cfg.id, chosen_encoder, applied_bitrate, applied_gop,
            target_kbps, m_cfg.transcode.gop, m_cfg.transcode.bitrate_kbps,
            va_device != nullptr ? va_device : "n/a"));
        g_free(va_device);
      }
      gst_object_unref(venc);
    }
    {
      std::lock_guard<std::mutex> guard(m_enc_mutex);
      m_encoder_name = chosen_encoder;
    }
  }

  // ---- connect target (M1.2: the vetted, pinned IP — never re-resolve) ----
  switch (m_cfg.type) {
    case output_proto::srt: {
      const std::string uri =
          std::format("srt://{}:{}", m_cfg.pinned_ip, m_cfg.port);
      g_object_set(sink, "uri", uri.c_str(), nullptr);
      if (!m_cfg.key_or_streamid.empty()) {
        // streamid as a property, never in the URI: URIs are loggable.
        if (!has_property(sink, "streamid")) {
          gst_object_unref(sink);
          err = "srtsink without streamid property";
          return false;
        }
        g_object_set(sink, "streamid", m_cfg.key_or_streamid.c_str(), nullptr);
      }
      break;
    }
    case output_proto::rist: {
      g_object_set(sink,
                   "address", m_cfg.pinned_ip.c_str(),
                   "port", static_cast<guint>(m_cfg.port),
                   nullptr);
      break;
    }
    case output_proto::rtmp:
    case output_proto::rtmps: {
      // Plain rtmp connects to the pinned IP (tcUrl carries the IP — verified
      // against SRS/platform ingests in the M1.6 rig). rtmps keeps the
      // HOSTNAME: TLS certificate validation against the real hostname is
      // itself the rebinding defence for TLS destinations (an attacker's
      // private-IP endpoint cannot present a valid cert for the platform
      // host), and SNI/verification break on a bare IP. Recorded in
      // DECISIONS.md.
      const bool secure = m_cfg.type == output_proto::rtmps;
      const std::string connect_host =
          secure ? m_cfg.host : m_cfg.pinned_ip;
      std::string app = m_cfg.path;
      if (!app.empty() && app.front() == '/') {
        app.erase(0, 1);
      }
      gst_util_set_object_arg(G_OBJECT(sink), "scheme",
                              secure ? "rtmps" : "rtmp");
      g_object_set(sink,
                   "host", connect_host.c_str(),
                   "port", static_cast<guint>(m_cfg.port),
                   "application", app.c_str(),
                   "stream", m_cfg.key_or_streamid.c_str(),
                   nullptr);
      // Audio-degrade observation (TRANSPORT_PROFILE §1.2): a non-AAC audio
      // ES leaves the audio branch unlinked (video-only output) and reports
      // audio_dropped=true instead of failing the output. "d" is the copy
      // path's demux, "ad" the transcode path's audio-only demux.
      for (const char* demux_name : {"d", "ad"}) {
        GstElement* demux = gst_bin_get_by_name(GST_BIN(m_pipeline), demux_name);
        if (demux != nullptr) {
          g_signal_connect(demux, "pad-added",
                           G_CALLBACK(&output::demux_pad_added), this);
          gst_object_unref(demux);
        }
      }
      // Where the feed's frames go after the appsrc: buffers arriving at the
      // encoder and buffers the muxer emits. A pinned appsrc with a low encoder
      // input count is the encoder, a high input count with a low output count
      // is the muxer or the sink.
      if (GstElement* enc =
              m_encoder != nullptr ? GST_ELEMENT(gst_object_ref(m_encoder))
                                   : nullptr;
          enc != nullptr) {
        if (GstPad* pad = gst_element_get_static_pad(enc, "sink");
            pad != nullptr) {
          gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER,
                            &count_buffer_probe, &m_encoder_in, nullptr);
          gst_object_unref(pad);
        }
        gst_object_unref(enc);
      }
      if (GstElement* muxer = gst_bin_get_by_name(GST_BIN(m_pipeline), "mux");
          muxer != nullptr) {
        if (GstPad* pad = gst_element_get_static_pad(muxer, "src");
            pad != nullptr) {
          gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER,
                            &count_buffer_probe, &m_muxer_out, nullptr);
          gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER,
                            &output::muxer_first_buffer, this, nullptr);
          gst_object_unref(pad);
        }
        gst_object_unref(muxer);
      }
      break;
    }
    case output_proto::hls: {
      // No connect target: the ingest is reached by the uploader, over the URL
      // /start carried. Like rtmps, the hostname is kept for the TLS session
      // (SNI and certificate validation against the ingest's own name is the
      // rebinding defence) — the pinned address is not used here.
      //
      // Audio-degrade observation, as on the rtmp path: "d" is the copy path's
      // demux, "ad" the transcode path's audio-only demux.
      for (const char* demux_name : {"d", "ad"}) {
        GstElement* demux = gst_bin_get_by_name(GST_BIN(m_pipeline), demux_name);
        if (demux != nullptr) {
          g_signal_connect(demux, "pad-added",
                           G_CALLBACK(&output::demux_pad_added), this);
          gst_object_unref(demux);
        }
      }
      // Buffers arriving at the segmenter's video pad are what the feed put on
      // the wire: the encoder's output on the transcode path, the parser's on
      // the copy path.
      if (GstElement* hsink = gst_bin_get_by_name(GST_BIN(m_pipeline), "hsink");
          hsink != nullptr) {
        if (GstPad* pad = gst_element_get_static_pad(hsink, "video");
            pad != nullptr) {
          gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER,
                            &count_buffer_probe, &m_encoder_in, nullptr);
          gst_object_unref(pad);
        }
        gst_object_unref(hsink);
      }
      break;
    }
  }
  // The publish signal: a buffer arriving at the destination sink's sink pad is
  // one the sink has taken from the muxer, so the second arrival means the first
  // one's handshake and publish exchange returned and the server is accepting
  // media. Installed for every proto because the verdict only drives the
  // watchdog and the bitrate ramp.
  if (sink != nullptr) {
    if (GstPad* pad = gst_element_get_static_pad(sink, "sink");
        pad != nullptr) {
      gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, &count_buffer_probe,
                        &m_sink_in, nullptr);
      gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, &count_published_probe,
                        &m_publish_probe, nullptr);
      gst_object_unref(pad);
    }
    gst_object_unref(sink);
  }

  m_bus = gst_element_get_bus(m_pipeline);
  return true;
}

auto output::link_pad_to(GstPad* pad,
                         const char* element_name,
                         const char* pad_name) -> bool
{
  if (m_pipeline == nullptr) {
    return false;
  }
  GstElement* element = gst_bin_get_by_name(GST_BIN(m_pipeline), element_name);
  if (element == nullptr) {
    return false;
  }
  // A requested pad (funnel's sink_%u) takes one stream per request; a static
  // pad is a single branch and a second stream of the same kind goes elsewhere.
  GstPad* sink = g_str_has_suffix(pad_name, "%u")
      ? gst_element_request_pad_simple(element, pad_name)
      : gst_element_get_static_pad(element, pad_name);
  bool linked = false;
  if (sink == nullptr) {
    log(std::format("{} has no {} pad\n", element_name, pad_name));
  } else if (gst_pad_is_linked(sink)) {
    log(std::format("{} already carries another demux pad\n", element_name));
  } else {
    const GstPadLinkReturn lr = gst_pad_link(pad, sink);
    linked = lr == GST_PAD_LINK_OK;
    if (!linked) {
      log(std::format("demux pad {} could not join {} ({})\n",
                      GST_PAD_NAME(pad) != nullptr ? GST_PAD_NAME(pad) : "?",
                      element_name, gst_pad_link_get_name(lr)));
    }
  }
  if (sink != nullptr) {
    gst_object_unref(sink);
  }
  gst_object_unref(element);
  return linked;
}

// One rule for every demuxer pad: the branch a pad reaches is decided by the
// pad's caps, never by the order pads are announced in. A pad whose caps no
// branch handles is linked to the drop funnel — a tsdemux src pad left unlinked
// fails the whole pipeline with "streaming stopped, reason=not-linked", so every
// pad gets a peer, and no pad is ever handed to a parser that cannot take it.
// The copy path's demux ("d") has a video branch; the transcode path's ("ad")
// does not, because its video comes from the frame ring.
auto output::demux_pad_added(GstElement* demux,
                             GstPad* pad,
                             gpointer self) -> void
{
  auto* out = static_cast<output*>(self);
  // Which branch this pad can feed is decided by the caps it arrives with --
  // never by its pad name and never by the order tsdemux announces its pads in.
  // A TS can expose its audio pad first, and a chained template link would then
  // put audio into the video branch.
  std::string media;
  bool aac = false;
  GstCaps* caps = gst_pad_get_current_caps(pad);
  if (caps != nullptr) {
    if (gst_caps_get_size(caps) > 0) {
      const GstStructure* str = gst_caps_get_structure(caps, 0);
      if (const char* name = gst_structure_get_name(str); name != nullptr) {
        media = name;
      }
      gint version = 0;
      aac = gst_structure_has_name(str, "audio/mpeg")
          && gst_structure_get_int(str, "mpegversion", &version)
          && (version == 4 || version == 2);
    }
    gst_caps_unref(caps);
  }
  const bool video = media.starts_with("video/");
  const bool audio = media.starts_with("audio/");
  const bool copy_path = g_strcmp0(GST_OBJECT_NAME(demux), "d") == 0;

  if (audio) {
    if (!aac) {
      // An AC-3 (or other) audio ES cannot enter a branch declared as AAC-LC,
      // so it is sunk and reported instead of negotiating a link it can never
      // satisfy. The output publishes video only.
      out->m_audio_dropped.store(true, std::memory_order_relaxed);
      out->log("non-AAC audio ES: output runs video-only (audio_dropped)\n");
      out->sink_into_drop(pad);
      return;
    }
    // Both tiers carry AAC through the same branch: aq -> aacparse -> acaps,
    // attached to the muxer here, i.e. only once the TS has shown it carries
    // audio. A second audio pad, or a link that does not take, is sunk by
    // attach_audio_branch so it cannot stall the muxer.
    out->attach_audio_branch(pad);
    return;
  }

  if (video && copy_path) {
    // The parser in front of the muxer is chosen by the DECLARED ingest codec:
    // an hls copy output carries H.264 or H.265, both remuxed into MPEG-TS
    // without a re-encode. FLV (rtmp/rtmps) carries H.264 only.
    const es_video_chain chain = es_chain_for(out->m_es.spec().video_codec);
    const bool takes_video = out->m_cfg.type == output_proto::hls
        || chain.parser == std::string_view {"h264parse"};
    // The copy path carries the video ES itself, so this pad has to reach its
    // parser whichever position the demuxer exposed it in. A re-describing
    // source (an encoder restart changes its PIDs, so tsdemux announces a
    // replacement video pad) is handled by attach_video_branch, which retires
    // the stale pad the branch was holding instead of refusing the live one.
    if (takes_video && media == chain.appsrc_caps
        && out->attach_video_branch(pad)) {
      return;
    }
    // A video ES this branch cannot carry (FLV refuses everything but H.264;
    // av1 -> hls is refused at /start). Say which one: otherwise the output
    // publishes nothing and reports no reason.
    out->log(std::format("video ES {} cannot enter the {} branch; output runs "
                         "without video\n",
                         media, chain.parser));
  }

  // Video on the transcode path's audio demux (its video comes from the frame
  // ring), a video ES FLV cannot carry, private-data streams, and a pad that
  // arrived without caps. An unlinked demux pad stops the pipeline with
  // "streaming stopped, reason=not-linked", which no reconnect can resolve.
  if (!out->link_pad_to(pad, "ddrop", "sink_%u")) {
    out->log(std::format("demux pad {} has no branch and no drop sink\n",
                         GST_PAD_NAME(pad) != nullptr ? GST_PAD_NAME(pad)
                                                      : "?"));
  }
}

auto output::destroy_pipeline() -> void
{
  GstElement* pipeline = nullptr;
  {
    std::lock_guard<std::mutex> guard(m_pipe_mutex);
    pipeline = m_pipeline;
    m_pipeline = nullptr;
  }
  if (pipeline != nullptr) {
    gst_element_set_state(pipeline, GST_STATE_NULL);
  }
  if (!m_hls_spool.empty()) {
    // The spool is ephemeral: its segments exist between the moment the
    // segmenter closes one and the moment the ingest accepts it, and an attempt
    // that ends leaves nothing behind for the next one to publish.
    std::error_code ec;
    std::filesystem::remove_all(m_hls_spool, ec);
    m_hls_spool.clear();
  }
  {
    std::lock_guard<std::mutex> guard(m_audio_mutex);
    if (m_audio_demux_pad != nullptr) {
      gst_object_unref(m_audio_demux_pad);
      m_audio_demux_pad = nullptr;
    }
    if (m_audio_mux_pad != nullptr) {
      gst_object_unref(m_audio_mux_pad);
      m_audio_mux_pad = nullptr;
    }
  }
  {
    std::lock_guard<std::mutex> guard(m_video_mutex);
    if (m_video_demux_pad != nullptr) {
      gst_object_unref(m_video_demux_pad);
      m_video_demux_pad = nullptr;
    }
  }
  if (m_bus != nullptr) {
    gst_object_unref(m_bus);
    m_bus = nullptr;
  }
  if (m_appsrc != nullptr) {
    gst_object_unref(m_appsrc);
    m_appsrc = nullptr;
  }
  if (m_audio_appsrc != nullptr) {
    gst_object_unref(m_audio_appsrc);
    m_audio_appsrc = nullptr;
  }
  if (m_encoder != nullptr) {
    gst_object_unref(m_encoder);
    m_encoder = nullptr;
  }
  if (pipeline != nullptr) {
    gst_object_unref(pipeline);
  }
}

// ---------------------------------------------------------------------------
// Error classification (§3.6, M1.4)
// ---------------------------------------------------------------------------

auto output::is_codec_terminal(const GError* err, GstElement* src) const
    -> bool
{
  if (m_cfg.type != output_proto::rtmp && m_cfg.type != output_proto::rtmps) {
    return false;  // passthrough outputs have no codec constraint
  }
  // A transcode output was preflighted at /start; a runtime negotiation or
  // encoder failure is retried forever like any other output failure rather
  // than latching a terminal state (the FLV codec rule below governs the
  // copy-only path, where a non-H.264 ES genuinely cannot self-heal).
  if (m_cfg.transcode.target != transcode_target::none) {
    return false;
  }
  // A caps-negotiation / format failure on the FLV path means the elementary
  // stream cannot enter FLV (e.g. H.265 video against flvmux) — that cannot
  // self-heal, so it is the one terminal class. Everything else (connection
  // refused/reset, DNS, auth-shaped closes, timeouts) retries forever.
  const bool format_error =
      (err->domain == GST_STREAM_ERROR
       && (err->code == GST_STREAM_ERROR_FORMAT
           || err->code == GST_STREAM_ERROR_WRONG_TYPE
           || err->code == GST_STREAM_ERROR_CODEC_NOT_FOUND))
      || (err->domain == GST_CORE_ERROR
          && err->code == GST_CORE_ERROR_NEGOTIATION);
  if (!format_error) {
    return false;
  }
  // Only when raised by the mux/parse chain — a sink can also raise
  // WRONG_TYPE-ish errors for transport reasons.
  if (src == nullptr) {
    return true;
  }
  gchar* name = gst_element_get_name(src);
  const bool from_mux_chain = name != nullptr
      && (g_str_has_prefix(name, "mux") || g_str_has_prefix(name, "h264parse")
          || g_str_has_prefix(name, "aacparse")
          || g_str_has_prefix(name, "d"));
  g_free(name);
  return from_mux_chain;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

auto output::start() -> bool
{
  const bool is_transcode =
      m_cfg.transcode.target != transcode_target::none;
  // Every carrier whose muxer takes an audio stream. An hls output's muxer is
  // the segmenter's, and it takes AAC exactly as flvmux does, so a transcode
  // hls output reads the ts_ring for its audio branch too.
  const bool takes_audio_output = m_cfg.type == output_proto::rtmp
      || m_cfg.type == output_proto::rtmps || m_cfg.type == output_proto::hls;
  // Standby enabled: the output reads compressed access units, so it registers
  // an es_ring cursor per stream it needs instead of a ts_ring cursor. There is
  // no TS to read at all on that path.
  const bool es = m_es.enabled();
  // An RTMP/RTMPS transcode output still needs a ts_ring cursor for its AAC
  // audio branch; a video-only srt/rist transcode output does not, so it
  // takes no ts_ring drops. In ES mode the audio comes from the audio es_ring
  // instead, and a srt/rist transcode output is video-only either way.
  const bool needs_ts = !es && (!is_transcode || takes_audio_output);
  const bool needs_es_audio = es && m_es.audio != nullptr
      && (!is_transcode || takes_audio_output);

  const auto unwind = [this]() -> void
  {
    if (m_consumer >= 0) {
      m_ring.remove_consumer(m_consumer);
      m_consumer = -1;
    }
    if (m_es_video_consumer >= 0) {
      m_es.video->remove_consumer(m_es_video_consumer);
      m_es_video_consumer = -1;
    }
    if (m_es_audio_consumer >= 0) {
      m_es.audio->remove_consumer(m_es_audio_consumer);
      m_es_audio_consumer = -1;
    }
  };

  if (needs_ts) {
    m_consumer = m_ring.add_consumer();
    if (m_consumer < 0) {
      set_last_error("no ring consumer slot");
      set_state(run_state::error);
      return false;
    }
  }
  if (es) {
    m_es_video_consumer = m_es.video->add_consumer();
    if (m_es_video_consumer < 0) {
      unwind();
      set_last_error("no video es_ring consumer slot");
      set_state(run_state::error);
      return false;
    }
    if (needs_es_audio) {
      m_es_audio_consumer = m_es.audio->add_consumer();
      if (m_es_audio_consumer < 0) {
        unwind();
        set_last_error("no audio es_ring consumer slot");
        set_state(run_state::error);
        return false;
      }
    }
  }
  if (is_transcode) {
    if (m_frames == nullptr) {
      unwind();
      set_last_error("transcode output has no frame ring");
      set_state(run_state::error);
      return false;
    }
    m_frame_consumer = m_frames->add_consumer();
    if (m_frame_consumer < 0) {
      unwind();
      set_last_error("no frame ring consumer slot");
      set_state(run_state::error);
      return false;
    }
    m_frame_buf.resize(m_frames->capacity());
  }
  m_stopping.store(false, std::memory_order_release);
  set_state(run_state::starting);
  m_thread = std::thread([this]() -> void { worker(); });
  return true;
}

auto output::stop() -> void
{
  m_stopping.store(true, std::memory_order_release);
  // A feed thread waiting for the appsrc to drain returns on this rather than
  // on its next poll interval.
  m_feed_cv.notify_all();
  // The pipeline goes to NULL BEFORE the join. A worker blocked inside a
  // GStreamer call (a sink connecting, an appsrc push) never observes m_stopping,
  // and the NULL transition is what releases it -- so the join must not be
  // attempted until the pipeline is down, or stop blocks for as long as the
  // block lasts. destroy_pipeline() issues that transition and is idempotent.
  if (GstElement* pipeline_now = pipeline(); pipeline_now != nullptr) {
    gst_element_set_state(pipeline_now, GST_STATE_NULL);
    gst_object_unref(pipeline_now);
  }
  if (m_thread.joinable()) {
    m_thread.join();
  }
  destroy_pipeline();
  if (m_consumer >= 0) {
    m_ring.remove_consumer(m_consumer);
    m_consumer = -1;
  }
  if (m_es_video_consumer >= 0 && m_es.video != nullptr) {
    m_es.video->remove_consumer(m_es_video_consumer);
    m_es_video_consumer = -1;
  }
  if (m_es_audio_consumer >= 0 && m_es.audio != nullptr) {
    m_es.audio->remove_consumer(m_es_audio_consumer);
    m_es_audio_consumer = -1;
  }
  if (m_frame_consumer >= 0 && m_frames != nullptr) {
    m_frames->remove_consumer(m_frame_consumer);
    m_frame_consumer = -1;
  }
  if (m_state.load(std::memory_order_acquire) != run_state::error) {
    set_state(run_state::stopped);
  }
}

auto output::worker() -> void
{
  auto backoff = std::chrono::duration_cast<std::chrono::milliseconds>(
      k_backoff_initial);

  bool first_attempt = true;
  while (!m_stopping.load(std::memory_order_acquire)) {
    // A pinned address is a property of the ATTEMPT, not of the session: the
    // /start pin is used as-is for the first connect, and every reconnect
    // re-resolves and re-vets the name first. A platform that retires or
    // rebalances an address therefore costs one backoff interval, not the rest
    // of the session. The egress policy is applied to the fresh answer, so a
    // name that rebinds to a private address is refused and the previous pin is
    // kept (the connect then fails on its own, visibly) rather than followed.
    if (!first_attempt && m_repin
        && !m_stopping.load(std::memory_order_acquire)) {
      output_config fresh = m_cfg;
      if (m_repin(fresh)) {
        if (fresh.pinned_ip != m_cfg.pinned_ip) {
          log("re-resolved " + m_cfg.host + ": new address\n");
          m_cfg.pinned_ip = fresh.pinned_ip;
        }
      } else {
        log("re-resolve refused; keeping the pinned address\n");
      }
    }
    first_attempt = false;

    const auto attempt_started = std::chrono::steady_clock::now();
    const bool retryable = run_once();
    destroy_pipeline();
    if (!retryable) {
      return;  // terminal: state already error
    }
    if (m_stopping.load(std::memory_order_acquire)) {
      return;
    }

    // §3.6 backoff: 1 s → ×2 → cap 30 s, forever. A run that stayed up past
    // k_stable_after resets the ladder.
    if (std::chrono::steady_clock::now() - attempt_started > k_stable_after) {
      backoff = std::chrono::duration_cast<std::chrono::milliseconds>(
          k_backoff_initial);
    }
    set_state(run_state::reconnecting);
    m_reconnects.fetch_add(1, std::memory_order_relaxed);
    log(std::format("reconnecting in {} ms\n", backoff.count()));

    const auto wake = std::chrono::steady_clock::now() + backoff;
    while (!m_stopping.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < wake)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    backoff = std::min(
        backoff * 2,
        std::chrono::duration_cast<std::chrono::milliseconds>(k_backoff_cap));
  }
}

auto output::run_once() -> bool
{
  set_state(run_state::starting);
  m_audio_dropped.store(false, std::memory_order_relaxed);
  // Per-attempt publish state: every attempt starts unpublished, whatever the
  // previous one reached, so the connect window and the bootstrap rate apply to
  // a rebuild exactly as they do to a fresh session.
  m_publish_confirmed.store(false, std::memory_order_release);
  m_sink_in.store(0, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> guard(m_feed_mutex);
    m_pin_since = {};
  }

  std::string err;
  if (!build_pipeline(err)) {
    set_last_error(err);
    log("pipeline build failed: " + err + "\n");
    return true;  // element presence was pre-checked; treat as retryable
  }

  if (gst_element_set_state(m_pipeline, GST_STATE_PLAYING)
      == GST_STATE_CHANGE_FAILURE)
  {
    set_last_error("pipeline refused PLAYING");
    return true;
  }

  m_run_started = std::chrono::steady_clock::now();
  m_audio_linked.store(false, std::memory_order_relaxed);
  if (m_es.enabled() && m_es.audio != nullptr
      && (m_cfg.type == output_proto::rtmp || m_cfg.type == output_proto::rtmps
          || m_cfg.type == output_proto::hls)) {
    // ES mode: there is no demux pad-added to wait for, so the muxer's audio
    // pad is linked here, once per attempt, before the first AU is pushed.
    attach_es_audio_branch();
  }
  m_first_video_push = std::chrono::steady_clock::time_point {};
  m_muxer_audio_logged.store(false);
  m_first_output_logged.store(false);
  m_feed = feed_stats {};
  m_feed.since = m_run_started;

  // An hls output's sink is the spool directory, so the publisher is a thread
  // of its own, alive for exactly this attempt: it is destroyed on every return
  // below (before the worker recycles the pipeline and the spool).
  std::unique_ptr<hls_uploader> uploader;
  if (m_cfg.type == output_proto::hls) {
    uploader = std::make_unique<hls_uploader>(
        m_cfg.url,
        m_hls_spool,
        &m_bytes_published,
        &m_frames_published,
        [this]() -> void { confirm_publish(); },
        [this](const std::string& msg) -> void { log(msg + "\n"); },
        hls_uploader::timing {});
    uploader->start();
  }

  std::vector<uint8_t> buf(k_read_chunk);
  bool announced_running = false;
  bool video_caps_set = false;

  while (!m_stopping.load(std::memory_order_acquire)) {
    // 1) bus: errors / EOS / state transitions, non-blocking.
    while (m_bus != nullptr) {
      GstMessage* msg = gst_bus_pop_filtered(
          m_bus,
          static_cast<GstMessageType>(GST_MESSAGE_ERROR | GST_MESSAGE_EOS
                                      | GST_MESSAGE_STATE_CHANGED));
      if (msg == nullptr) {
        break;
      }
      bool failed = false;
      bool terminal = false;
      switch (GST_MESSAGE_TYPE(msg)) {
        case GST_MESSAGE_ERROR: {
          GError* gerr = nullptr;
          gchar* dbg = nullptr;
          gst_message_parse_error(msg, &gerr, &dbg);
          const std::string text = redact_secret(
              (gerr != nullptr && gerr->message != nullptr) ? gerr->message
                                                            : "unknown",
              m_cfg.key_or_streamid);
          // The element name is ours (venc/mux/h264parse/...), so naming it is
          // safe and it is the only way to tell a negotiation failure in the
          // encoder chain from the sink's transport error. The GError domain,
          // code and debug string are logged too: "Internal data stream error."
          // is the same text for a negotiation failure, a not-negotiated flow
          // return and a broken pad link, so the message alone cannot be acted
          // on. Both the message and the debug string go through the same
          // redaction as last_error.
          GstObject* src_obj = GST_MESSAGE_SRC(msg);
          const char* who = (src_obj != nullptr && GST_OBJECT_NAME(src_obj))
              ? GST_OBJECT_NAME(src_obj) : "?";
          const char* domain = (gerr != nullptr && gerr->domain != 0)
              ? g_quark_to_string(gerr->domain) : "none";
          const int code = gerr != nullptr ? gerr->code : 0;
          const std::string debug = redact_secret(
              dbg != nullptr ? dbg : "", m_cfg.key_or_streamid);
          log(std::format("bus error from {}: domain={} code={} ({}) debug={}\n",
                          who, domain != nullptr ? domain : "none", code, text,
                          debug.empty() ? "-" : debug));
          if (is_audio_branch_element(who)) {
            // Audio is optional: an error raised inside the audio branch is
            // contained there, so an attempt that is publishing video keeps
            // publishing it.
            if (gerr != nullptr) {
              g_error_free(gerr);
            }
            g_free(dbg);
            degrade_audio_branch(
                std::format("{}: {}", who, text.empty() ? "error" : text));
            break;
          }
          terminal = is_codec_terminal(gerr, GST_ELEMENT(src_obj));
          set_last_error(terminal ? "rtmp_codec_unsupported" : text);
          if (gerr != nullptr) {
            g_error_free(gerr);
          }
          g_free(dbg);
          failed = true;
          break;
        }
        case GST_MESSAGE_EOS:
          set_last_error("unexpected EOS");
          failed = true;
          break;
        case GST_MESSAGE_STATE_CHANGED: {
          if (GST_MESSAGE_SRC(msg) == GST_OBJECT(m_pipeline)) {
            GstState newstate = GST_STATE_VOID_PENDING;
            gst_message_parse_state_changed(msg, nullptr, &newstate, nullptr);
            if (newstate == GST_STATE_PLAYING && !announced_running) {
              announced_running = true;
              set_state(run_state::running);
              log("running\n");
            }
          }
          break;
        }
        default:
          break;
      }
      gst_message_unref(msg);
      if (failed) {
        if (terminal) {
          set_state(run_state::error);
          log("terminal: rtmp_codec_unsupported\n");
          return false;
        }
        return true;
      }
    }

    // 2) publish state: the sink's second buffer is the point where the handshake
    // and publish exchange of the first one have returned, so the connect window
    // no longer applies and the encoder ramps to the measured-link target.
    if (!m_publish_confirmed.load(std::memory_order_acquire)
        && m_sink_in.load(std::memory_order_relaxed)
            >= k_publish_confirm_buffers)
    {
      confirm_publish();
    }

    // 2b) the uploader's watchdogs: an ingest that has accepted nothing within
    // the connect window, or has stopped accepting segments within the stall
    // window, ends the attempt so the worker rebuilds this output alone — the
    // verdict a network sink reaches through its transit buffer.
    if (uploader != nullptr && uploader->failed()) {
      set_last_error(uploader->last_error());
      log(std::format("hls uploader: {}\n", uploader->last_error()));
      return true;
    }

    // 3) feed: ring → appsrc, gated on the appsrc's own level. While the sink
    // is draining, the gate never closes and the feed runs at ingest rate; once
    // the queue is pinned at its cap it holds this cursor instead of pushing,
    // and the ring's per-consumer drop-oldest takes the backlog at TS-packet
    // boundaries. A hold that outlives the stall window ends the attempt, so
    // the worker rebuilds this output alone.
    if (m_cfg.transcode.target != transcode_target::none) {
      if (!feed_transcode(video_caps_set)) {
        return true;  // attempt over: flushing appsrc or stopping
      }
      continue;
    }
    if (m_es.enabled()) {
      if (!feed_es_copy()) {
        return true;  // attempt over: flushing appsrc or stopping
      }
      continue;
    }
    if (!gate_copy_appsrc()) {
      return true;  // attempt over: stalled sink, or stopping
    }
    const std::size_t got =
        m_ring.read(m_consumer, buf.data(), buf.size(), k_read_timeout);
    if (got == 0) {
      continue;  // timeout tick: re-check bus/stop; or ring closed → stop soon
    }
    GstBuffer* gbuf = gst_buffer_new_allocate(nullptr, got, nullptr);
    gst_buffer_fill(gbuf, 0, buf.data(), got);
    if (gst_app_src_push_buffer(GST_APP_SRC(m_appsrc), gbuf) != GST_FLOW_OK) {
      set_last_error("appsrc rejected buffer (pipeline flushing)");
      return true;
    }
    m_bytes_pushed.fetch_add(got, std::memory_order_relaxed);
  }
  return true;  // stopping
}

// A copy output's video branch (vq -> parser -> mux.video) takes exactly one
// demux pad. A re-describing source -- an encoder restart changes its PIDs, so
// tsdemux announces a second video pad mid-session -- would otherwise leave the
// branch holding the dead pad: the new pad is refused ("already carries another
// demux pad"), video never reaches the parser, and the parser EOSes with "No
// valid frames" long after the feed is live again. So the newest video pad wins:
// the stale pad is unlinked and sunk, then the live pad is linked in its place.
auto output::attach_video_branch(GstPad* demux_pad) -> bool
{
  std::lock_guard<std::mutex> guard(m_video_mutex);
  GstElement* vq = gst_bin_get_by_name(GST_BIN(m_pipeline), "vq");
  if (vq == nullptr) {
    return false;
  }
  GstPad* vq_sink = gst_element_get_static_pad(vq, "sink");
  if (vq_sink == nullptr) {
    gst_object_unref(vq);
    return false;
  }
  const bool same_pad = m_video_demux_pad == demux_pad;
  if (!same_pad && gst_pad_is_linked(vq_sink)) {
    bool holds_ours = false;
    if (m_video_demux_pad != nullptr) {
      GstPad* peer = gst_pad_get_peer(m_video_demux_pad);
      holds_ours = peer == vq_sink;
      if (peer != nullptr) {
        gst_object_unref(peer);
      }
    }
    if (!holds_ours) {
      // vq is held by a pad this branch does not own; leave it alone.
      gst_object_unref(vq_sink);
      gst_object_unref(vq);
      return false;
    }
    gst_pad_unlink(m_video_demux_pad, vq_sink);
    sink_into_drop(m_video_demux_pad);
    log(std::format("video source re-described; retired demux pad {}\n",
                    GST_PAD_NAME(m_video_demux_pad) != nullptr
                        ? GST_PAD_NAME(m_video_demux_pad)
                        : "?"));
  }
  const bool linked =
      same_pad || gst_pad_link(demux_pad, vq_sink) == GST_PAD_LINK_OK;
  if (linked) {
    if (m_video_demux_pad != nullptr) {
      gst_object_unref(m_video_demux_pad);
    }
    m_video_demux_pad = GST_PAD(gst_object_ref(demux_pad));
  }
  gst_object_unref(vq_sink);
  gst_object_unref(vq);
  return linked;
}

// flvmux emits nothing until its audio pad carries data, so an audio pad it was
// given but never receives data on holds the sink in PAUSED with no error
// anywhere. The muxer's audio pad is therefore requested HERE, from the demux's
// audio pad-added signal: the presence of that pad is the TS saying it carries
// an audio stream. A video-only ingest never gets this far and flvmux runs
// with a video pad alone, so nothing time-based decides whether video publishes.
auto output::attach_audio_branch(GstPad* demux_pad) -> void
{
  std::lock_guard<std::mutex> guard(m_audio_mutex);
  if (m_audio_dropped.load(std::memory_order_acquire)) {
    sink_into_drop(demux_pad);
    return;
  }
  if (m_audio_linked.load(std::memory_order_acquire)) {
    // The branch is live. A re-describing source (an encoder restart changes its
    // PIDs, so tsdemux announces a replacement audio pad) hands the aq sink over
    // to the new pad: the old pad is unlinked and sunk, and the branch to the
    // muxer is untouched. A duplicate of the pad already feeding aq is dropped.
    GstElement* aq = gst_bin_get_by_name(GST_BIN(m_pipeline), "aq");
    GstPad* aq_sink = aq != nullptr ? gst_element_get_static_pad(aq, "sink")
                                    : nullptr;
    bool ours = false;
    if (aq_sink != nullptr && m_audio_demux_pad != nullptr) {
      GstPad* peer = gst_pad_get_peer(m_audio_demux_pad);
      ours = peer == aq_sink;
      if (peer != nullptr) { gst_object_unref(peer); }
    }
    if (ours && m_audio_demux_pad != demux_pad) {
      gst_pad_unlink(m_audio_demux_pad, aq_sink);
      sink_into_drop(m_audio_demux_pad);
      if (gst_pad_link(demux_pad, aq_sink) == GST_PAD_LINK_OK) {
        gst_object_unref(m_audio_demux_pad);
        m_audio_demux_pad = GST_PAD(gst_object_ref(demux_pad));
        log(std::format("audio source re-described; retired demux pad {}\n",
                        GST_PAD_NAME(demux_pad) != nullptr ? GST_PAD_NAME(demux_pad)
                                                           : "?"));
      } else {
        sink_into_drop(demux_pad);
      }
    } else {
      sink_into_drop(demux_pad);
    }
    if (aq_sink != nullptr) { gst_object_unref(aq_sink); }
    if (aq != nullptr) { gst_object_unref(aq); }
    return;
  }
  m_audio_linked.store(true, std::memory_order_release);

  GstElement* aq = gst_bin_get_by_name(GST_BIN(m_pipeline), "aq");
  GstElement* acaps = gst_bin_get_by_name(GST_BIN(m_pipeline), "acaps");
  GstElement* mux = muxer_element(m_pipeline);
  if (aq == nullptr || acaps == nullptr || mux == nullptr) {
    if (aq != nullptr) { gst_object_unref(aq); }
    if (acaps != nullptr) { gst_object_unref(acaps); }
    if (mux != nullptr) { gst_object_unref(mux); }
    m_audio_dropped.store(true, std::memory_order_relaxed);
    sink_into_drop(demux_pad);
    return;
  }

  GstPad* aq_sink = gst_element_get_static_pad(aq, "sink");
  const GstPadLinkReturn lr = (aq_sink != nullptr && !gst_pad_is_linked(aq_sink))
      ? gst_pad_link(demux_pad, aq_sink)
      : GST_PAD_LINK_REFUSED;
  if (aq_sink != nullptr) {
    gst_object_unref(aq_sink);
  }
  if (lr != GST_PAD_LINK_OK) {
    log(std::format("audio pad link into the AAC branch failed ({}); output "
                    "runs video-only\n",
                    gst_pad_link_get_name(lr)));
    m_audio_dropped.store(true, std::memory_order_relaxed);
    sink_into_drop(demux_pad);
    gst_object_unref(aq);
    gst_object_unref(acaps);
    gst_object_unref(mux);
    return;
  }

  GstPad* caps_src = gst_element_get_static_pad(acaps, "src");
  // flvmux/eflvmux expose the audio pad template as the literal name "audio",
  // not "audio_%u"; request that first and only fall back to a numbered
  // template.
  GstPad* mux_audio = gst_element_request_pad_simple(mux, "audio");
  if (mux_audio == nullptr) {
    mux_audio = gst_element_request_pad_simple(mux, "audio_%u");
  }
  bool linked = false;
  if (caps_src != nullptr && mux_audio != nullptr) {
    gst_pad_add_probe(mux_audio, GST_PAD_PROBE_TYPE_BUFFER, &count_buffer_probe,
                      &m_audio_frames, nullptr);
    gst_pad_add_probe(mux_audio, GST_PAD_PROBE_TYPE_BUFFER,
                      &output::muxer_audio_first_buffer, this, nullptr);
    linked = gst_pad_link(caps_src, mux_audio) == GST_PAD_LINK_OK;
  }
  if (linked) {
    m_audio_demux_pad = GST_PAD(gst_object_ref(demux_pad));
    m_audio_mux_pad = GST_PAD(gst_object_ref(mux_audio));
    log("source TS carries audio; muxer audio pad linked\n");
  } else {
    // A requested-but-unlinked audio pad is the state that stalls flvmux, and a
    // queue left with a dead-end src peer fills until it blocks tsdemux's
    // streaming thread. Both ends of the branch are therefore released, and the
    // demux pad keeps the output flowing through the drop funnel.
    if (mux_audio != nullptr) {
      gst_element_release_request_pad(mux, mux_audio);
    }
    GstPad* branch_sink = gst_element_get_static_pad(aq, "sink");
    if (branch_sink != nullptr) {
      gst_pad_unlink(demux_pad, branch_sink);
      gst_object_unref(branch_sink);
    }
    sink_into_drop(demux_pad);
    m_audio_dropped.store(true, std::memory_order_relaxed);
    log("AAC branch could not be attached to the muxer; output runs "
        "video-only\n");
  }
  if (caps_src != nullptr) {
    gst_object_unref(caps_src);
  }
  if (mux_audio != nullptr) {
    gst_object_unref(mux_audio);
  }
  gst_object_unref(aq);
  gst_object_unref(acaps);
  gst_object_unref(mux);
}

// ES mode's counterpart of attach_audio_branch: the same muxer-pad link, with
// no demux pad to attach and no pad-added signal to wait for. It runs once per
// attempt at build time, because the audio es_ring's existence is the evidence
// that the session carries audio — on this path there is no TS to ask.
auto output::attach_es_audio_branch() -> void
{
  std::lock_guard<std::mutex> guard(m_audio_mutex);
  if (m_audio_dropped.load(std::memory_order_acquire)
      || m_audio_linked.exchange(true)) {
    return;
  }
  GstElement* acaps =
      m_pipeline != nullptr ? gst_bin_get_by_name(GST_BIN(m_pipeline), "acaps")
                            : nullptr;
  GstElement* mux = muxer_element(m_pipeline);
  if (acaps == nullptr || mux == nullptr) {
    if (acaps != nullptr) { gst_object_unref(acaps); }
    if (mux != nullptr) { gst_object_unref(mux); }
    m_audio_dropped.store(true, std::memory_order_relaxed);
    log("ES audio branch has no acaps/mux; output runs video-only\n");
    return;
  }

  GstPad* caps_src = gst_element_get_static_pad(acaps, "src");
  GstPad* mux_audio = gst_element_request_pad_simple(mux, "audio");
  if (mux_audio == nullptr) {
    mux_audio = gst_element_request_pad_simple(mux, "audio_%u");
  }
  bool linked = false;
  if (caps_src != nullptr && mux_audio != nullptr) {
    gst_pad_add_probe(mux_audio, GST_PAD_PROBE_TYPE_BUFFER, &count_buffer_probe,
                      &m_audio_frames, nullptr);
    gst_pad_add_probe(mux_audio, GST_PAD_PROBE_TYPE_BUFFER,
                      &output::muxer_audio_first_buffer, this, nullptr);
    linked = gst_pad_link(caps_src, mux_audio) == GST_PAD_LINK_OK;
  }
  if (linked) {
    m_audio_mux_pad = GST_PAD(gst_object_ref(mux_audio));
    log("audio es_ring present; muxer audio pad linked\n");
  } else {
    // Same failure rule as the ts path: a requested-but-unlinked audio pad
    // stalls flvmux, so it is released and the output publishes video alone.
    if (mux_audio != nullptr) {
      gst_element_release_request_pad(mux, mux_audio);
    }
    m_audio_dropped.store(true, std::memory_order_relaxed);
    log("ES audio branch could not be attached to the muxer; output runs "
        "video-only\n");
  }
  if (caps_src != nullptr) {
    gst_object_unref(caps_src);
  }
  if (mux_audio != nullptr) {
    gst_object_unref(mux_audio);
  }
  gst_object_unref(acaps);
  gst_object_unref(mux);
}

// An error posted from inside the audio branch retires the branch, not the
// attempt: audio is optional and video is not. The demux pad is unlinked from
// the branch and sunk into the drop funnel so tsdemux keeps streaming; the
// muxer's audio pad is released while it has carried no buffer, and left in
// place (going silent) once it has, because a pad the muxer is already
// multiplexing from is not removed underneath it.
auto output::degrade_audio_branch(std::string_view reason) -> void
{
  // The branch's pads are claimed under the lock and torn down outside it: the
  // streaming thread takes the same lock to attach them.
  GstPad* demux_pad = nullptr;
  GstPad* mux_pad = nullptr;
  {
    std::lock_guard<std::mutex> guard(m_audio_mutex);
    if (m_audio_dropped.exchange(true, std::memory_order_acq_rel)) {
      return;  // this attempt's audio branch is already retired
    }
    demux_pad = m_audio_demux_pad;
    mux_pad = m_audio_mux_pad;
    m_audio_demux_pad = nullptr;
    m_audio_mux_pad = nullptr;
  }
  log(std::format("audio branch retired ({}); output continues video-only\n",
                  reason));

  GstElement* aq =
      m_pipeline != nullptr ? gst_bin_get_by_name(GST_BIN(m_pipeline), "aq")
                            : nullptr;
  if (demux_pad != nullptr) {
    if (aq != nullptr) {
      GstPad* branch_sink = gst_element_get_static_pad(aq, "sink");
      if (branch_sink != nullptr) {
        gst_pad_unlink(demux_pad, branch_sink);
        gst_object_unref(branch_sink);
      }
    }
    sink_into_drop(demux_pad);
    gst_object_unref(demux_pad);
  }
  if (mux_pad != nullptr) {
    GstElement* acaps =
        m_pipeline != nullptr ? gst_bin_get_by_name(GST_BIN(m_pipeline), "acaps")
                              : nullptr;
    GstElement* mux = muxer_element(m_pipeline);
    if (acaps != nullptr) {
      GstPad* caps_src = gst_element_get_static_pad(acaps, "src");
      if (caps_src != nullptr) {
        gst_pad_unlink(caps_src, mux_pad);
        gst_object_unref(caps_src);
      }
      gst_object_unref(acaps);
    }
    if (mux != nullptr) {
      // The first-buffer probe flips m_muxer_audio_logged, so it says whether
      // this attempt's muxer pad has carried anything: an untouched pad is
      // handed back, a streaming one is left to go silent.
      if (!m_muxer_audio_logged.load(std::memory_order_acquire)) {
        gst_element_release_request_pad(mux, mux_pad);
      }
      gst_object_unref(mux);
    }
    gst_object_unref(mux_pad);
  }
  if (aq != nullptr) {
    gst_object_unref(aq);
  }
}

// A demux src pad with nowhere to go fails the pipeline with "streaming
// stopped, reason=not-linked", so pads the output does not consume are sunk
// into the drop funnel.
auto output::sink_into_drop(GstPad* pad) -> void
{
  GstElement* ddrop = gst_bin_get_by_name(GST_BIN(m_pipeline), "ddrop");
  if (ddrop == nullptr) {
    return;
  }
  GstPad* sink = gst_element_request_pad_simple(ddrop, "sink_%u");
  if (sink != nullptr) {
    if (!gst_pad_is_linked(sink)) {
      const GstPadLinkReturn lr = gst_pad_link(pad, sink);
      if (lr != GST_PAD_LINK_OK) {
        log(std::format("pad {} could not be sunk ({}); it stays unlinked\n",
                        GST_PAD_NAME(pad) != nullptr ? GST_PAD_NAME(pad) : "?",
                        gst_pad_link_get_name(lr)));
      }
    }
    gst_object_unref(sink);
  }
  gst_object_unref(ddrop);
}

// Transcode feed: encoded VIDEO comes from the shared decode frame ring; AAC
// AUDIO (rtmp/rtmps only) is copied from the ts_ring, exactly as the copy-only
// path does, so RTMP audio passthrough is unchanged. Returns true when the
// caller should stop the attempt (appsrc gone).
auto output::feed_transcode(bool& video_caps_set) -> bool
{
  const guint64 cap = gst_app_src_get_max_bytes(GST_APP_SRC(m_appsrc));
  const guint64 level =
      gst_app_src_get_current_level_bytes(GST_APP_SRC(m_appsrc));
  ++m_feed.iters;
  m_feed.level_peak = std::max(m_feed.level_peak, static_cast<uint64_t>(level));
  if (m_feed.since == std::chrono::steady_clock::time_point {}) {
    m_feed.since = std::chrono::steady_clock::now();
  }

  // Audio must keep flowing while the video appsrc is at its cap. The muxer
  // (splitmuxsink/flvmux) holds video until every stream reaches the fragment
  // boundary, so a stalled audio branch pins video, which fills this appsrc and
  // blocks the feed below -- and if that block also stopped audio, the muxer
  // could never be unblocked: a deadlock. Pumping audio first and again inside
  // the wait keeps the stream the muxer is waiting on moving.
  if (!pump_audio()) {
    return false;
  }

  if (level >= cap)
  {
    // Backpressure, not a fixed pause: wait for a buffer to leave the appsrc
    // and then push the frame that is next in line. Sleeping for a fixed slice
    // per pass capped the feed at one frame per slice and, with a cap only
    // ~3 frames deep, held it well below the ingest rate while the ring threw
    // the difference away.
    ++m_feed.blocked;
    const auto blocked_started = std::chrono::steady_clock::now();
    const bool room = wait_appsrc_drain(cap);
    m_feed.blocked_ms += std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - blocked_started)
                             .count();
    if (!room) {
      report_feed();
      return false;
    }
  }

  frame_ring::frame_meta vmeta;
  const auto read_started = std::chrono::steady_clock::now();
  const std::size_t vgot =
      m_frames->read(m_frame_consumer, vmeta, m_frame_buf.data(),
                     m_frame_buf.size(), k_read_timeout);

  m_feed.read_ms += std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - read_started)
                        .count();
  if (vgot > 0) {
    ++m_feed.consumed;
    if (!video_caps_set) {
      set_video_caps(vgot, vmeta);
      video_caps_set = true;
    }
    log_muxer_input();
    GstBuffer* gbuf = gst_buffer_new_allocate(nullptr, vgot, nullptr);
    gst_buffer_fill(gbuf, 0, m_frame_buf.data(), vgot);
    GST_BUFFER_PTS(gbuf) = static_cast<GstClockTime>(vmeta.pts);
    GST_BUFFER_DTS(gbuf) = static_cast<GstClockTime>(vmeta.dts);
    if ((vmeta.flags & frame_ring::k_flag_keyframe) == 0U) {
      GST_BUFFER_FLAG_SET(gbuf, GST_BUFFER_FLAG_DELTA_UNIT);
    }
    const auto push_started = std::chrono::steady_clock::now();
    const GstFlowReturn pushed =
        gst_app_src_push_buffer(GST_APP_SRC(m_appsrc), gbuf);
    m_feed.push_ms += std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - push_started)
                          .count();
    if (pushed != GST_FLOW_OK) {
      set_last_error("appsrc rejected buffer (pipeline flushing)");
      return false;
    }
    ++m_feed.pushed;
    m_bytes_pushed.fetch_add(vgot, std::memory_order_relaxed);
    if (m_first_video_push == std::chrono::steady_clock::time_point {}) {
      m_first_video_push = std::chrono::steady_clock::now();
    }
  }

  report_feed();
  return !m_stopping.load(std::memory_order_acquire);
}

// Push whatever audio the branch currently has: AUs from the audio es_ring in
// standby mode, or raw TS chunks from the ts_ring otherwise (the branch
// re-demuxes them itself). No-op when the branch was never attached.
auto output::pump_audio() -> bool
{
  if (m_audio_appsrc == nullptr
      || m_audio_dropped.load(std::memory_order_acquire)) {
    return true;
  }
  if (m_es_audio_consumer >= 0) {
    return feed_es_audio();
  }
  std::vector<uint8_t> abuf(k_read_chunk);
  for (;;) {
    const std::size_t agot = m_ring.read(
        m_consumer, abuf.data(), abuf.size(), std::chrono::milliseconds(0));
    if (agot == 0) {
      return true;
    }
    GstBuffer* gbuf = gst_buffer_new_allocate(nullptr, agot, nullptr);
    gst_buffer_fill(gbuf, 0, abuf.data(), agot);
    if (gst_app_src_push_buffer(GST_APP_SRC(m_audio_appsrc), gbuf)
        != GST_FLOW_OK) {
      return true;  // flushing: the attempt's teardown handles it
    }
    m_bytes_pushed.fetch_add(agot, std::memory_order_relaxed);
  }
}

// Push every audio AU the audio es_ring currently holds. Audio has no keyframe
// notion, so no DELTA_UNIT is set: a muxer treats AAC samples as independent
// frames by format definition. Timestamps come from the stage's au_meta, which
// is where the ingest's audio clock now lives.
auto output::feed_es_audio() -> bool
{
  if (m_es.audio == nullptr || m_es_audio_consumer < 0
      || m_audio_appsrc == nullptr || m_es_audio_buf.empty()) {
    return true;
  }
  for (;;) {
    es_ring::au_meta meta;
    const std::size_t got = m_es.audio->read(
        m_es_audio_consumer, meta, m_es_audio_buf.data(),
        m_es_audio_buf.size(), std::chrono::milliseconds(0));
    if (got == 0) {
      return true;
    }
    GstBuffer* gbuf = gst_buffer_new_allocate(nullptr, got, nullptr);
    gst_buffer_fill(gbuf, 0, m_es_audio_buf.data(), got);
    // A negative timestamp is the stage saying "unknown"; do-timestamp=true on
    // the appsrc then stamps the buffer from the pipeline clock, which is the
    // same fallback the frame-ring path relies on.
    if (meta.pts_ns >= 0) {
      GST_BUFFER_PTS(gbuf) = static_cast<GstClockTime>(meta.pts_ns);
    }
    if (meta.dts_ns >= 0) {
      GST_BUFFER_DTS(gbuf) = static_cast<GstClockTime>(meta.dts_ns);
    }
    if (gst_app_src_push_buffer(GST_APP_SRC(m_audio_appsrc), gbuf)
        != GST_FLOW_OK) {
      set_last_error("audio appsrc rejected buffer (pipeline flushing)");
      return false;
    }
    m_bytes_pushed.fetch_add(got, std::memory_order_relaxed);
  }
}

// Copy feed in ES mode: one video AU per pass from the video es_ring, plus
// whatever audio the audio es_ring holds. The video push is gated on the
// appsrc's level, so a stalled sink holds this cursor and the es_ring's
// drop-oldest takes over at AU boundaries — the same invariant as the ts path,
// at AU granularity instead of packet granularity.
auto output::feed_es_copy() -> bool
{
  if (!feed_es_audio()) {
    return false;
  }
  if (m_appsrc == nullptr || m_es.video == nullptr || m_es_video_consumer < 0) {
    return !m_stopping.load(std::memory_order_acquire);
  }
  if (!gate_copy_appsrc()) {
    return false;  // attempt over: stalled sink, or stopping
  }
  ++m_feed.iters;
  es_ring::au_meta meta;
  const auto read_started = std::chrono::steady_clock::now();
  const std::size_t got = m_es.video->read(
      m_es_video_consumer, meta, m_es_video_buf.data(), m_es_video_buf.size(),
      k_read_timeout);
  m_feed.read_ms += std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - read_started)
                        .count();
  if (got == 0) {
    return !m_stopping.load(std::memory_order_acquire);
  }
  ++m_feed.consumed;
  GstBuffer* gbuf = gst_buffer_new_allocate(nullptr, got, nullptr);
  gst_buffer_fill(gbuf, 0, m_es_video_buf.data(), got);
  // PTS/DTS and the keyframe flag travel with the AU: the parser cannot recover
  // either from the bytes alone once B-frames are in play, and a muxer that is
  // not told which frames are keyframes cannot write a seekable index.
  if (meta.pts_ns >= 0) {
    GST_BUFFER_PTS(gbuf) = static_cast<GstClockTime>(meta.pts_ns);
  }
  if (meta.dts_ns >= 0) {
    GST_BUFFER_DTS(gbuf) = static_cast<GstClockTime>(meta.dts_ns);
  }
  if (!meta.keyframe) {
    GST_BUFFER_FLAG_SET(gbuf, GST_BUFFER_FLAG_DELTA_UNIT);
  }
  const GstFlowReturn pushed =
      gst_app_src_push_buffer(GST_APP_SRC(m_appsrc), gbuf);
  if (pushed != GST_FLOW_OK) {
    set_last_error("appsrc rejected buffer (pipeline flushing)");
    return false;
  }
  ++m_feed.pushed;
  m_bytes_pushed.fetch_add(got, std::memory_order_relaxed);
  if (m_first_video_push == std::chrono::steady_clock::time_point {}) {
    m_first_video_push = std::chrono::steady_clock::now();
  }
  // /stats reports dropped_bytes for the ts path; on this path loss is counted
  // in whole AUs, so it is reported here rather than left at a silent zero.
  const auto now = std::chrono::steady_clock::now();
  if (m_feed.since != std::chrono::steady_clock::time_point {}
      && now - m_feed.since >= k_feed_stats_period) {
    const double elapsed =
        std::chrono::duration<double>(now - m_feed.since).count();
    log(std::format(
        "ES copy feed: consumed={} pushed={} au_drops={} level={} KiB in {:.1f} s\n",
        m_feed.consumed, m_feed.pushed, dropped_aus(),
        gst_app_src_get_current_level_bytes(GST_APP_SRC(m_appsrc)) / 1024,
        elapsed));
    m_feed = feed_stats {};
    m_feed.since = now;
  }
  return !m_stopping.load(std::memory_order_acquire);
}

auto output::muxer_first_buffer(GstPad* /*pad*/, GstPadProbeInfo* /*info*/,
                                gpointer self) -> GstPadProbeReturn
{
  auto* out = static_cast<output*>(self);
  if (!out->m_first_output_logged.exchange(true)
      && out->m_first_video_push != std::chrono::steady_clock::time_point {}) {
    const double ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now()
                          - out->m_first_video_push)
                          .count();
    out->log(std::format("first published frame: {:.0f} ms after the first "
                         "decoded frame reached the encoder\n",
                         ms));
  }
  return GST_PAD_PROBE_PASS;
}

auto output::muxer_audio_first_buffer(GstPad* pad, GstPadProbeInfo* /*info*/,
                                      gpointer self) -> GstPadProbeReturn
{
  auto* out = static_cast<output*>(self);
  if (out->m_muxer_audio_logged.exchange(true)) {
    // Report once: the caps of one audio stream do not change mid-attempt in
    // the way a video sequence header can.
    return GST_PAD_PROBE_REMOVE;
  }
  GstCaps* caps = gst_pad_get_current_caps(pad);
  std::string rendered = "none";
  if (caps != nullptr) {
    gchar* text = gst_caps_to_string(caps);
    if (text != nullptr) {
      rendered = text;
      g_free(text);
    }
    gst_caps_unref(caps);
  }
  out->log(std::format("output {}: muxer audio in: {}\n", out->m_cfg.id,
                       rendered));
  return GST_PAD_PROBE_REMOVE;
}

auto output::appsrc_drained(GstPad* /*pad*/, GstPadProbeInfo* /*info*/,
                            gpointer self) -> GstPadProbeReturn
{
  // Runs on the appsrc's streaming thread, which also holds the appsrc's own
  // object lock; taking m_feed_mutex here would invert against the feed
  // thread's level query. The wait is timed instead, so a wakeup that races
  // the feed thread's level check costs one poll interval, not a frame.
  static_cast<output*>(self)->m_feed_cv.notify_all();
  return GST_PAD_PROBE_PASS;
}

// Copy-tier gate, the transcode path's level check applied to a copy feed.
// The ring is this tier's dropper, not the appsrc: holding the cursor lets the
// per-consumer drop-oldest shed the backlog at TS-packet (or AU) boundaries,
// while a push under block=false would grow the queue without bound.
auto output::gate_copy_appsrc() -> bool
{
  const guint64 cap = gst_app_src_get_max_bytes(GST_APP_SRC(m_appsrc));
  const guint64 level =
      gst_app_src_get_current_level_bytes(GST_APP_SRC(m_appsrc));

  // Audit the stall clock on EVERY call, not only when the level is at the cap:
  // a wedged sink oscillates the queue between the cap and an intermediate
  // level (the transport's socket buffers absorb a slab, then block), so the
  // gate is often re-entered below the cap.
  std::chrono::milliseconds held {0};
  {
    std::lock_guard<std::mutex> guard(m_feed_mutex);
    update_pin(level, cap);
    if (m_pin_since != std::chrono::steady_clock::time_point {}) {
      held = std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - m_pin_since);
    }
  }
  if (!judge_drain(held)) {
    return false;  // stalled sink or a connect that never published
  }
  if (level < cap) {
    return true;
  }
  return wait_appsrc_drain(cap);
}

auto output::update_pin(guint64 level, guint64 cap) -> void
{
  // A sink that is merely slow sits at the cap continuously while still taking
  // bytes: the appsrc fills faster than a rate-limited destination drains it,
  // but the destination never truly wedges. Adventure on the level alone would
  // rebuild that healthy output every stall window. The only signal that
  // separates a slow sink from a dead one is publish progress: a wedged sink
  // stops pulling from the muxer, so the published-byte counter freezes, while
  // a slow one keeps advancing it. So the clock measures time at the cap with
  // NO publish progress, and any byte published restarts it.
  const auto now = std::chrono::steady_clock::now();
  const std::uint64_t published =
      m_bytes_published.load(std::memory_order_relaxed);
  const guint64 low_water = cap / 8;

  if (m_pin_since == std::chrono::steady_clock::time_point {}) {
    // Arm only when the queue is actually at its cap: an idle feed (no media)
    // must never look like a stall.
    if (level >= cap) {
      m_pin_since = now;
      m_pin_bytes = published;
    }
    return;
  }
  // Armed. Publish progress proves the sink is alive even at the cap: restart
  // the clock and keep the pin.
  if (published != m_pin_bytes) {
    m_pin_since = now;
    m_pin_bytes = published;
    return;
  }
  // No progress: retire the pin only once the queue has drained well below the
  // cap (the sink caught up), otherwise let the clock accrue.
  if (level < low_water) {
    m_pin_since = {};
  }
}

auto output::judge_drain(std::chrono::milliseconds held) -> bool
{
  switch (classify_drain_hold(
      held, m_publish_confirmed.load(std::memory_order_acquire)))
  {
    case drain_verdict::keep_waiting:
      return true;
    case drain_verdict::stalled:
      set_last_error("output sink stalled");
      log(std::format(
          "sink stalled: transit buffer pinned for {} ms while publishing; "
          "rebuilding the output\n",
          held.count()));
      return false;
    case drain_verdict::publish_not_established:
      // Distinct from a stall: nothing has been published on this attempt, so
      // the sink never drained the handshake, and calling it a stall would
      // hide that the connect itself failed.
      set_last_error("output publish did not establish");
      log(std::format(
          "no publish: transit buffer pinned for {} ms (connect window {} ms); "
          "rebuilding the output\n",
          held.count(),
          std::chrono::duration_cast<std::chrono::milliseconds>(
              output_timing::connect_timeout)
              .count()));
      return false;
  }
  return true;
}

auto output::wait_appsrc_drain(guint64 cap) -> bool
{
  std::unique_lock<std::mutex> lock(m_feed_mutex);
  while (!m_stopping.load(std::memory_order_acquire)) {
    const guint64 level =
        gst_app_src_get_current_level_bytes(GST_APP_SRC(m_appsrc));
    update_pin(level, cap);
    const auto held = m_pin_since != std::chrono::steady_clock::time_point {}
        ? std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - m_pin_since)
        : std::chrono::milliseconds {0};
    if (!judge_drain(held)) {
      lock.unlock();
      return false;
    }
    if (level < cap) {
      return !m_stopping.load(std::memory_order_acquire);
    }
    m_feed_cv.wait_for(lock, std::chrono::milliseconds(50));
    // Keep audio flowing while we hold for video to drain: the muxer may be
    // waiting on the audio stream to close a fragment before it releases video.
    lock.unlock();
    pump_audio();
    lock.lock();
  }
  return !m_stopping.load(std::memory_order_acquire);
}

auto output::report_feed() -> void
{
  const auto now = std::chrono::steady_clock::now();
  if (m_feed.since == std::chrono::steady_clock::time_point {}) {
    m_feed.since = now;
    return;
  }
  const double elapsed = std::chrono::duration<double>(now - m_feed.since).count();
  if (now - m_feed.since < k_feed_stats_period) {
    return;
  }
  const double read_ms = m_feed.consumed > 0
      ? m_feed.read_ms / static_cast<double>(m_feed.consumed) : 0.0;
  const double push_ms = m_feed.pushed > 0
      ? m_feed.push_ms / static_cast<double>(m_feed.pushed) : 0.0;
  const double blocked_ms = m_feed.iters > 0
      ? m_feed.blocked_ms / static_cast<double>(m_feed.iters) : 0.0;
  log(std::format(
      "transcode feed: iters={} consumed={} pushed={} blocked={} ({} ms/iter, "
      "{} ms total) level={}/{} KiB peak={} KiB read={:.2f} ms push={:.2f} ms "
      "enc_in={} mux_out={} ring_drops={} in {:.1f} s\n",
      m_feed.iters, m_feed.consumed, m_feed.pushed, m_feed.blocked,
      blocked_ms, m_feed.blocked_ms,
      gst_app_src_get_current_level_bytes(GST_APP_SRC(m_appsrc)) / 1024,
      gst_app_src_get_max_bytes(GST_APP_SRC(m_appsrc)) / 1024,
      m_feed.level_peak / 1024, read_ms, push_ms,
      m_encoder_in.load(std::memory_order_relaxed) - m_feed.encoder_in,
      m_muxer_out.load(std::memory_order_relaxed) - m_feed.muxer_out,
      m_frames->dropped_frames(m_frame_consumer), elapsed));
  const uint64_t enc_in = m_encoder_in.load(std::memory_order_relaxed);
  const uint64_t mux_out = m_muxer_out.load(std::memory_order_relaxed);
  m_feed = feed_stats {};
  m_feed.encoder_in = enc_in;
  m_feed.muxer_out = mux_out;
  m_feed.since = now;
}

auto output::log_muxer_input() -> void
{
  if (m_muxer_input_logged || m_pipeline == nullptr) {
    return;
  }
  GstElement* mux = muxer_element(m_pipeline);
  if (mux == nullptr) {
    return;
  }
  std::string rendered;
  GstIterator* it = gst_element_iterate_sink_pads(mux);
  GValue item = G_VALUE_INIT;
  bool done = false;
  while (!done && rendered.empty()) {
    switch (gst_iterator_next(it, &item)) {
      case GST_ITERATOR_OK: {
        auto* pad = GST_PAD(g_value_get_object(&item));
        const char* name = GST_PAD_NAME(pad);
        const bool audio = name != nullptr && g_str_has_prefix(name, "audio");
        if (!audio) {
          GstCaps* caps = gst_pad_get_current_caps(pad);
          if (caps != nullptr) {
            gchar* text = gst_caps_to_string(caps);
            if (text != nullptr) {
              rendered = text;
              g_free(text);
            }
            gst_caps_unref(caps);
          }
        }
        g_value_reset(&item);
        break;
      }
      case GST_ITERATOR_RESYNC:
        gst_iterator_resync(it);
        break;
      case GST_ITERATOR_ERROR:
      case GST_ITERATOR_DONE:
        done = true;
        break;
    }
  }
  g_value_unset(&item);
  gst_iterator_free(it);
  gst_object_unref(mux);
  if (rendered.empty()) {
    return;
  }
  // Profile, chroma format and bit depth are what a destination refuses first,
  // so they are reported from the pad the muxer actually receives.
  m_muxer_input_logged = true;
  log(std::format("output {}: muxer video in: {}\n", m_cfg.id, rendered));
}

auto output::set_video_caps(std::size_t frame_bytes,
                            const frame_ring::frame_meta& meta) -> void
{
  // Raw NV12 from the decode stage, described in full by the ring. The decoder
  // measures width/height/frame-rate/colour from the decoded frames; this just
  // restates them to the encoder. Omitting the frame rate was the chunky-stream
  // bug: without it the encoder's CBR budget divides by its own default fps and
  // overshoots the target (measured ~2.25x at 60 fps), and the published stream
  // declares framerate 0/1 so no player can pace it.
  //
  // Fall back to the old stride/byte-count reconstruction only for a producer
  // that states no size at all (a unit harness). Real decode always fills them.
  int width = meta.width;
  int height = meta.height;
  if (width <= 0 || height <= 0)
  {
    width = meta.stride > 0 ? meta.stride : 0;
    height = (meta.stride > 0)
                 ? static_cast<int>(
                       (static_cast<std::uint64_t>(frame_bytes) * 2U)
                       / (3U * static_cast<std::uint64_t>(meta.stride)))
                 : 0;
  }
  GstCaps* caps = gst_caps_new_simple("video/x-raw",
                                      "format", G_TYPE_STRING, "NV12",
                                      "width", G_TYPE_INT, width,
                                      "height", G_TYPE_INT, height,
                                      nullptr);
  // State the frame rate the stream actually carries. Without it the encoder
  // rate-controls against a default and the muxer publishes framerate 0/1.
  if (meta.fps_n > 0 && meta.fps_d > 0)
  {
    gst_caps_set_simple(caps, "framerate", GST_TYPE_FRACTION,
                        static_cast<gint>(meta.fps_n),
                        static_cast<gint>(meta.fps_d), nullptr);
  }
  // Colorimetry is stated only when the decoder saw it: -1 is "unknown", and
  // inventing a value is how a bt709 ingest was published as bt601.
  if (meta.color_matrix >= 0 && meta.color_transfer >= 0
      && meta.color_primaries >= 0 && meta.color_range >= 0)
  {
    GstVideoColorimetry ci {};
    ci.matrix = static_cast<GstVideoColorMatrix>(meta.color_matrix);
    ci.transfer = static_cast<GstVideoTransferFunction>(meta.color_transfer);
    ci.primaries = static_cast<GstVideoColorPrimaries>(meta.color_primaries);
    ci.range = static_cast<GstVideoColorRange>(meta.color_range);
    gchar* text = gst_video_colorimetry_to_string(&ci);
    if (text != nullptr && text[0] != '\0')
    {
      gst_caps_set_simple(caps, "colorimetry", G_TYPE_STRING, text, nullptr);
    }
    g_free(text);
  }
  if (meta.chroma_site >= 0)
  {
    gchar* site = gst_video_chroma_site_to_string(
        static_cast<GstVideoChromaSite>(meta.chroma_site));
    if (site != nullptr && site[0] != '\0')
    {
      gst_caps_set_simple(caps, "chroma-site", G_TYPE_STRING, site, nullptr);
    }
    g_free(site);
  }
  gst_app_src_set_caps(GST_APP_SRC(m_appsrc), caps);
  gst_caps_unref(caps);

  // splitmuxsink cuts an hls fragment only on a keyframe, so an hls transcode
  // with no operator GOP segments to whatever interval the encoder defaults to
  // (measured ~5 s against the 2 s target). One keyframe per segment makes the
  // cut land where the segmenter asks. This is the first point where the
  // stream's own frame rate is known, so the frame count is derived here; an
  // operator GOP is left untouched (main.cpp warns if it does not divide the
  // segment). A source that reports no timing (0/1) falls back to 30 fps, the
  // rate this product publishes.
  if (m_cfg.type == output_proto::hls && m_cfg.transcode.gop == 0)
  {
    GstElement* venc = m_encoder != nullptr
        ? GST_ELEMENT(gst_object_ref(m_encoder)) : nullptr;
    if (venc != nullptr)
    {
      if (has_property(venc, "key-int-max"))
      {
        const int fps = (meta.fps_n > 0 && meta.fps_d > 0)
            ? static_cast<int>((meta.fps_n + meta.fps_d - 1) / meta.fps_d)
            : 30;
        g_object_set(venc, "key-int-max", static_cast<guint>(fps * 2),
                     nullptr);
      }
      gst_object_unref(venc);
    }
  }

  // The cap is now known in frames, so it can be expressed in frames: the
  // buffer holds appsrc_cap::k_frame_span of them whatever the resolution.
  const guint64 cap =
      appsrc_cap::max_bytes(static_cast<std::uint64_t>(frame_bytes));
  gst_app_src_set_max_bytes(GST_APP_SRC(m_appsrc), cap);
  log(std::format("video appsrc capped at {} KiB ({} frames of {} B)\n",
                  cap / 1024, appsrc_cap::k_frame_span, frame_bytes));
}
