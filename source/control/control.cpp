// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Pat Carter

#include "control/control.h"

#include <chrono>
#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace
{
// Longest standby slate caption the wire accepts (schema_version 5). The slate
// draws it over the picture; anything longer is refused, not truncated.
constexpr std::size_t k_standby_text_max = 64;

// Thrown by the body parser; carries the CONTRACT error_code + offending field.
struct parse_error
{
  std::string code;
  std::string field;
  std::string message;
};

[[noreturn]] auto perr(std::string code,
                        std::string field,
                        std::string message) -> void
{
  throw parse_error {std::move(code), std::move(field), std::move(message)};
}

// Constant-time string comparison (auth token).
auto ct_equal(std::string_view lhs, std::string_view rhs) -> bool
{
  if (lhs.size() != rhs.size()) {
    return false;
  }
  volatile unsigned char diff = 0;
  for (std::size_t idx = 0; idx < lhs.size(); ++idx) {
    diff |= static_cast<unsigned char>(lhs[idx] ^ rhs[idx]);
  }
  return diff == 0;
}

auto get_string(const json& obj,
                const char* key,
                const std::string& def,
                const std::string& field_pfx) -> std::string
{
  if (!obj.contains(key)) {
    return def;
  }
  const json& val = obj.at(key);
  if (!val.is_string()) {
    perr("invalid_schema", field_pfx + "." + key, "must be a string");
  }
  return val.get<std::string>();
}

auto require_string(const json& obj,
                    const char* key,
                    const std::string& field) -> std::string
{
  if (!obj.contains(key) || !obj.at(key).is_string()) {
    perr("invalid_schema", field, "required string field");
  }
  return obj.at(key).get<std::string>();
}

auto get_int(const json& obj,
             const char* key,
             int def,
             const std::string& field_pfx) -> int
{
  if (!obj.contains(key)) {
    return def;
  }
  const json& val = obj.at(key);
  if (!val.is_number_integer() && !val.is_number_unsigned()) {
    perr("invalid_schema", field_pfx + "." + key, "must be an integer");
  }
  return val.get<int>();
}

// Integer with an inclusive bound. A present-but-wrong TYPE is a schema error
// (the body does not mean what the sender thinks); a wrong VALUE is
// out_of_range. Both name the field, never the object.
auto get_bounded_int(const json& obj,
                     const char* key,
                     int def,
                     int lo,
                     int hi,
                     const std::string& field_pfx) -> int
{
  const int val = get_int(obj, key, def, field_pfx);
  if (val < lo || val > hi) {
    perr("out_of_range",
         field_pfx + "." + key,
         std::format("must be {}..{}", lo, hi));
  }
  return val;
}

// Booleans are never coerced: `"enabled": "yes"` is a schema error, because
// "truthy" is how a slate switches on by accident.
auto get_bool(const json& obj,
              const char* key,
              bool def,
              const std::string& field_pfx) -> bool
{
  if (!obj.contains(key)) {
    return def;
  }
  const json& val = obj.at(key);
  if (!val.is_boolean()) {
    perr("invalid_schema", field_pfx + "." + key, "must be a boolean");
  }
  return val.get<bool>();
}

auto codec_field(const std::string& str,
                 const std::string& field) -> codec
{
  codec cod {};
  if (!parse_codec(str, cod)) {
    perr("bad_enum", field, "invalid codec (expected h264|h265|av1)");
  }
  return cod;
}

// Optional outputs[].transcode.codec — same shape as codec_field, but the
// transcode target has no "av1"/"none" value (copy-only = omit the object).
auto transcode_field(const std::string& str,
                     const std::string& field) -> transcode_target
{
  transcode_target target {};
  if (!parse_transcode_target(str, target)) {
    perr("bad_enum", field, "invalid transcode codec (expected h264|h265)");
  }
  return target;
}

// POST /start body — schema_version 6 (TRANSPORT_PROFILE §1.1). outputs[] is
// required but MAY be empty (a link-test / record-only session).
auto parse_start_body_json(const json& jbody) -> receiver_config
{
  if (!jbody.is_object()) {
    perr("invalid_schema", "", "request body must be a JSON object");
  }

  receiver_config cfg;

  if (!jbody.contains("schema_version")
      || !jbody.at("schema_version").is_number_integer())
  {
    perr("invalid_schema", "schema_version", "required integer field");
  }
  const int declared_version = jbody.at("schema_version").get<int>();
  // 5 and 4 are still ACCEPTED, transitionally: the encoder lives in a
  // DIFFERENT repository (open-broadcast-encoder) that has not been updated
  // yet, so refusing them here would break every running session. There is no
  // difference between 4, 5 and 6 other than the additions each version made; a
  // v4 body cannot express `standby`, so its standby block is read with
  // `enabled` forced false (see below). Remove this acceptance once the encoder
  // sends 6.
  if (declared_version != k_schema_version && declared_version != 5
      && declared_version != 4) {
    perr("invalid_schema",
         "schema_version",
         std::format("unsupported schema_version (expected {})",
                     k_schema_version));
  }
  // Whatever the body declared, the parsed config IS the shape this build
  // implements, so downstream validation (and /start idempotency) compares
  // like with like: a v4 body and the equivalent v6 body are the same session.
  cfg.schema_version = k_schema_version;

  cfg.session_id = require_string(jbody, "session_id", "session_id");

  if (jbody.contains("ingest")) {
    const json& ingest_json = jbody.at("ingest");
    if (!ingest_json.is_object()) {
      perr("invalid_schema", "ingest", "must be an object");
    }
    cfg.ingest.rist_listen =
        get_string(ingest_json, "rist_listen", cfg.ingest.rist_listen, "ingest");
    cfg.ingest.bandwidth =
        get_int(ingest_json, "bandwidth", cfg.ingest.bandwidth, "ingest");
    cfg.ingest.buffer_min =
        get_int(ingest_json, "buffer_min", cfg.ingest.buffer_min, "ingest");
    cfg.ingest.buffer_max =
        get_int(ingest_json, "buffer_max", cfg.ingest.buffer_max, "ingest");
    cfg.ingest.rtt_min =
        get_int(ingest_json, "rtt_min", cfg.ingest.rtt_min, "ingest");
    cfg.ingest.rtt_max =
        get_int(ingest_json, "rtt_max", cfg.ingest.rtt_max, "ingest");
    cfg.ingest.reorder_buffer =
        get_int(ingest_json, "reorder_buffer", cfg.ingest.reorder_buffer, "ingest");
  }

  if (!jbody.contains("source") || !jbody.at("source").is_object()) {
    perr("invalid_schema", "source", "required object");
  }
  const json& source_json = jbody.at("source");
  cfg.in_codec =
      codec_field(require_string(source_json, "codec", "source.codec"),
                  "source.codec");
  // schema_version 5: the arriving picture. 0 = unknown (absent), which is what
  // a standby source has to be told rather than guess.
  cfg.source.width =
      get_bounded_int(source_json, "width", 0, 0, 8192, "source");
  cfg.source.height =
      get_bounded_int(source_json, "height", 0, 0, 8192, "source");
  cfg.source.fps = get_bounded_int(source_json, "fps", 0, 0, 240, "source");

  // schema_version 5: the optional standby/slate source. Every member is
  // optional and keeps its default when absent.
  if (jbody.contains("standby")) {
    const json& sb_json = jbody.at("standby");
    if (!sb_json.is_object()) {
      perr("invalid_schema", "standby", "must be an object");
    }
    cfg.standby.enabled =
        get_bool(sb_json, "enabled", cfg.standby.enabled, "standby");
    cfg.standby.width =
        get_bounded_int(sb_json, "width", cfg.standby.width, 0, 8192, "standby");
    cfg.standby.height = get_bounded_int(
        sb_json, "height", cfg.standby.height, 0, 8192, "standby");
    cfg.standby.fps =
        get_bounded_int(sb_json, "fps", cfg.standby.fps, 0, 240, "standby");
    cfg.standby.bitrate_kbps = get_bounded_int(
        sb_json, "bitrate_kbps", cfg.standby.bitrate_kbps, 100, 50000, "standby");
    cfg.standby.max_live_gap_s = get_bounded_int(
        sb_json, "max_live_gap_s", cfg.standby.max_live_gap_s, 0, 86400,
        "standby");
    cfg.standby.live_gap_ms = get_bounded_int(
        sb_json, "live_gap_ms", cfg.standby.live_gap_ms, 100, 60000, "standby");
    cfg.standby.live_hold_ms = get_bounded_int(
        sb_json, "live_hold_ms", cfg.standby.live_hold_ms, 0, 10000, "standby");
    cfg.standby.max_gap_ms = get_bounded_int(
        sb_json, "max_gap_ms", cfg.standby.max_gap_ms, 100, 60000, "standby");
    cfg.standby.brand_image =
        get_string(sb_json, "brand_image", cfg.standby.brand_image, "standby");
    if (!cfg.standby.brand_image.empty()
        && cfg.standby.brand_image.front() != '/')
    {
      // A relative path would resolve against the container's working
      // directory, i.e. a different file at every launch. Absolute or nothing.
      perr("invalid_schema",
           "standby.brand_image",
           "must be empty or an absolute path");
    }
    cfg.standby.text = get_string(sb_json, "text", cfg.standby.text, "standby");
    if (cfg.standby.text.size() > k_standby_text_max) {
      // The slate draws this over the picture; a longer string cannot be
      // rendered, so it is refused rather than truncated to something else.
      perr("out_of_range",
           "standby.text",
           std::format("must be at most {} characters", k_standby_text_max));
    }
  }

  // A body that declares 4 cannot express standby, so its slate is off whatever
  // the block said. This is the ONLY difference between 4 and 5 (see above), and
  // the whole point of the transitional acceptance: an old encoder keeps working
  // and never switches a slate on air.
  if (declared_version == 4) {
    cfg.standby.enabled = false;
  }

  if (!jbody.contains("outputs") || !jbody.at("outputs").is_array()) {
    perr("invalid_schema", "outputs", "required array (may be empty)");
  }
  std::size_t idx = 0;
  for (const json& out_json : jbody.at("outputs")) {
    const std::string field = "outputs[" + std::to_string(idx) + "]";
    if (!out_json.is_object()) {
      perr("invalid_schema", field, "must be an object");
    }
    output_config out;
    out.id = require_string(out_json, "id", field + ".id");
    const std::string type_str =
        require_string(out_json, "type", field + ".type");
    if (!parse_output_proto(type_str, out.type)) {
      perr("bad_enum",
           field + ".type",
           "invalid type (expected rtmp|rtmps|srt|rist|hls)");
    }
    out.url = require_string(out_json, "url", field + ".url");
    out.key_or_streamid =
        get_string(out_json, "key_or_streamid", "", field);
    // Opt-in per-output transcode (schema_version 3). Absent => copy-only.
    if (out_json.contains("transcode")) {
      const json& tr_json = out_json.at("transcode");
      if (!tr_json.is_object()) {
        perr("invalid_schema", field + ".transcode", "must be an object");
      }
      out.transcode.target = transcode_field(
          require_string(tr_json, "codec", field + ".transcode.codec"),
          field + ".transcode.codec");
      out.transcode.bitrate_kbps =
          get_int(tr_json, "bitrate_kbps", 0, field + ".transcode");
      out.transcode.gop = get_int(tr_json, "gop", 0, field + ".transcode");
      // schema_version 4: optional output size. Parsed here, validated as a set
      // in validate_transcode_targets (scale needs a target, and both axes).
      if (tr_json.contains("scale")) {
        const json& sc_json = tr_json.at("scale");
        if (!sc_json.is_object()) {
          perr("invalid_schema",
               field + ".transcode.scale",
               "must be an object");
        }
        out.transcode.scale_width =
            get_int(sc_json, "width", 0, field + ".transcode.scale");
        out.transcode.scale_height =
            get_int(sc_json, "height", 0, field + ".transcode.scale");
      }
    }
    cfg.outputs.push_back(std::move(out));
    ++idx;
  }

  return cfg;
}

auto error_body(const std::string& code,
                const std::string& field,
                const std::string& message) -> json
{
  json err_json;
  err_json["ok"] = false;
  err_json["schema_version"] = k_schema_version;
  err_json["error_code"] = code;
  if (!field.empty()) {
    err_json["field"] = field;
  }
  err_json["message"] = message;
  return err_json;
}

constexpr std::size_t k_max_body_bytes = 256 * 1024;
}  // namespace

// ---------------------------------------------------------------------------
// /start body parsing (public: unit-testable without a live server)
// ---------------------------------------------------------------------------

auto parse_start_body(std::string_view body,
                      receiver_config& cfg,
                      std::string& error_code,
                      std::string& error_field,
                      std::string& error_message) -> bool
{
  try {
    cfg = parse_start_body_json(json::parse(body));
  } catch (const parse_error& err) {
    error_code = err.code;
    error_field = err.field;
    error_message = err.message;
    return false;
  } catch (const json::exception& json_err) {
    error_code = "invalid_schema";
    error_field.clear();
    error_message = std::string("malformed JSON: ") + json_err.what();
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Per-output JSON (public: unit-testable without a live server)
// ---------------------------------------------------------------------------

auto output_stat_json(const output_stat& stat, bool stats_view) -> std::string
{
  json obj;
  obj["id"] = stat.id;
  if (!stats_view) {
    obj["type"] = stat.type;
  }
  obj["state"] = stat.state;
  if (!stats_view) {
    if (stat.state == "running") {
      obj["connected_s"] = stat.connected_s;
    }
    obj["reconnects"] = stat.reconnects;
    obj["audio_dropped"] = stat.audio_dropped;
    obj["audio_frames"] = stat.audio_frames;
  } else {
    obj["bytes_published_total"] = stat.bytes_published_total;
    obj["frames_published_total"] = stat.frames_published_total;
    // Same measure under the name older readers use.
    obj["bytes_sent"] = stat.bytes_published_total;
    // The feed's appsrc volume, which on a transcode output is raw decoded
    // frames and therefore larger than any socket count.
    obj["bytes_pushed"] = stat.bytes_pushed;
    obj["dropped_bytes"] = stat.dropped_bytes;
    obj["reconnects"] = stat.reconnects;
  }
  // Copy-only outputs omit the field entirely; a transcode output advertises
  // its target codec, chosen encoder element and whole-frame drop count
  // (never the source codec or any secret).
  if (stat.transcode != transcode_target::none) {
    json tr;
    tr["codec"] = to_string(stat.transcode);
    tr["encoder"] = stat.transcode_encoder;
    tr["frames_dropped"] = stat.frames_dropped;
    obj["transcode"] = std::move(tr);
  }
  if (!stats_view && !stat.last_error.empty()) {
    obj["last_error"] = stat.last_error;
  }
  return obj.dump();
}

// The standby object both endpoints carry (CONTRACT §5, schema_version 5).
// Same members in /status and /stats: the object is small enough that a panel
// should not have to branch on the endpoint, and `stats_view` exists only to
// keep the two serialisers' shape parallel with output_stat_json (a test pins
// that they agree member for member).
auto standby_stat_json(const standby_stat& stat, bool /*stats_view*/)
    -> std::string
{
  json obj;
  obj["enabled"] = stat.enabled;
  obj["mode"] = stat.mode;
  obj["switches"] = stat.switches;
  obj["last_live_ms_ago"] = stat.last_live_ms_ago;
  obj["caps_ok"] = stat.caps_ok;
  obj["stage_rebuilds"] = stat.stage_rebuilds;
  obj["degraded"] = stat.degraded;  // "" = healthy, else the reason
  return obj.dump();
}

// ---------------------------------------------------------------------------
// control_server implementations
// ---------------------------------------------------------------------------

control_server::control_server(app_context& ctx)
    : m_ctx {ctx}
{
}

control_server::~control_server()
{
  stop_listening();
}

auto control_server::set_handlers(start_fn on_start,
                                  stop_fn on_stop,
                                  stats_fn get_stats,
                                  standby_fn get_standby) -> void
{
  m_on_start = std::move(on_start);
  m_on_stop = std::move(on_stop);
  m_get_stats = std::move(get_stats);
  m_get_standby = std::move(get_standby);
}

// The standby object, from the session's atomic snapshot. Always present (a
// stopped session reports enabled=false, mode=live) so a panel never has to
// feature-detect it.
auto control_server::standby_object() const -> std::string
{
  const standby_stat snap = m_get_standby ? m_get_standby() : standby_stat {};
  return standby_stat_json(snap, false);
}

auto control_server::authorized(const httplib::Request& req) const -> bool
{
  if (m_ctx.auth_token.empty()) {
    return true;  // explicit dev/no-auth mode (M1.1 gates this at startup)
  }
  const std::string hdr = req.get_header_value("Authorization");
  constexpr std::string_view prefix = "Bearer ";
  if (hdr.size() <= prefix.size() || !hdr.starts_with(prefix)) {
    return false;
  }
  return ct_equal(std::string_view {hdr}.substr(prefix.size()), m_ctx.auth_token);
}

auto control_server::build_status_json() const -> std::string
{
  json out;
  out["ok"] = true;
  out["schema_version"] = k_schema_version;

  if (!m_ctx.state.is_running.load(std::memory_order_acquire)) {
    // A session that ended abnormally (e.g. idle_timeout, §1.5) reports
    // state=error with the cause until the next /start.
    std::string last_err;
    std::string sid;
    {
      std::lock_guard<std::mutex> guard(m_ctx.state.mutex);
      last_err = m_ctx.state.last_bus_error;
      sid = m_ctx.state.session_id;
    }
    out["state"] = last_err.empty() ? "stopped" : "error";
    // The machine answer must exist in BOTH branches: an encoder holding a
    // session re-posts /start only on is_running=false, and a stopped receiver
    // that omits the field looks like an unanswerable status, so a receiver
    // restarted under a still-held session could never be reconfigured.
    out["is_running"] = false;
    out["session_id"] = sid.empty() ? json(nullptr) : json(sid);
    out["outputs"] = json::array();
    out["last_bus_error"] = last_err.empty() ? json(nullptr) : json(last_err);
    // Still present when stopped: enabled=false, mode=live, zeroed counters.
    out["standby"] = json::parse(standby_object());
    return out.dump();
  }

  std::string sid;
  std::string last_err;
  std::chrono::steady_clock::time_point started;
  {
    std::lock_guard<std::mutex> guard(m_ctx.state.mutex);
    sid = m_ctx.state.session_id;
    last_err = m_ctx.state.last_bus_error;
    started = m_ctx.state.started_at;
  }

  // Session state stays "running" while the session is intact — per-output
  // failure is never session-fatal (§1.3). "error" is reserved for
  // session-level failures (idle_timeout, RIST listener death).
  const bool session_running = last_err.empty();
  out["state"] = session_running ? "running" : "error";
  // The encoder's held-session watchdog asks for this boolean and refuses to act
  // on anything else ("receiver status carried no is_running boolean"), so it was
  // retrying with backoff for the whole session and could never see a receiver
  // that had died. `state` is the human string; this is the machine answer, and
  // both are derived from the same value so they cannot disagree.
  out["is_running"] = session_running;
  out["session_id"] = sid;
  out["uptime_s"] = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now() - started)
                        .count();

  json tel;
  tel["link_quality"] = m_ctx.state.link_quality.load(std::memory_order_relaxed);
  tel["worst_case_rtt_ms"] = m_ctx.state.worst_rtt.load(std::memory_order_relaxed);
  out["telemetry"] = tel;

  const session_stats snap = m_get_stats ? m_get_stats() : session_stats {};
  json outs = json::array();
  for (const output_stat& ostat : snap.outputs) {
    outs.push_back(json::parse(output_stat_json(ostat, false)));
  }
  out["outputs"] = std::move(outs);

  json rec;
  rec["active"] = snap.recording_active;
  rec["bytes"] = snap.recording_bytes;
  out["recording"] = std::move(rec);

  out["standby"] = json::parse(standby_object());

  out["last_bus_error"] = last_err.empty() ? json(nullptr) : json(last_err);
  return out.dump();
}

// The rist block of GET /stats (§6a). Window figures are what the last
// completed ~1 s window counted; the `_total` figures are cumulative since the
// session's listener started. The bare names are deprecated aliases of the
// window figures. Exposed so the split is unit-testable without a live server.
auto rist_stat_json(const rist_flow_stat& stat) -> std::string
{
  json rist;
  rist["quality"] = stat.quality;
  rist["rtt_ms"] = stat.rtt_ms;
  rist["received_total"] = stat.received_total;
  rist["recovered_total"] = stat.recovered_total;
  rist["recovered_one_retry_total"] = stat.recovered_one_retry_total;
  rist["lost_total"] = stat.lost_total;
  rist["received_window"] = stat.received_window;
  rist["missing"] = stat.missing;
  rist["recovered_window"] = stat.recovered_window;
  rist["recovered_one_retry_window"] = stat.recovered_one_retry_window;
  rist["lost_window"] = stat.lost_window;
  rist["received"] = stat.received_window;
  rist["recovered"] = stat.recovered_window;
  rist["recovered_one_retry"] = stat.recovered_one_retry_window;
  rist["lost"] = stat.lost_window;
  rist["reordered"] = stat.reordered;
  rist["bandwidth_bps"] = stat.bandwidth_bps;
  rist["retry_bandwidth_bps"] = stat.retry_bandwidth_bps;
  json peers = json::array();
  for (const rist_peer_stat& peer : stat.peers) {
    json pobj;
    pobj["id"] = peer.id;
    pobj["rtt_ms"] = peer.rtt_ms;
    pobj["avg_rtt_ms"] = peer.avg_rtt_ms;
    pobj["received"] = peer.received;
    pobj["received_bytes"] = peer.received_bytes;
    pobj["bandwidth_bps"] = peer.bandwidth_bps;
    peers.push_back(std::move(pobj));
  }
  rist["peers"] = std::move(peers);
  return rist.dump();
}

auto control_server::build_stats_json() const -> std::string
{
  json out;
  out["ok"] = true;
  out["schema_version"] = k_schema_version;
  {
    std::lock_guard<std::mutex> guard(m_ctx.state.mutex);
    out["session_id"] = m_ctx.state.session_id;
  }
  out["ts"] = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count();

  const session_stats snap = m_get_stats ? m_get_stats() : session_stats {};
  out["ring_size_bytes"] = snap.ring_size_bytes;

  json rist = json::parse(rist_stat_json(snap.rist));
  out["rist"] = std::move(rist);

  json ts_in;
  ts_in["bytes_total"] = snap.rist_bytes_total;  // agent derives bitrate
  out["ts_in"] = std::move(ts_in);

  json outs = json::array();
  for (const output_stat& ostat : snap.outputs) {
    outs.push_back(json::parse(output_stat_json(ostat, true)));
  }
  out["outputs"] = std::move(outs);

  if (snap.recording_active || snap.recording_bytes > 0) {
    json rec;
    rec["active"] = snap.recording_active;
    rec["bytes"] = snap.recording_bytes;
    rec["dropped_bytes"] = snap.recording_dropped;
    out["recording"] = std::move(rec);
  }

  // The agent-facing view: same standby object as /status, built from atomics.
  out["standby"] = json::parse(standby_stat_json(
      m_get_standby ? m_get_standby() : standby_stat {}, true));
  return out.dump();
}

auto control_server::setup_routes() -> void
{
  m_srv.set_payload_max_length(k_max_body_bytes);
  m_srv.set_read_timeout(5, 0);
  m_srv.set_write_timeout(5, 0);
  m_srv.set_keep_alive_timeout(5);
  m_srv.set_keep_alive_max_count(5);

  m_srv.set_pre_routing_handler(
      [this](const httplib::Request& req, httplib::Response& res)
          -> httplib::Server::HandlerResponse
      {
        if (!authorized(req)) {
          res.status = 401;
          res.set_content(R"({"ok":false,"error_code":"unauthorized"})",
                          "application/json");
          return httplib::Server::HandlerResponse::Handled;
        }
        return httplib::Server::HandlerResponse::Unhandled;
      });

  m_srv.Post("/start",
             [this](const httplib::Request& req, httplib::Response& res) -> void
             {
               receiver_config cfg;
               std::string parse_code;
               std::string parse_field;
               std::string parse_msg;
               if (!parse_start_body(
                       req.body, cfg, parse_code, parse_field, parse_msg))
               {
                 res.status = 400;
                 res.set_content(
                     error_body(parse_code, parse_field, parse_msg).dump(),
                     "application/json");
                 return;
               }

               const validation_result val_result = validate_config(cfg);
               if (!val_result.ok) {
                 // rtmp_codec_unsupported is a 400 at /start (fail early on
                 // the declared hint, §1.2); all structural errors are 400s.
                 res.status = 400;
                 res.set_content(
                     error_body(val_result.error_code,
                                val_result.field,
                                val_result.message)
                         .dump(),
                     "application/json");
                 return;
               }

               int status = 200;
               std::string err_code;
               std::string err_field;
               std::string err_msg;
               const bool started = m_on_start
                   && m_on_start(cfg, err_code, err_field, err_msg, status);
               if (started) {
                 json body;
                 body["ok"] = true;
                 body["schema_version"] = k_schema_version;
                 body["session_id"] = cfg.session_id;
                 body["state"] = "running";
                 // Echo outputs as id/type only — never URLs, never keys.
                 json outs = json::array();
                 for (const output_config& out : cfg.outputs) {
                   json obj;
                   obj["id"] = out.id;
                   obj["type"] = to_string(out.type);
                   outs.push_back(std::move(obj));
                 }
                 body["outputs"] = std::move(outs);
                 res.status = 200;
                 res.set_content(body.dump(), "application/json");
               } else {
                 res.status = status;
                 json err_body = error_body(
                     err_code.empty() ? "pipeline_launch_failed" : err_code,
                     err_field,
                     err_msg);
                 if (status == 409) {
                   std::lock_guard<std::mutex> guard(m_ctx.state.mutex);
                   err_body["session_id"] = m_ctx.state.session_id;
                 }
                 res.set_content(err_body.dump(), "application/json");
               }
             });

  m_srv.Post("/stop",
             [this](const httplib::Request& req, httplib::Response& res) -> void
             {
               bool has_session = false;
               std::string session_id;
               if (!req.body.empty()) {
                 try {
                   const json jbody = json::parse(req.body);
                   if (jbody.contains("session_id")
                       && jbody.at("session_id").is_string())
                   {
                     has_session = true;
                     session_id = jbody.at("session_id").get<std::string>();
                   }
                 } catch (const json::exception&) {
                   // tolerate a malformed/empty stop body (§5 leniency)
                 }
               }
               int status = 200;
               std::string err_code;
               const bool stopped =
                   m_on_stop && m_on_stop(has_session, session_id, err_code, status);
               if (stopped) {
                 json body;
                 body["ok"] = true;
                 body["schema_version"] = k_schema_version;
                 body["state"] = "stopped";
                 res.status = 200;
                 res.set_content(body.dump(), "application/json");
               } else {
                 res.status = status;
                 json err_body = error_body(
                     err_code.empty() ? "session_mismatch" : err_code,
                     "",
                     "stop rejected");
                 {
                   std::lock_guard<std::mutex> guard(m_ctx.state.mutex);
                   err_body["session_id"] = m_ctx.state.session_id;
                 }
                 res.set_content(err_body.dump(), "application/json");
               }
             });

  m_srv.Get("/status",
            [this](const httplib::Request& /*req*/, httplib::Response& res) -> void
            {
              res.status = 200;
              res.set_content(build_status_json(), "application/json");
            });

  m_srv.Get("/stats",
            [this](const httplib::Request& /*req*/, httplib::Response& res) -> void
            {
              res.status = 200;
              res.set_content(build_stats_json(), "application/json");
            });

  m_srv.Get("/healthz",
            [](const httplib::Request& /*req*/, httplib::Response& res) -> void
            {
              res.status = 200;
              res.set_content(R"({"ok":true})", "application/json");
            });
}

auto control_server::listen(const std::string& host, int port) -> bool
{
  setup_routes();
  if (!m_srv.bind_to_port(host, port)) {
    return false;
  }
  m_serving.store(true, std::memory_order_release);
  m_thread = std::thread([this]() -> void { m_srv.listen_after_bind(); });
  return true;
}

auto control_server::stop_listening() -> void
{
  if (m_serving.exchange(false, std::memory_order_acq_rel)) {
    m_srv.stop();
    if (m_thread.joinable()) {
      m_thread.join();
    }
  }
}
