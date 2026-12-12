// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Pat Carter

#include "pipeline/pipeline_builder.h"

#include <format>
#include <utility>
#include <vector>

#include <gst/gst.h>

struct pipeline_builder::impl
{
  struct entry
  {
    GstElement* element;
    std::string factory;
    std::string name;
  };
  std::vector<entry> elements;
  GstElement* pipeline = nullptr;
  std::string error;

  auto fail(std::string why) -> void
  {
    if (error.empty()) {
      error = std::move(why);
    }
  }

  [[nodiscard]] auto name_of(GstElement* e) const -> std::string
  {
    for (const auto& entry : elements) {
      if (entry.element == e) {
        return entry.name;
      }
    }
    const gchar* n = e != nullptr ? GST_ELEMENT_NAME(e) : nullptr;
    return n != nullptr ? std::string {n} : std::string {"?"};
  }
};

pipeline_builder::pipeline_builder()
    : m_impl {new impl {}}
{
  m_impl->pipeline = gst_pipeline_new(nullptr);
}

pipeline_builder::~pipeline_builder()
{
  if (m_impl != nullptr) {
    // The pipeline owns every element added to it, so unref the pipeline and
    // nothing else. Elements added but never parented are unreffed directly.
    for (auto& entry : m_impl->elements) {
      if (GST_OBJECT_PARENT(entry.element) == nullptr) {
        gst_object_unref(entry.element);
      }
    }
    if (m_impl->pipeline != nullptr) {
      gst_object_unref(m_impl->pipeline);
    }
    delete m_impl;
  }
}

auto pipeline_builder::add(const char* factory, const char* name)
    -> GstElement*
{
  if (factory == nullptr) {
    m_impl->fail("add() with a null factory");
    return nullptr;
  }
  GstElement* element = gst_element_factory_make(factory, name);
  if (element == nullptr) {
    m_impl->fail(std::format("no element factory named '{}'", factory));
    return nullptr;
  }
  // Add to the pipeline as it is created, exactly as gst_parse_launch does: a
  // link between two elements that are already in the same bin activates the
  // pads immediately. Linking elements first and parenting them afterwards
  // leaves the pads to be activated later, out of order, which is how a linked
  // appsrc still reports not-linked.
  if (m_impl->pipeline == nullptr
      || !gst_bin_add(GST_BIN(m_impl->pipeline), element)) {
    gst_object_unref(element);
    m_impl->fail(std::format("could not add '{}' to the pipeline", factory));
    return nullptr;
  }
  m_impl->elements.push_back({element, factory, name != nullptr ? name : ""});
  return element;
}

auto pipeline_builder::find(const char* name) const -> GstElement*
{
  if (name == nullptr) {
    return nullptr;
  }
  for (const auto& entry : m_impl->elements) {
    if (entry.name == name) {
      return entry.element;
    }
  }
  return nullptr;
}

auto pipeline_builder::set(GstElement* element, const char* prop, bool value)
    -> void
{
  g_object_set(G_OBJECT(element), prop, static_cast<gboolean>(value), nullptr);
}

auto pipeline_builder::set(GstElement* element, const char* prop, int value)
    -> void
{
  g_object_set(G_OBJECT(element), prop, value, nullptr);
}

auto pipeline_builder::set(GstElement* element, const char* prop, guint64 value)
    -> void
{
  g_object_set(G_OBJECT(element), prop, value, nullptr);
}

auto pipeline_builder::set(GstElement* element,
                           const char* prop,
                           const char* value) -> void
{
  // gst_util_set_object_arg, not g_object_set: it applies the same string->type
  // coercion gst_parse_launch does, so an enum property ("time", "NV12", ...)
  // is parsed instead of read as a raw pointer and stored as garbage.
  gst_util_set_object_arg(G_OBJECT(element), prop, value != nullptr ? value : "");
}

auto pipeline_builder::set_caps(GstElement* element,
                                const char* prop,
                                const char* caps) -> void
{
  if (caps == nullptr) {
    return;
  }
  GstCaps* parsed = gst_caps_from_string(caps);
  if (parsed == nullptr) {
    m_impl->fail(std::format("unparsable caps '{}'", caps));
    return;
  }
  g_object_set(G_OBJECT(element), prop, parsed, nullptr);
  gst_caps_unref(parsed);
}

auto pipeline_builder::link(GstElement* from, GstElement* to) -> bool
{
  if (from == nullptr || to == nullptr) {
    m_impl->fail("link() with a null element");
    return false;
  }
  if (!gst_element_link(from, to)) {
    m_impl->fail(std::format("could not link {} -> {}",
                             m_impl->name_of(from), m_impl->name_of(to)));
    return false;
  }
  return true;
}

auto pipeline_builder::link_pads(GstElement* from,
                                 const char* src_pad,
                                 GstElement* to,
                                 const char* sink_pad) -> bool
{
  if (from == nullptr || to == nullptr || src_pad == nullptr
      || sink_pad == nullptr) {
    m_impl->fail("link_pads() with a null element or pad name");
    return false;
  }
  const gboolean ok = gst_element_link_pads(from, src_pad, to, sink_pad);
  if (!ok) {
    m_impl->fail(std::format("could not link {}.{} -> {}.{}",
                             m_impl->name_of(from), src_pad,
                             m_impl->name_of(to), sink_pad));
    return false;
  }
  return true;
}

auto pipeline_builder::link_into_request(
    GstElement* from,
    GstElement* to,
    std::initializer_list<const char*> sink_templates) -> bool
{
  if (from == nullptr || to == nullptr) {
    m_impl->fail("link_into_request() with a null element");
    return false;
  }
  GstPad* src = gst_element_get_static_pad(from, "src");
  if (src == nullptr) {
    m_impl->fail(std::format("{} has no static src pad",
                             m_impl->name_of(from)));
    return false;
  }
  GstPad* sink = nullptr;
  for (const char* templ : sink_templates) {
    sink = gst_element_request_pad_simple(to, templ);
    if (sink != nullptr) {
      break;
    }
  }
  if (sink == nullptr) {
    m_impl->fail(std::format("{} has none of the requested sink pads",
                             m_impl->name_of(to)));
    gst_object_unref(src);
    return false;
  }
  const GstPadLinkReturn lr = gst_pad_link(src, sink);
  gst_object_unref(sink);
  gst_object_unref(src);
  if (lr != GST_PAD_LINK_OK) {
    m_impl->fail(std::format("could not link {} -> requested pad of {} ({})",
                             m_impl->name_of(from), m_impl->name_of(to),
                             gst_pad_link_get_name(lr)));
    return false;
  }
  return true;
}

auto pipeline_builder::finish(std::string& err) -> GstElement*
{
  if (!m_impl->error.empty()) {
    err = m_impl->error;
    return nullptr;
  }
  if (m_impl->pipeline == nullptr) {
    err = "no pipeline";
    return nullptr;
  }
  // Hand the pipeline to the caller and drop the builder's reference. The
  // elements are already children of it (added in add()), so nothing else moves.
  GstElement* pipeline = m_impl->pipeline;
  m_impl->pipeline = nullptr;
  return pipeline;
}
