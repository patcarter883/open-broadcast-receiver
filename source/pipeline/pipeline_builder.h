// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Pat Carter

#ifndef OPEN_BROADCAST_RECEIVER_SOURCE_PIPELINE_PIPELINE_BUILDER_H
#define OPEN_BROADCAST_RECEIVER_SOURCE_PIPELINE_PIPELINE_BUILDER_H

#include <initializer_list>
#include <string>

#include <gst/gst.h>

// Builds a GStreamer pipeline by constructing each element and every link
// explicitly, instead of handing gst_parse_launch a description string.
//
// The reason is a demonstrated failure: gst_parse_launch and gst-launch-1.0 do
// not link the same description the same way. A branch head written as
// `tsdemux name=d queue name=vq ! parser` (whitespace, no `!`) is a hard error
// under gst-launch-1.0 ("streaming stopped, reason=not-linked"), but
// gst_parse_launch silently treats `d` and `queue` as two chain heads and builds
// a graph whose branch is attached to nothing -- a pipeline that looks healthy
// and produces nothing. That is a class of bug this builder cannot express: a
// link exists here only because link() was called.
//
// The builder is deliberately thin. It does not infer links from adjacency, it
// does not accept `.` ghost pads, and it does not auto-chain. Each call states
// exactly what is wanted, so the graph the code builds is the graph that runs.
class pipeline_builder
{
public:
  pipeline_builder();
  ~pipeline_builder();
  pipeline_builder(const pipeline_builder&) = delete;
  auto operator=(const pipeline_builder&) -> pipeline_builder& = delete;

  // Add a factory element, optionally named. Returns nullptr (and records the
  // reason) if the factory is absent; finish() then fails with that reason.
  auto add(const char* factory, const char* name = nullptr) -> GstElement*;

  // The element added under `name`, or nullptr. Mirrors gst_bin_get_by_name on
  // the finished pipeline, so a builder can look back at an element it created.
  [[nodiscard]] auto find(const char* name) const -> GstElement*;

  // Property helpers. Every property is set with g_object_set, so values that
  // contain spaces, quotes or punctuation can never be re-parsed as pipeline
  // syntax -- the injection surface of the string parser is gone.
  auto set(GstElement* element, const char* prop, bool value) -> void;
  auto set(GstElement* element, const char* prop, int value) -> void;
  auto set(GstElement* element, const char* prop, guint64 value) -> void;
  auto set(GstElement* element, const char* prop, const char* value) -> void;
  // Parse a caps string and set it as a property (caps/filter-caps). A null or
  // unparsable string is recorded as an error.
  auto set_caps(GstElement* element, const char* prop, const char* caps) -> void;

  // Explicit no-argument link: the first compatible src pad to the first
  // compatible sink pad (static pads only). Fails if either element has no such
  // pad or the link is refused.
  auto link(GstElement* from, GstElement* to) -> bool;
  // Explicit pad-name link for static pads.
  auto link_pads(GstElement* from,
                 const char* src_pad,
                 GstElement* to,
                 const char* sink_pad) -> bool;
  // Link from an element's static src pad into a REQUESTED sink pad of `to`,
  // trying each template name in order (e.g. flvmux's "video", or mpegtsmux's
  // "sink_%d"). The requested pad is owned by `to` for the pipeline's life.
  auto link_into_request(GstElement* from,
                         GstElement* to,
                         std::initializer_list<const char*> sink_templates)
      -> bool;

  // Wrap every added element in a fresh GstPipeline. Returns nullptr and sets
  // `err` if any add/set/link since construction failed, or if the bin could
  // not be assembled. On success the builder yields ownership of the pipeline.
  auto finish(std::string& err) -> GstElement*;

private:
  struct impl;
  impl* m_impl;
};

#endif  // OPEN_BROADCAST_RECEIVER_SOURCE_PIPELINE_PIPELINE_BUILDER_H
