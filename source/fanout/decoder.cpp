// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Pat Carter

#include "fanout/decoder.h"

#include "fanout/decode_health.h"
#include "fanout/source_codec.h"
#include "fanout/pts_synth.h"
#include "pipeline/pipeline_builder.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <string>
#include <thread>
#include <vector>

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>

#include <cstdio>
#include <gst/video/video.h>

namespace
{
constexpr std::size_t k_read_chunk = 32 * 1024;
// One video access unit. Sized for the worst case (a 4K IDR at a high ingest
// bitrate is megabytes) because es_ring::read skips an AU that does not fit its
// destination whole.
constexpr std::size_t k_es_au_max = 8U * 1024U * 1024U;
constexpr std::chrono::milliseconds k_read_timeout {0};   // non-blocking feed
constexpr GstClockTime k_pull_timeout = 5 * GST_MSECOND;  // decoded-frame poll
constexpr guint64 k_appsrc_max_bytes = 4 * 1024 * 1024;
// How long the decode appsrc may sit at its byte limit before the stage reports
// itself stalled. The feed thread never blocks on the push, so this is an
// observation, not a timeout that interrupts anything.
constexpr auto k_stall_timeout = std::chrono::seconds(5);
constexpr auto k_stats_period = std::chrono::seconds(2);
// Decoded frames published per feed iteration; the appsink drops beyond its
// own queue, so draining it fully keeps the frame ring current.
constexpr int k_publish_burst = 8;

auto now_steady() -> std::chrono::steady_clock::time_point
{
  return std::chrono::steady_clock::now();
}

auto steady_ns() -> std::int64_t
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             now_steady().time_since_epoch())
      .count();
}

auto registry_has_element(const char* name) -> bool
{
  GstElementFactory* factory = gst_element_factory_find(name);
  if (factory == nullptr) {
    return false;
  }
  gst_object_unref(factory);
  return true;
}

// Route tsdemux's dynamic src pads to the video branch BY CAPS. The decode stage
// only needs video: the audio in the ingest is carried independently (the rtmp
// transcode branch re-demuxes the source TS for its AAC), so an audio pad here is
// sunk to the drop funnel.
static void on_demux_pad_added(GstElement* /*demux*/, GstPad* pad, gpointer data)
{
  auto* targets = static_cast<pad_targets*>(data);
  if (targets == nullptr) {
    return;
  }
  GstElement* vqueue = targets->video;
  GstElement* adrop = targets->other;
  GstCaps* caps = gst_pad_get_current_caps(pad);
  if (caps == nullptr) {
    caps = gst_pad_query_caps(pad, nullptr);
  }
  if (caps == nullptr) {
    return;
  }
  const char* name = gst_structure_get_name(gst_caps_get_structure(caps, 0));
  const bool is_video = name != nullptr && g_str_has_prefix(name, "video/");

  if (is_video && vqueue != nullptr) {
    // The branch's parser is the one the DECLARED codec selects, so a pad of
    // another codec cannot pass it. Refuse it here, where both values are
    // known, instead of letting the link fail into a branch that never produces
    // a frame.
    if (targets->owner != nullptr && !targets->owner->accept_video_pad(caps)) {
      gst_caps_unref(caps);
      return;
    }
    GstPadLinkReturn lr = GST_PAD_LINK_REFUSED;
    bool linked = false;
    GstPad* sink = gst_element_get_static_pad(vqueue, "sink");
    if (sink != nullptr) {
      std::unique_lock<std::mutex> guard;
      if (targets->lock != nullptr) {
        guard = std::unique_lock<std::mutex>(*targets->lock);
      }
      const bool same_pad = targets->video_pad == pad;
      if (same_pad) {
        // A duplicate of the pad already feeding the branch: nothing to do.
        linked = true;
      } else {
        if (gst_pad_is_linked(sink) && targets->video_pad != nullptr) {
          // An encoder restart changed the PIDs; retire the dead pad so the
          // branch starts accepting the replacement. Without this the queue
          // stays attached to a pad that will never carry another buffer and
          // `decoded` freezes while the demux keeps announcing the new one.
          GstPad* peer = gst_pad_get_peer(targets->video_pad);
          const bool holds_ours = peer == sink;
          if (peer != nullptr) {
            gst_object_unref(peer);
          }
          if (holds_ours) {
            gst_pad_unlink(targets->video_pad, sink);
            if (targets->other != nullptr) {
              GstPad* fsink =
                  gst_element_request_pad_simple(targets->other, "sink_%u");
              if (fsink != nullptr) {
                gst_pad_link(targets->video_pad, fsink);
                gst_object_unref(fsink);
              }
            }
            fprintf(stderr, "[decoder] video source re-described; retired "
                            "demux pad %s\n",
                    GST_PAD_NAME(targets->video_pad) != nullptr
                        ? GST_PAD_NAME(targets->video_pad)
                        : "?");
            gst_object_unref(targets->video_pad);
            targets->video_pad = nullptr;
          }
        }
        if (!gst_pad_is_linked(sink)) {
          lr = gst_pad_link(pad, sink);
          linked = lr == GST_PAD_LINK_OK;
        } else {
          // The queue is held by a pad this decoder does not own; leave it.
          linked = false;
          lr = GST_PAD_LINK_REFUSED;
        }
      }
      if (linked) {
        if (targets->video_pad != nullptr && targets->video_pad != pad) {
          gst_object_unref(targets->video_pad);
        }
        if (targets->video_pad != pad) {
          targets->video_pad = GST_PAD(gst_object_ref(pad));
        }
      }
      gst_object_unref(sink);
    }
    if (!linked && lr != GST_PAD_LINK_REFUSED) {
      // The branch's caps filter restricts the parse output to what the decoder
      // declares, and a queue forwards that query upstream, so a stream in
      // another profile is refused HERE, at the demux pad, rather than later by
      // the decoder. tsdemux's pad caps already carry the profile, so this is
      // where the exact reason is available.
      fprintf(stderr, "[decoder] demux video pad link failed: %s\n",
              gst_pad_link_get_name(lr));
      if (targets->owner != nullptr) {
        targets->owner->observe_source_caps(caps);
      }
    }
    gst_caps_unref(caps);
    return;
  }
  gst_caps_unref(caps);

  // Non-video: a fresh request pad on the funnel. Leaving it unlinked is not an
  // option -- tsdemux returns GST_FLOW_NOT_LINKED and stops the whole demux.
  if (adrop == nullptr) {
    return;
  }
  GstPad* fsink = gst_element_request_pad_simple(adrop, "sink_%u");
  if (fsink == nullptr) {
    fprintf(stderr, "[decoder] no drop funnel pad for a non-video pad\n");
    return;
  }
  const GstPadLinkReturn lr = gst_pad_link(pad, fsink);
  if (lr != GST_PAD_LINK_OK) {
    fprintf(stderr, "[decoder] demux non-video pad link failed: %s\n",
            gst_pad_link_get_name(lr));
  }
  gst_object_unref(fsink);
}

// The caps a decoder declares on its sink pad. The fields it fixes to one value
// are the terms the parser has to produce the stream in; the fields it lists or
// leaves as ranges are choices, and pinning one of those would narrow the
// element for no reason.
auto decoder_template_caps(const char* decoder) -> GstCaps*
{
  GstElementFactory* factory = gst_element_factory_find(decoder);
  if (factory == nullptr) {
    return nullptr;
  }
  // The list holds GstStaticPadTemplate entries, not pad template objects.
  GstStaticPadTemplate* tmpl = nullptr;
  const GList* templates = gst_element_factory_get_static_pad_templates(factory);
  for (const GList* node = templates; node != nullptr; node = node->next) {
    auto* candidate = static_cast<GstStaticPadTemplate*>(node->data);
    if (candidate != nullptr && candidate->direction == GST_PAD_SINK
        && g_strcmp0(candidate->name_template, "sink") == 0) {
      tmpl = candidate;
      break;
    }
  }
  GstCaps* caps =
      tmpl != nullptr ? gst_static_pad_template_get_caps(tmpl) : nullptr;
  gst_object_unref(factory);
  return caps;  // transfer full; null when the element has no sink template
}

auto fixed_string_fields(const GstStructure* st) -> std::string
{
  std::string out;
  const int fields = gst_structure_n_fields(st);
  for (int idx = 0; idx < fields; ++idx) {
    const char* field = gst_structure_nth_field_name(st, idx);
    const GValue* value = gst_structure_get_value(st, field);
    if (field == nullptr || value == nullptr || !G_VALUE_HOLDS_STRING(value)) {
      continue;
    }
    gchar* text = gst_value_serialize(value);
    out += std::format(",{}={}", field, text != nullptr ? text : "");
    g_free(text);
  }
  return out;
}

// The caps the stream actually carries, in the fields that decide whether a
// decoder can take it. Every one of these is logged: "not-negotiated" on its own
// says nothing about which field the decoder refused.
constexpr std::array<const char*, 8> k_stream_caps_fields = {
    "profile", "chroma-format", "bit-depth-luma", "width",
    "height",  "stream-format", "alignment",       "level"};

auto describe_caps(const GstCaps* caps) -> std::string
{
  if (caps == nullptr || gst_caps_get_size(caps) == 0) {
    return "none";
  }
  const GstStructure* st = gst_caps_get_structure(caps, 0);
  std::string out = gst_structure_get_name(st);
  for (const char* field : k_stream_caps_fields) {
    const GValue* value = gst_structure_get_value(st, field);
    if (value == nullptr) {
      continue;
    }
    gchar* text = gst_value_serialize(value);
    out += std::format(" {}={}", field, text != nullptr ? text : "?");
    g_free(text);
  }
  return out;
}

// Which of the decoder's fixed fields the stream cannot satisfy, each with the
// value the stream carries and the value the decoder accepts.
auto caps_mismatch(const GstCaps* stream, const GstCaps* decoder) -> std::string
{
  if (stream == nullptr || decoder == nullptr
      || gst_caps_get_size(stream) == 0 || gst_caps_get_size(decoder) == 0) {
    return {};
  }
  const GstStructure* want = gst_caps_get_structure(decoder, 0);
  const GstStructure* have = gst_caps_get_structure(stream, 0);
  std::string out;
  const int fields = gst_structure_n_fields(want);
  for (int idx = 0; idx < fields; ++idx) {
    const char* field = gst_structure_nth_field_name(want, idx);
    const GValue* wanted = gst_structure_get_value(want, field);
    const GValue* actual = gst_structure_get_value(have, field);
    if (wanted == nullptr || actual == nullptr) {
      continue;
    }
    GValue common = G_VALUE_INIT;
    const bool matches = gst_value_intersect(&common, wanted, actual) != FALSE;
    if (matches) {
      g_value_unset(&common);
      continue;
    }
    gchar* wtext = gst_value_serialize(wanted);
    gchar* atext = gst_value_serialize(actual);
    out += std::format("{}{}={}, the decoder accepts {}={}",
                       out.empty() ? "" : "; ", field,
                       atext != nullptr ? atext : "?",
                       field, wtext != nullptr ? wtext : "?");
    g_free(wtext);
    g_free(atext);
  }
  return out;
}

// Counts buffers on one pad. Attached to the pads whose counters are reported in
// the periodic line, so a stall in the decode chain can be located to a stage
// instead of inferred from the pipeline state.
auto count_probe(GstPad* /*pad*/, GstPadProbeInfo* /*info*/, gpointer data)
    -> GstPadProbeReturn
{
  auto* counter = static_cast<std::atomic<std::uint64_t>*>(data);
  counter->fetch_add(1, std::memory_order_relaxed);
  return GST_PAD_PROBE_PASS;
}

// The parser's caps event is where the stream's real profile, chroma, bit depth
// and layout first exist. The probe sits on the parser's src pad and filters
// downstream events, so it sees the caps on their way out even when the decoder
// downstream is what refuses them.
auto on_parser_caps(GstPad* /*pad*/, GstPadProbeInfo* info, gpointer data)
    -> GstPadProbeReturn
{
  auto* self = static_cast<decoder*>(data);
  GstEvent* event = GST_PAD_PROBE_INFO_EVENT(info);
  if (event == nullptr || GST_EVENT_TYPE(event) != GST_EVENT_CAPS) {
    return GST_PAD_PROBE_PASS;
  }
  GstCaps* caps = nullptr;
  gst_event_parse_caps(event, &caps);
  if (caps != nullptr) {
    self->observe_source_caps(caps);
  }
  return GST_PAD_PROBE_PASS;
}

// The parse string leaves elements unnamed, so gst_parse_launch names each one
// after its factory ("vaav1dec0").
auto find_child(GstElement* pipeline, const char* factory) -> GstElement*
{
  GstElement* direct = gst_bin_get_by_name(GST_BIN(pipeline), factory);
  if (direct != nullptr) {
    return direct;
  }
  GstElement* found = nullptr;
  GstIterator* it = gst_bin_iterate_elements(GST_BIN(pipeline));
  GValue item = G_VALUE_INIT;
  bool done = false;
  while (!done) {
    switch (gst_iterator_next(it, &item)) {
      case GST_ITERATOR_OK: {
        auto* elem = GST_ELEMENT(g_value_get_object(&item));
        GstElementFactory* fac = gst_element_get_factory(elem);
        if (fac != nullptr
            && g_strcmp0(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(fac)),
                         factory) == 0) {
          found = GST_ELEMENT(gst_object_ref(elem));
          done = true;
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
  gst_iterator_free(it);
  return found;
}
}  // namespace

auto decoder_branch_caps(const char* decoder) -> std::string
{
  GstCaps* caps = decoder_template_caps(decoder);
  if (caps == nullptr || gst_caps_get_size(caps) == 0) {
    if (caps != nullptr) {
      gst_caps_unref(caps);
    }
    return {};
  }
  const GstStructure* st = gst_caps_get_structure(caps, 0);
  std::string out = std::format("{}{}", gst_structure_get_name(st),
                                fixed_string_fields(st));
  gst_caps_unref(caps);
  return out;
}

// Configure the video tail shared by both decode templates: vqueue -> parser
// -> [branch caps] -> decoder -> videoconvert -> NV12 -> appsink. The parser is
// NAMED by its factory so the startup probe (find_child) and the caps probe
// both resolve it. Returns false with `err` set on any missing element/link.
namespace
{
// The parser's output is pinned to the fields the decoder fixes on its own sink
// pad. Without that pin av1parse keeps its default layout (alignment=tu, which
// is what av1dec wants) and the term the hardware decoder needs
// (alignment=frame) exists only if the negotiation happens to ask for it -- so
// the same stream decodes on one attempt and is refused on the next. The caps
// come from the element, not from a list here, so they cannot drift from what
// the decoder in this chain declares.
auto add_decode_tail(pipeline_builder& b,
                     GstElement* head,
                     const char* source_parser,
                     const char* decoder,
                     std::string& err) -> GstElement*
{
  GstElement* parser = b.add(source_parser, source_parser);
  GstElement* dec = b.add(decoder, decoder);
  GstElement* convert = b.add("videoconvert", nullptr);
  GstElement* vcap = b.add("capsfilter", nullptr);
  GstElement* sink = b.add("appsink", "dsink");
  if (parser == nullptr || dec == nullptr || convert == nullptr
      || vcap == nullptr || sink == nullptr) {
    b.finish(err);
    return nullptr;
  }
  b.set_caps(vcap, "caps", "video/x-raw,format=NV12");
  b.set(sink, "sync", false);
  b.set(sink, "max-buffers", 8);
  b.set(sink, "drop", true);

  if (!b.link(head, parser)) {
    b.finish(err);
    return nullptr;
  }
  const std::string caps = decoder_branch_caps(decoder);
  if (!caps.empty()) {
    GstElement* bcap = b.add("capsfilter", nullptr);
    if (bcap == nullptr) {
      b.finish(err);
      return nullptr;
    }
    b.set_caps(bcap, "caps", caps.c_str());
    if (!b.link(parser, bcap) || !b.link(bcap, dec)) {
      b.finish(err);
      return nullptr;
    }
  } else if (!b.link(parser, dec)) {
    b.finish(err);
    return nullptr;
  }
  if (!b.link(dec, convert) || !b.link(convert, vcap) || !b.link(vcap, sink)) {
    b.finish(err);
    return nullptr;
  }
  return sink;
}
}  // namespace

// The string mirror of the decode templates, kept for tests that assert on the
// description text. decoder_template()/decoder_es_template() are the product's
// build path; pipeline_build_test holds them and these mirrors in step.
auto decoder_template_string(codec /*in_codec*/,
                             const char* source_parser,
                             const char* decoder) -> std::string
{
  const std::string caps = decoder_branch_caps(decoder);
  const std::string branch = caps.empty()
                                 ? std::string {" ! "} + decoder
                                 : " ! " + caps + " ! " + decoder;
  return std::format(
      "appsrc name=dsrc is-live=true do-timestamp=true format=time "
      "block=false max-bytes=4194304 caps=video/mpegts,systemstream=true "
      "! tsparse set-timestamps=true alignment=7 "
      "! tsdemux name=d "
      "queue name=vqueue ! {}{} ! videoconvert ! video/x-raw,format=NV12 "
      "! appsink name=dsink sync=false max-buffers=8 drop=true "
      "funnel name=adrop ! fakesink sync=false async=false",
      source_parser, branch);
}

auto decoder_es_template_string(codec in_codec,
                                const char* source_parser,
                                const char* decoder) -> std::string
{
  const std::string caps = decoder_branch_caps(decoder);
  const std::string branch = caps.empty()
                                 ? std::string {" ! "} + decoder
                                 : " ! " + caps + " ! " + decoder;
  const char* media = "video/x-h264";
  switch (in_codec) {
    case codec::h265:
      media = "video/x-h265";
      break;
    case codec::av1:
      media = "video/x-av1";
      break;
    case codec::h264:
    default:
      break;
  }
  return std::format(
      "appsrc name=dsrc is-live=true do-timestamp=true format=time "
      "block=false max-bytes=4194304 caps={} "
      "! queue name=vqueue ! {}{} ! videoconvert ! video/x-raw,format=NV12 "
      "! appsink name=dsink sync=false max-buffers=8 drop=true",
      media, source_parser, branch);
}

auto decoder_template(codec /*in_codec*/,
                      const char* source_parser,
                      const char* decoder,
                      std::string& err) -> GstElement*
{
  // The parse element is chosen from the source codec and the decoder from the
  // same alternatives list required_elements() preflights (lib.h), so the
  // runtime can never pick an element the preflight did not check.
  //
  // The demuxer is deliberately NOT linked to a branch: tsdemux src pads are
  // dynamic, and any template link would attach whichever pad appears FIRST
  // (the audio pad on this ingest) to the video branch. build_pipeline() routes
  // the pads by caps instead; here `vqueue` is created and left unlinked.
  pipeline_builder b;
  GstElement* dsrc = b.add("appsrc", "dsrc");
  GstElement* tsparse = b.add("tsparse", nullptr);
  GstElement* demux = b.add("tsdemux", "d");
  GstElement* vqueue = b.add("queue", "vqueue");
  // Everything that is not video is discarded through the funnel. `async=false`
  // on the sink is REQUIRED, not cosmetic: a fakesink that never prerolls keeps
  // the whole pipeline in ASYNC forever, indistinguishable from a hang.
  GstElement* adrop = b.add("funnel", "adrop");
  GstElement* drop_sink = b.add("fakesink", nullptr);
  if (dsrc == nullptr || tsparse == nullptr || demux == nullptr
      || vqueue == nullptr || adrop == nullptr || drop_sink == nullptr) {
    b.finish(err);
    return nullptr;
  }
  // tsparse requires explicit caps on its source.
  b.set_caps(dsrc, "caps", "video/mpegts,systemstream=true");
  b.set(dsrc, "is-live", true);
  b.set(dsrc, "do-timestamp", true);
  b.set(dsrc, "format", "time");
  b.set(dsrc, "block", false);
  b.set(dsrc, "max-bytes", static_cast<guint64>(4194304));
  b.set(tsparse, "set-timestamps", true);
  b.set(tsparse, "alignment", 7);
  b.set(drop_sink, "sync", false);
  b.set(drop_sink, "async", false);

  if (!b.link(dsrc, tsparse) || !b.link(tsparse, demux)) {
    b.finish(err);
    return nullptr;
  }
  if (!b.link(adrop, drop_sink)) {
    b.finish(err);
    return nullptr;
  }
  if (add_decode_tail(b, vqueue, source_parser, decoder, err) == nullptr) {
    return nullptr;
  }
  return b.finish(err);
}

auto decoder_es_template(codec in_codec,
                         const char* source_parser,
                         const char* decoder,
                         std::string& err) -> GstElement*
{
  // Standby enabled: the stage's one demux already produced these access units,
  // so this pipeline starts at the parser. No tsparse (there is no TS to
  // reassemble timestamps from) and no tsdemux (the pads it would route do not
  // exist), which also removes the funnel that existed only to absorb them.
  //
  // `vqueue` stays, and stays FIRST: it is the pacing queue in front of the
  // parser/decoder, and the demux-buffer probe counts what arrives at its sink
  // pad — on this path, the AUs fed into the branch. The appsrc caps pin the
  // media type from the declared source codec so the parser cannot be handed
  // something else, but the stream-format is left open: the stage may publish
  // byte-stream or length-prefixed AUs, and the parser converts either.
  const char* media = "video/x-h264";
  switch (in_codec) {
    case codec::h265:
      media = "video/x-h265";
      break;
    case codec::av1:
      media = "video/x-av1";
      break;
    case codec::h264:
    default:
      break;
  }
  pipeline_builder b;
  GstElement* dsrc = b.add("appsrc", "dsrc");
  GstElement* vqueue = b.add("queue", "vqueue");
  if (dsrc == nullptr || vqueue == nullptr) {
    b.finish(err);
    return nullptr;
  }
  b.set_caps(dsrc, "caps", media);
  b.set(dsrc, "is-live", true);
  b.set(dsrc, "do-timestamp", true);
  b.set(dsrc, "format", "time");
  b.set(dsrc, "block", false);
  b.set(dsrc, "max-bytes", static_cast<guint64>(4194304));
  if (!b.link(dsrc, vqueue)) {
    b.finish(err);
    return nullptr;
  }
  if (add_decode_tail(b, vqueue, source_parser, decoder, err) == nullptr) {
    return nullptr;
  }
  return b.finish(err);
}

decoder::decoder(ts_ring& ring,
                 codec in_codec,
                 log_fn log,
                 fail_fn on_fail,
                 es_ring* es_video)
    : m_ring {ring}
    , m_in_codec {in_codec}
    , m_log {std::move(log)}
    , m_on_fail {std::move(on_fail)}
    , m_es {es_video}
{
  if (m_es != nullptr) {
    m_es_buf.resize(k_es_au_max);
  }
}

decoder::~decoder()
{
  stop();
}

auto decoder::log(const std::string& msg) const -> void
{
  if (m_log) {
    m_log("[decoder] " + msg);
  }
}

auto decoder::stop() -> void
{
  m_stopping.store(true, std::memory_order_release);
  // Everything that can RELEASE a blocked thread happens before the join, because
  // a thread parked in a GStreamer call or waiting on the frame ring never sees
  // m_stopping: the NULL transition frees the former, m_frames.close() wakes the
  // latter. The pipeline reference is taken under m_pipe_mutex and the lock is
  // released before the join: the feeder thread takes the same lock to unref the
  // pipeline, so holding it across the join would deadlock stop() forever.
  if (GstElement* pipeline_now = pipeline(); pipeline_now != nullptr) {
    gst_element_set_state(pipeline_now, GST_STATE_NULL);
    gst_object_unref(pipeline_now);
  }
  m_frames.close();  // wake every blocked transcode consumer
  if (m_thread.joinable()) {
    m_thread.join();
  }
  destroy_pipeline();
  if (m_consumer >= 0) {
    m_ring.remove_consumer(m_consumer);
    m_consumer = -1;
  }
  if (m_es_consumer >= 0 && m_es != nullptr) {
    m_es->remove_consumer(m_es_consumer);
    m_es_consumer = -1;
  }
}

auto decoder::pipeline() const -> GstElement*
{
  std::lock_guard<std::mutex> guard(m_pipe_mutex);
  if (m_pipeline == nullptr) {
    return nullptr;
  }
  return GST_ELEMENT(gst_object_ref(m_pipeline));
}

auto decoder::destroy_pipeline() -> void
{
  // The pipeline is detached under the lock and unreffed outside it, so a
  // concurrent pipeline() either sees the pointer (and takes its own reference)
  // or sees null — never a freed element.
  GstElement* pipeline = nullptr;
  {
    std::lock_guard<std::mutex> guard(m_pipe_mutex);
    pipeline = m_pipeline;
    m_pipeline = nullptr;
  }
  if (pipeline != nullptr) {
    gst_element_set_state(pipeline, GST_STATE_NULL);
  }
  if (m_decoder_caps != nullptr) {
    gst_caps_unref(m_decoder_caps);
    m_decoder_caps = nullptr;
  }
  if (m_bus != nullptr) {
    gst_object_unref(m_bus);
    m_bus = nullptr;
  }
  if (m_appsrc != nullptr) {
    gst_object_unref(m_appsrc);
    m_appsrc = nullptr;
  }
  if (m_appsink != nullptr) {
    gst_object_unref(m_appsink);
    m_appsink = nullptr;
  }
  if (m_pad_targets.video_pad != nullptr) {
    std::lock_guard<std::mutex> guard(m_pad_mutex);
    if (m_pad_targets.video_pad != nullptr) {
      gst_object_unref(m_pad_targets.video_pad);
      m_pad_targets.video_pad = nullptr;
    }
  }
  m_pad_targets = pad_targets {};
  if (pipeline != nullptr) {
    gst_object_unref(pipeline);
  }
}

auto decoder::build_pipeline(std::string& err, const std::string& decoder_name)
    -> bool
{
  const auto parser = choose_present(
      transcode_source_parser_alternatives(m_in_codec), &registry_has_element);
  if (!parser) {
    err = std::format("no parser for source codec {}",
                      to_string(m_in_codec));
    return false;
  }

  // Log the elements actually chosen and the intent. Every external factor has
  // been checked (bytes, demuxer, plugins, GStreamer version, GPU, permissions)
  // and the same chain succeeds outside the receiver, so the remaining question
  // is what THIS process builds and what it selects at runtime.
  fprintf(stderr, "[decoder] source codec=%s parser=%s decoder=%s\n",
          to_string(m_in_codec), parser->c_str(), decoder_name.c_str());
  std::string build_err;
  m_pipeline = (m_es != nullptr)
      ? decoder_es_template(m_in_codec, parser->c_str(), decoder_name.c_str(),
                            build_err)
      : decoder_template(m_in_codec, parser->c_str(), decoder_name.c_str(),
                         build_err);
  if (m_pipeline == nullptr) {
    err = build_err.empty() ? "could not build decode pipeline" : build_err;
    destroy_pipeline();
    return false;
  }

  // Link tsdemux's src pads by caps -- never by a bare `d.` request. The `vqueue`
  // branch head is created and left unlinked on purpose; tsdemux's pad-added
  // signal is what joins it, so the media type (not pad order) picks the branch.
  //
  // In ES mode there is no demuxer at all: the stage's single demux already
  // happened, and the parser is linked statically in the template. Nothing here
  // may touch `d`/`adrop`, whose absence is the point.
  if (m_es == nullptr) {
    GstElement* demux = gst_bin_get_by_name(GST_BIN(m_pipeline), "d");
    GstElement* vqueue = gst_bin_get_by_name(GST_BIN(m_pipeline), "vqueue");
    GstElement* adrop = gst_bin_get_by_name(GST_BIN(m_pipeline), "adrop");
    if (demux == nullptr || vqueue == nullptr || adrop == nullptr) {
      err = "decode pipeline is missing d/vqueue/adrop";
      if (demux != nullptr) { gst_object_unref(demux); }
      if (vqueue != nullptr) { gst_object_unref(vqueue); }
      if (adrop != nullptr) { gst_object_unref(adrop); }
      destroy_pipeline();
      return false;
    }
    pad_targets targets {vqueue, adrop, this, nullptr, &m_pad_mutex};
    m_pad_targets = targets;
    g_signal_connect(demux, "pad-added", G_CALLBACK(on_demux_pad_added),
                     &m_pad_targets);
    gst_object_unref(demux);
    gst_object_unref(vqueue);
    gst_object_unref(adrop);
  }

  m_appsrc = gst_bin_get_by_name(GST_BIN(m_pipeline), "dsrc");
  m_appsink = gst_bin_get_by_name(GST_BIN(m_pipeline), "dsink");
  if (m_appsrc == nullptr || m_appsink == nullptr) {
    err = "decode pipeline is missing dsrc/dsink";
    destroy_pipeline();
    return false;
  }
  gst_app_src_set_max_bytes(GST_APP_SRC(m_appsrc), k_appsrc_max_bytes);
  m_decoder_caps = decoder_template_caps(decoder_name.c_str());
  attach_probes(parser->c_str(), decoder_name.c_str());
  m_bus = gst_element_get_bus(m_pipeline);
  return true;
}

auto decoder::observe_source_caps(GstCaps* caps) -> void
{
  // One report per attempt: the parser re-sends caps when the sequence header
  // changes, and that repeat is the same stream, not new information.
  if (m_caps_reported.exchange(true, std::memory_order_relaxed)) {
    return;
  }
  const std::string stream = describe_caps(caps);
  if (m_decoder_caps != nullptr
      && !gst_caps_can_intersect(caps, m_decoder_caps)) {
    const std::string why = caps_mismatch(caps, m_decoder_caps);
    std::scoped_lock lock {m_caps_mutex};
    m_caps_refusal = std::format(
        "{} cannot take this stream ({}): {}", decoder_element(), stream,
        why.empty() ? "no field in common with its sink caps" : why);
    return;
  }
  log(std::format("parse out: {} -- {} accepts it\n", stream,
                  decoder_element()));
}

auto decoder::accept_video_pad(const GstCaps* caps) -> bool
{
  if (caps == nullptr || gst_caps_get_size(caps) == 0) {
    return true;
  }
  const std::string actual = describe_caps(caps);
  const std::string reason = source_codec::mismatch_reason(m_in_codec, actual);
  if (reason.empty()) {
    return true;
  }
  // One report: every attempt re-exposes the same pad, and the verdict does not
  // change with the decoder because the parser is chosen from the declared
  // codec.
  if (m_codec_mismatch.exchange(true, std::memory_order_relaxed)) {
    return false;
  }
  log(reason + " -- refusing the transcode branch\n");
  {
    const std::scoped_lock lock {m_mismatch_mutex};
    m_mismatch_reason = reason;
  }
  m_failed.store(true, std::memory_order_relaxed);
  if (m_on_fail) {
    m_on_fail(reason);
  }
  return false;
}

auto decoder::codec_mismatch_reason() const -> std::string
{
  const std::scoped_lock lock {m_mismatch_mutex};
  return m_mismatch_reason;
}

auto decoder::attach_probes(const char* parser_name, const char* decoder_name)
    -> void
{
  // vqueue's sink pad receives exactly what the demuxer's video pad produced.
  GstElement* vqueue = gst_bin_get_by_name(GST_BIN(m_pipeline), "vqueue");
  if (vqueue != nullptr) {
    GstPad* sink = gst_element_get_static_pad(vqueue, "sink");
    if (sink != nullptr) {
      gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_BUFFER, &count_probe,
                        &m_demux_buffers, nullptr);
      gst_object_unref(sink);
    }
    gst_object_unref(vqueue);
  }
  // The parser's src pad carries the stream's real caps: profile, chroma, bit
  // depth and the layout it settled on. Reporting them once per attempt turns a
  // bare not-negotiated into a named refusal.
  GstElement* parser = find_child(m_pipeline, parser_name);
  if (parser != nullptr) {
    GstPad* src = gst_element_get_static_pad(parser, "src");
    if (src != nullptr) {
      gst_pad_add_probe(src, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
                        &on_parser_caps, this, nullptr);
      gst_object_unref(src);
    }
    gst_object_unref(parser);
  }

  // Probe the decoder's src pad, not its sink: the sink pad can accept a buffer
  // the decoder then never emits (a frame it cannot complete).
  GstElement* dec = find_child(m_pipeline, decoder_name);
  if (dec != nullptr) {
    GstPad* src = gst_element_get_static_pad(dec, "src");
    if (src != nullptr) {
      gst_pad_add_probe(src, GST_PAD_PROBE_TYPE_BUFFER, &count_probe,
                        &m_decoder_buffers, nullptr);
      gst_object_unref(src);
    }
    gst_object_unref(dec);
  } else {
    log("cannot find " + std::string {decoder_name}
        + " to probe; decoder counts stay 0\n");
  }
  GstPad* sink = gst_element_get_static_pad(m_appsink, "sink");
  if (sink != nullptr) {
    gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_BUFFER, &count_probe,
                      &m_sink_buffers, nullptr);
    gst_object_unref(sink);
  }
}

auto decoder::log_stats() -> void
{
  GstState state = GST_STATE_VOID_PENDING;
  GstState pending = GST_STATE_VOID_PENDING;
  const GstStateChangeReturn scr =
      m_pipeline != nullptr ? gst_element_get_state(m_pipeline, &state, &pending, 0)
                            : GST_STATE_CHANGE_FAILURE;
  const guint64 level = m_appsrc != nullptr
      ? gst_app_src_get_current_level_bytes(GST_APP_SRC(m_appsrc))
      : 0;
  log(std::format(
      "in={} chunks/{} KiB demux={} decoded={} sink={} level={} KiB "
      "dec={} fallback={} state={} ({}) pending={} stalled={}\n",
      m_in_chunks.load(std::memory_order_relaxed),
      m_in_bytes.load(std::memory_order_relaxed) / 1024U,
      m_demux_buffers.load(std::memory_order_relaxed),
      m_decoder_buffers.load(std::memory_order_relaxed),
      m_sink_buffers.load(std::memory_order_relaxed),
      level / 1024U,
      decoder_element().empty() ? "none" : decoder_element().c_str(),
      m_using_fallback.load(std::memory_order_relaxed) ? 1 : 0,
      gst_element_state_get_name(state),
      gst_element_state_change_return_get_name(scr),
      gst_element_state_get_name(pending),
      m_stall_since == std::chrono::steady_clock::time_point {} ? 0 : 1));
}

auto decoder::counters() const -> stage_counters
{
  GstState state = GST_STATE_VOID_PENDING;
  GstState pending = GST_STATE_VOID_PENDING;
  if (GstElement* pipeline_now = pipeline(); pipeline_now != nullptr) {
    gst_element_get_state(pipeline_now, &state, &pending, 0);
    gst_object_unref(pipeline_now);
  }

  stage_counters sample;
  sample.in_chunks = m_in_chunks.load(std::memory_order_relaxed);
  sample.demux_buffers = m_demux_buffers.load(std::memory_order_relaxed);
  sample.decoder_buffers = m_decoder_buffers.load(std::memory_order_relaxed);
  sample.sink_buffers = m_sink_buffers.load(std::memory_order_relaxed);
  sample.state = state;
  sample.stalled = m_stalled.load(std::memory_order_relaxed);
  sample.failed = m_failed.load(std::memory_order_relaxed);
  return sample;
}

auto decoder::start_attempt(std::size_t index, std::string& err) -> bool
{
  m_attempt = index;
  {
    const std::scoped_lock lock {m_name_mutex};
    m_decoder_name = m_chain[index];
  }
  m_using_fallback.store(index > 0, std::memory_order_relaxed);
  m_caps_reported.store(false, std::memory_order_relaxed);
  {
    std::scoped_lock lock {m_caps_mutex};
    m_caps_refusal.clear();
  }

  if (!build_pipeline(err, m_decoder_name)) {
    destroy_pipeline();
    return false;
  }
  if (gst_element_set_state(m_pipeline, GST_STATE_PLAYING)
      == GST_STATE_CHANGE_FAILURE) {
    err = "pipeline refused PLAYING";
    destroy_pipeline();
    return false;
  }

  // Report what the pipeline reached and whether the demux exposed anything: a
  // bare "Internal data stream error" says nothing about which of the two
  // failed, and this is cheap. ASYNC is expected here -- preroll completes in
  // the background and the no-frame window is what bounds it.
  GstState st = GST_STATE_VOID_PENDING;
  GstState pending = GST_STATE_VOID_PENDING;
  const GstStateChangeReturn scr =
      gst_element_get_state(m_pipeline, &st, &pending, GST_SECOND);
  log(std::format("{} attempt decoder={} state={} ({}) pending={}\n",
                  index == 0 ? "primary" : "fallback", m_decoder_name,
                  gst_element_state_get_name(st),
                  gst_element_state_change_return_get_name(scr),
                  gst_element_state_get_name(pending)));

  m_attempt_start_ns.store(0, std::memory_order_relaxed);
  m_attempt_feed_start_ns.store(0, std::memory_order_relaxed);
  m_attempt_base_in.store(
      m_in_chunks.load(std::memory_order_relaxed), std::memory_order_relaxed);
  m_attempt_base_bytes.store(
      m_in_bytes.load(std::memory_order_relaxed), std::memory_order_relaxed);
  m_attempt_base_demux.store(
      m_demux_buffers.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  m_attempt_base_decoder.store(
      m_decoder_buffers.load(std::memory_order_relaxed),
      std::memory_order_relaxed);
  m_stall_since = std::chrono::steady_clock::time_point {};
  m_stalled.store(false, std::memory_order_relaxed);
  return true;
}

auto decoder::degrade(const std::string& reason) -> bool
{
  const std::string failed_name = m_decoder_name;

  // Tear down first: the log line that follows describes an attempt that no
  // longer exists, and the stage counters are reset so the next stats line is
  // about the new attempt rather than the dead one.
  destroy_pipeline();
  m_demux_buffers.store(0, std::memory_order_relaxed);
  m_decoder_buffers.store(0, std::memory_order_relaxed);
  m_sink_buffers.store(0, std::memory_order_relaxed);
  m_stall_since = std::chrono::steady_clock::time_point {};

  if (m_attempt + 1 >= m_chain.size()) {
    log(std::format(
        "decoder {} failed: {}; no decoder left for {} -- transcode outputs "
        "stop here\n",
        failed_name, reason, to_string(m_in_codec)));
    m_failed.store(true, std::memory_order_relaxed);
    return false;
  }

  log(std::format(
      "decoder {} failed: {}; rebuilding with {} (software fallback)\n",
      failed_name, reason, m_chain[m_attempt + 1]));

  while (m_attempt + 1 < m_chain.size()) {
    std::string err;
    if (start_attempt(m_attempt + 1, err)) {
      log(std::format("fallback decoder {} is running ({} failed)\n",
                      m_decoder_name, failed_name));
      return true;
    }
    log(std::format("fallback decoder {} could not be built: {}\n",
                    m_chain[m_attempt + 1], err));
  }

  log(std::format("no decoder left for {} -- transcode outputs stop here\n",
                  to_string(m_in_codec)));
  m_failed.store(true, std::memory_order_relaxed);
  return false;
}

auto decoder::check_attempt_health() -> bool
{
  if (m_simulate_failure && m_attempt == 0) {
    // Test hook: the same retire-and-rebuild path a real failure takes.
    m_simulate_failure = false;
    return degrade("simulated decoder failure (test hook)");
  }

  // The ingest is not the declared codec: no attempt in the chain parses it, so
  // rebuilding would only repeat the same refusal. The stage is already marked
  // failed with the reason, and the pipeline is torn down HERE, on the feeder
  // thread: a demuxer whose video pad was refused still runs, and leaving it
  // alive would keep a whole TS demux consuming the ring for a branch that can
  // never produce a frame. It is never torn down from the pad-added callback --
  // setting a pipeline to NULL from a streaming thread deadlocks. Nothing is
  // rebuilt, so the caller's sleep is unchanged.
  if (m_codec_mismatch.load(std::memory_order_relaxed)) {
    destroy_pipeline();
    return false;
  }

  // A refusal recorded by the parser's caps probe is the precise form of what
  // the bus reports as not-negotiated: it names the field the decoder objects
  // to. Rebuild on it immediately instead of spending the no-frame window on a
  // decoder that has already been told no.
  {
    std::string refusal;
    {
      const std::scoped_lock lock {m_caps_mutex};
      refusal.swap(m_caps_refusal);
    }
    if (!refusal.empty()) {
      return degrade(refusal);
    }
  }

  if (m_bus != nullptr) {
    GstMessage* msg = gst_bus_pop_filtered(m_bus, GST_MESSAGE_ERROR);
    if (msg != nullptr) {
      GError* gerr = nullptr;
      gchar* dbg = nullptr;
      gst_message_parse_error(msg, &gerr, &dbg);
      // Name the element and keep GStreamer's own debug string: the generic
      // "Internal data stream error" only says SOMETHING failed to negotiate,
      // `dbg` carries which element and the flow error (not-negotiated (-4)).
      GstObject* src = GST_MESSAGE_SRC(msg);
      const std::string who =
          (src != nullptr && GST_OBJECT_NAME(src) != nullptr)
          ? GST_OBJECT_NAME(src)
          : "?";
      std::string text =
          (gerr != nullptr && gerr->message != nullptr) ? gerr->message
                                                        : "unknown";
      if (dbg != nullptr) {
        std::string detail {dbg};
        std::replace(detail.begin(), detail.end(), '\n', ' ');
        if (detail.size() > 400) {
          detail.resize(400);
          detail += "...";
        }
        text += " -- " + detail;
      }
      if (gerr != nullptr) {
        g_error_free(gerr);
      }
      g_free(dbg);
      gst_message_unref(msg);  // before degrade: it frees the pipeline
      return degrade(who + " posted " + text);
    }
  }

  // No bus error. A decoder that takes video buffers and emits nothing is just
  // as dead: av1parse on this box posts NOT_NEGOTIATED while the pipeline is
  // still prerolling, so the error can arrive after -- or not at all -- and this
  // window is what still makes the stage recover.
  //
  // Both clocks are armed by data arriving, never by the pipeline being built: a
  // session's stream starts seconds after /start, and a decoder retired before
  // its first buffer arrives is a healthy hardware decoder replaced by a
  // software one. The demux clock starts at the attempt's first fed TS chunk;
  // the decoder clock starts when tsdemux first hands the branch a video buffer
  // (which happens once the stream's headers have been parsed, so the decoder's
  // own preroll starts from there).
  //
  // Arming is not enough on a trickling ingest: the clock would run while only
  // tens of kilobytes of the stream had been fed, which says nothing about the
  // demuxer or the decoder. So each decision also requires a minimum volume
  // (decode_health::k_min_fed_bytes, plus k_min_video_buffers for the decoder)
  // before it may fire, and the window itself grows with the bytes that have
  // arrived. Both decisions live in decode_health.h so they are testable without
  // a pipeline.
  if (m_pipeline == nullptr) {
    return false;
  }
  const auto demux_now = m_demux_buffers.load(std::memory_order_relaxed);
  const auto in_now = m_in_chunks.load(std::memory_order_relaxed);
  if (m_attempt_feed_start_ns.load(std::memory_order_relaxed) == 0
      && in_now > m_attempt_base_in.load(std::memory_order_relaxed)) {
    m_attempt_feed_start_ns.store(steady_ns(), std::memory_order_relaxed);
  }
  if (m_attempt_start_ns.load(std::memory_order_relaxed) == 0
      && demux_now > m_attempt_base_demux.load(std::memory_order_relaxed)) {
    m_attempt_start_ns.store(steady_ns(), std::memory_order_relaxed);
  }

  const auto elapsed_ms = [](std::int64_t start_ns) -> std::chrono::milliseconds
  {
    if (start_ns == 0) {
      return std::chrono::milliseconds {0};
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::nanoseconds {steady_ns() - start_ns});
  };
  const auto state_text = [this]() -> std::string
  {
    GstState st = GST_STATE_VOID_PENDING;
    GstState pending = GST_STATE_VOID_PENDING;
    gst_element_get_state(m_pipeline, &st, &pending, 0);
    return std::format("state={}, pending={}", gst_element_state_get_name(st),
                       gst_element_state_get_name(pending));
  };

  const std::uint64_t bytes_now = m_in_bytes.load(std::memory_order_relaxed);
  const std::uint64_t base_bytes = m_attempt_base_bytes.load(std::memory_order_relaxed);
  const std::uint64_t base_demux = m_attempt_base_demux.load(std::memory_order_relaxed);
  const std::uint64_t base_decoder =
      m_attempt_base_decoder.load(std::memory_order_relaxed);
  const decode_health::attempt_health health {
      .fed_bytes = bytes_now > base_bytes ? bytes_now - base_bytes : 0,
      .video_buffers = demux_now > base_demux ? demux_now - base_demux : 0,
      .decoded_buffers =
          m_decoder_buffers.load(std::memory_order_relaxed) > base_decoder
          ? m_decoder_buffers.load(std::memory_order_relaxed) - base_decoder
          : 0,
      .elapsed = elapsed_ms(m_attempt_start_ns.load(std::memory_order_relaxed)),
  };

  if (decode_health::no_frame_failure(health)) {
    log_stats();
    return degrade(std::format(
        "no decoded frame in {} ms with {} KiB fed and {} video buffers ({})",
        health.elapsed.count(), health.fed_bytes / 1024U, health.video_buffers,
        state_text()));
  }
  // The step before it: tsdemux has been fed but has exposed no video pad. The
  // clock starts at the attempt's first fed TS chunk and, like the decoder's,
  // only expires once the attempt has been given a real slice of the stream.
  // The bytes are measured from the same base as the decoder's.
  if (decode_health::demux_failure(
          health.fed_bytes, health.video_buffers,
          elapsed_ms(m_attempt_feed_start_ns.load(std::memory_order_relaxed)))) {
    log_stats();
    return degrade(std::format(
        "{} produced no video in {} ms with {} KiB fed ({})",
        m_es != nullptr ? "the es input" : "tsdemux",
        elapsed_ms(m_attempt_feed_start_ns.load(std::memory_order_relaxed)).count(),
        health.fed_bytes / 1024U, state_text()));
  }
  return false;
}

auto decoder::start() -> bool
{
  if (m_es != nullptr) {
    m_es_consumer = m_es->add_consumer();
    if (m_es_consumer < 0) {
      log("no video es_ring consumer slot\n");
      m_failed.store(true, std::memory_order_relaxed);
      return false;
    }
  } else {
    m_consumer = m_ring.add_consumer();
    if (m_consumer < 0) {
      log("no ts_ring consumer slot\n");
      m_failed.store(true, std::memory_order_relaxed);
      return false;
    }
  }

  m_chain = transcode_decoder_chain(m_in_codec, &registry_has_element);
  if (m_chain.empty()) {
    log(std::format("no decoder for source codec {}\n", to_string(m_in_codec)));
    if (m_consumer >= 0) {
      m_ring.remove_consumer(m_consumer);
      m_consumer = -1;
    }
    if (m_es_consumer >= 0) {
      m_es->remove_consumer(m_es_consumer);
      m_es_consumer = -1;
    }
    m_failed.store(true, std::memory_order_relaxed);
    return false;
  }

  m_in_chunks.store(0, std::memory_order_relaxed);
  m_in_bytes.store(0, std::memory_order_relaxed);
  m_demux_buffers.store(0, std::memory_order_relaxed);
  m_decoder_buffers.store(0, std::memory_order_relaxed);
  m_sink_buffers.store(0, std::memory_order_relaxed);
  m_stall_since = std::chrono::steady_clock::time_point {};

  // The hardware decoder is the preference; it is also disposable. Building all
  // of them up front would mean nothing here -- one tsdemux cannot feed two
  // decoders -- so only the first attempt is built, and the rest are built on
  // demand by degrade() from the feeder thread.
  bool launched = false;
  for (std::size_t idx = 0; idx < m_chain.size() && !launched; ++idx) {
    std::string err;
    launched = start_attempt(idx, err);
    if (!launched) {
      log(std::format("decoder {} could not be built: {}\n", m_chain[idx], err));
    }
  }
  if (!launched) {
    log(std::format("no usable decoder for source codec {}\n",
                    to_string(m_in_codec)));
    destroy_pipeline();
    if (m_consumer >= 0) {
      m_ring.remove_consumer(m_consumer);
      m_consumer = -1;
    }
    if (m_es_consumer >= 0) {
      m_es->remove_consumer(m_es_consumer);
      m_es_consumer = -1;
    }
    m_failed.store(true, std::memory_order_relaxed);
    return false;
  }

  m_stopping.store(false, std::memory_order_release);
  m_thread = std::thread([this]() -> void { worker(); });
  log("decode stage running\n");
  return true;
}

auto decoder::publish_sample(GstSample* sample) -> void
{
  GstBuffer* buf = gst_sample_get_buffer(sample);
  GstCaps* caps = gst_sample_get_caps(sample);
  if (buf == nullptr || caps == nullptr) {
    return;
  }

  GstVideoInfo info;
  gst_video_info_init(&info);
  if (!gst_video_info_from_caps(&info, caps)) {
    return;
  }

  // The destination's muxer needs a monotonic timeline: a decoded frame with
  // no PTS (vaav1dec leaves it unset when its PES carried none) would otherwise
  // be published at 0, in the middle of the stream, and the sink would hold the
  // frames after it.
  if (info.fps_n > 0) {
    m_pts.set_frame_duration(static_cast<std::int64_t>(GST_SECOND)
                             * info.fps_d / info.fps_n);
  }
  const pts_synth::stamp stamp = m_pts.next(
      GST_BUFFER_PTS_IS_VALID(buf) != FALSE,
      static_cast<std::int64_t>(GST_BUFFER_PTS(buf)));

  frame_ring::frame_meta meta;
  meta.pts = static_cast<std::uint64_t>(stamp.pts);
  meta.dts = static_cast<std::uint64_t>(stamp.dts);
  // An absent DELTA_UNIT flag means a keyframe (IDR / sync point).
  meta.flags = GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT)
      ? 0U
      : frame_ring::k_flag_keyframe;
  meta.format = static_cast<std::int32_t>(GST_VIDEO_INFO_FORMAT(&info));
  meta.stride = static_cast<std::int32_t>(GST_VIDEO_INFO_PLANE_STRIDE(&info, 0));
  // The full frame description travels with the pixels: a transcode output
  // cannot reconstruct it from the byte count, and everything below width/stride
  // decides whether the encoder's rate control and colour conversion match the
  // ingest. Width/height come from the video info, not the stride: a padded
  // stride would otherwise be reported as the picture width.
  meta.width = static_cast<std::int32_t>(GST_VIDEO_INFO_WIDTH(&info));
  meta.height = static_cast<std::int32_t>(GST_VIDEO_INFO_HEIGHT(&info));
  meta.fps_n = static_cast<std::int32_t>(GST_VIDEO_INFO_FPS_N(&info));
  meta.fps_d = static_cast<std::int32_t>(GST_VIDEO_INFO_FPS_D(&info));
  const GstVideoColorimetry& ci = info.colorimetry;
  meta.color_matrix = static_cast<std::int32_t>(ci.matrix);
  meta.color_transfer = static_cast<std::int32_t>(ci.transfer);
  meta.color_primaries = static_cast<std::int32_t>(ci.primaries);
  meta.color_range = static_cast<std::int32_t>(ci.range);
  meta.chroma_site = static_cast<std::int32_t>(info.chroma_site);

  GstMapInfo map;
  if (!gst_buffer_map(buf, &map, GST_MAP_READ)) {
    return;
  }
  // Publish whole or not at all (frame_ring::write drops an empty/oversized
  // frame); the producer never blocks.
  m_frames.write(meta, map.data, map.size);
  gst_buffer_unmap(buf, &map);
}

auto decoder::worker() -> void
{
  std::vector<std::uint8_t> tsbuf(k_read_chunk);
  bool announced_first_feed = false;
  bool stall_reported = false;
  auto last_stats = now_steady();

  while (!m_stopping.load(std::memory_order_acquire)) {
    // 1) health: a posted error, or an attempt that produced no frame inside the
    //    window, is retired here and the next decoder is built. The pipeline
    //    this loop feeds is replaced underneath it; everything below reads the
    //    current attempt's elements, so the loop never holds a stale pointer.
    if (check_attempt_health()) {
      last_stats = now_steady();
      continue;
    }

    // 2) feed: ts_ring -> dsrc. The appsrc is block=false, so a full queue means
    //    the decode chain has stopped consuming: hold the ring cursor instead of
    //    pushing (draining on would hand tsdemux a stream with holes in it) and
    //    keep this loop alive so the bus, the pull and the report still run.
    if (m_appsrc == nullptr) {
      // Every attempt failed: keep the stage alive so stop() is prompt and the
      // periodic line keeps reporting that nothing is decoding.
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    } else if (gst_app_src_get_current_level_bytes(GST_APP_SRC(m_appsrc))
               >= k_appsrc_max_bytes) {
      const auto now = now_steady();
      if (m_stall_since == std::chrono::steady_clock::time_point {}) {
        m_stall_since = now;
        m_stalled.store(true, std::memory_order_relaxed);
        log("decode appsrc full: the decode chain is not consuming\n");
      } else if (!stall_reported && now - m_stall_since > k_stall_timeout) {
        stall_reported = true;
        log("decode stage stalled: appsrc full for over "
            + std::to_string(k_stall_timeout.count()) + " s\n");
        log_stats();
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    } else {
      if (m_stall_since != std::chrono::steady_clock::time_point {}) {
        m_stall_since = std::chrono::steady_clock::time_point {};
        m_stalled.store(false, std::memory_order_relaxed);
        stall_reported = false;
        log("decode appsrc draining again\n");
      }
      if (m_es != nullptr) {
        // ES input: the stage's single demux already ran, so the unit read here
        // is a whole access unit with its own timestamps and keyframe flag.
        // Handing it to the same appsrc means everything downstream (parser,
        // decoder, frame ring, per-output encoders) is unchanged.
        for (;;) {
          es_ring::au_meta meta;
          const std::size_t got = m_es->read(
              m_es_consumer, meta, m_es_buf.data(), m_es_buf.size(),
              k_read_timeout);
          if (got == 0) {
            break;
          }
          if (!announced_first_feed) {
            log(std::format(
                "first access unit fed to the decode stage: {} bytes, keyframe="
                "{}\n",
                got, meta.keyframe ? "yes" : "no"));
            announced_first_feed = true;
          }
          GstBuffer* gbuf = gst_buffer_new_allocate(nullptr, got, nullptr);
          gst_buffer_fill(gbuf, 0, m_es_buf.data(), got);
          // A negative value is the stage saying "unknown": the appsrc's
          // do-timestamp then stamps from the pipeline clock, and publish_sample
          // synthesises a monotonic timeline from whatever arrives.
          if (meta.pts_ns >= 0) {
            GST_BUFFER_PTS(gbuf) = static_cast<GstClockTime>(meta.pts_ns);
          }
          if (meta.dts_ns >= 0) {
            GST_BUFFER_DTS(gbuf) = static_cast<GstClockTime>(meta.dts_ns);
          }
          if (!meta.keyframe) {
            GST_BUFFER_FLAG_SET(gbuf, GST_BUFFER_FLAG_DELTA_UNIT);
          }
          if (gst_app_src_push_buffer(GST_APP_SRC(m_appsrc), gbuf)
              != GST_FLOW_OK) {
            break;
          }
          m_in_chunks.fetch_add(1, std::memory_order_relaxed);
          m_in_bytes.fetch_add(got, std::memory_order_relaxed);
        }
      } else {
        for (;;) {
          const std::size_t got = m_ring.read(
              m_consumer, tsbuf.data(), tsbuf.size(), k_read_timeout);
          if (got == 0) {
            break;
          }
          if (!announced_first_feed) {
            log("first TS chunk fed to the decode stage: " + std::to_string(got)
                + " bytes\n");
            announced_first_feed = true;
          }
          GstBuffer* gbuf = gst_buffer_new_allocate(nullptr, got, nullptr);
          gst_buffer_fill(gbuf, 0, tsbuf.data(), got);
          if (gst_app_src_push_buffer(GST_APP_SRC(m_appsrc), gbuf)
              != GST_FLOW_OK) {
            break;
          }
          m_in_chunks.fetch_add(1, std::memory_order_relaxed);
          m_in_bytes.fetch_add(got, std::memory_order_relaxed);
        }
      }
    }

    // 3) publish decoded frames (bounded burst keeps the loop responsive).
    if (m_appsink != nullptr) {
      for (int pulled = 0; pulled < k_publish_burst; ++pulled) {
        GstSample* sample = gst_app_sink_try_pull_sample(
            GST_APP_SINK(m_appsink), pulled == 0 ? k_pull_timeout : 0);
        if (sample == nullptr) {
          break;
        }
        publish_sample(sample);
        gst_sample_unref(sample);
      }
    }

    const auto now = now_steady();
    if (now - last_stats >= k_stats_period) {
      last_stats = now;
      log_stats();
    }
  }
}
