// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Pat Carter

#ifndef OPEN_BROADCAST_RECEIVER_SOURCE_LIB_LIB_H
#define OPEN_BROADCAST_RECEIVER_SOURCE_LIB_LIB_H

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Forward declarations of the runtime components owned by app_context. Their
// full definitions live in their own modules; app_context is only ever
// destroyed in a translation unit (main.cpp) where the complete types are
// visible.
class rist_receive;
class control_server;
class ts_ring;
class output;
class recorder;

// ---------------------------------------------------------------------------
// Enums — the integer order MUST stay byte-for-byte identical to the encoder's
// (open-broadcast-encoder/source/lib/lib.h). The control-plane JSON maps these
// strings to/from the same enum values; see docs/CONTRACT.md §3.
// ---------------------------------------------------------------------------

enum class codec : std::uint8_t
{
  h264,
  h265,
  av1
};

// Output protocols for the copy-only fan-out (CONTRACT §3, schema_version 2;
// `hls` added in schema_version 6). The integer order is wire contract — do not
// renumber.
//
// `hls` is the segmented destination: the output cuts its transport stream into
// 2 s MPEG-TS segments and PUTs each one to an HTTP(S) ingest URL. It exists
// because H.264 is the only video codec RTMP/RTMPS carries on YouTube, whose
// only HEVC path is HLS ingest — so "H.265 to YouTube" is this output type, not
// a new encoder.
enum class output_proto : std::uint8_t
{
  rtmp,
  rtmps,
  srt,
  rist,
  hls
};

// Opt-in transcode tier (schema_version 3): an output with
// target == none is copy-only (the default tier). A non-none target decodes
// the arriving elementary stream and re-encodes it for that output only; it
// does not relax the server-wide copy-only default. Integer order is wire
// contract — none must stay 0.
enum class transcode_target : std::uint8_t
{
  none,
  h264,
  h265,
  // av1 is a valid TARGET, but only where it can be carried: MPEG-TS (srt/rist).
  // flvmux and eflvmux expose no video/x-av1 caps even in GStreamer 1.28, so an
  // av1 -> rtmp/rtmps output is refused rather than built and left un-negotiated.
  av1
};

struct transcode_config
{
  transcode_target target = transcode_target::none;
  int bitrate_kbps = 0;  // 0 = encoder default
  int gop = 0;           // 0 = encoder default
  // Output size, applied BEFORE the encoder so the destination receives the size
  // it was promised rather than the ingest size. 0 = leave native.
  //
  // Upscaling is a property of a RE-ENCODE, never of a copy: a copy output is a
  // tsparse passthrough and its frames are never touched, so a scale on a
  // copy-only output is refused at /start instead of being silently ignored.
  int scale_width = 0;
  int scale_height = 0;
  auto operator==(const transcode_config&) const -> bool = default;
};

// ---------------------------------------------------------------------------
// Transcode rate policy: the encoder target follows the link the receiver can
// actually see.
//
// The portal's `bitrate_kbps` is computed from destination metadata (codec,
// resolution, frame rate), which is why a 1440p h265 destination arrives as
// ~29860 kbps no matter what the uplink is doing. The receiver holds the one
// first-hand link figure in the path: the payload rate arriving over RIST,
// measured once a second from the cumulative byte counter. A target above that
// figure cannot be delivered by the link the content is already crossing, so
// the target is derived from it and the portal value is used only until a
// measurement exists (session just started, or the feed has not produced a
// full window yet).
//
// The share keeps the re-encode below the measured rate instead of equal to
// it: the transcode output and the retransmission it triggers both ride the
// same budget, and a target that matches the measured rate leaves no room for
// either.
// ---------------------------------------------------------------------------
struct transcode_bitrate_policy
{
  static constexpr int link_share_percent = 90;  // of the measured rate
  // Quality floor: below this a transcode is not worth publishing, so a link
  // measured above the floor never gets a lower target. A link measured BELOW
  // the floor wins -- asking for more than the link carries is the failure this
  // policy exists to prevent.
  static constexpr int floor_kbps = 1000;
  // Absolute ceiling: a single live re-encode above this is past what the
  // hardware tier and a live uplink sustain, whatever the measurement says.
  static constexpr int ceiling_kbps = 24000;
  // Re-target hysteresis: a new target is only pushed to the running encoder
  // when it differs by at least this much (kbps) AND this share (percent), so
  // per-second measurement jitter does not thrash the rate control.
  static constexpr int reselect_min_kbps = 500;
  static constexpr int reselect_min_percent = 10;
  // Rate a connect attempt starts at while the destination has not accepted a
  // publish yet. rtmp2sink holds the first FLV tag for the length of the
  // handshake, chunk-size and publish exchange (6-7 s against a local sink), and
  // the transit buffer behind it fills at whatever rate the encoder is told to
  // run at. At the measured-link target that buffer is full before the handshake
  // returns; at this rate it takes several times longer, which is the margin the
  // connect phase needs. The measured target is applied once publish is
  // confirmed.
  static constexpr int bootstrap_ceiling_kbps = 2000;
};

// The encoder target for one transcode output. `measured_link_kbps` is the
// measured payload rate (0 = no measurement); `portal_kbps` is the /start
// value (0 = the portal asked for the encoder default). Returns 0 only when
// there is neither a measurement nor a portal value, meaning "leave the
// encoder at its own default".
auto derive_transcode_bitrate_kbps(int measured_link_kbps, int portal_kbps)
    -> int;

// The rate one connect attempt starts at, before the destination has confirmed
// the publish. With no measurement this is the declared rate; with a measurement
// it is capped at
// transcode_bitrate_policy::bootstrap_ceiling_kbps (or the declared rate, when
// that is lower) so the transit buffer outlasts the handshake. The steady
// derive_transcode_bitrate_kbps target is applied once publish is confirmed.
auto derive_transcode_bootstrap_kbps(int measured_link_kbps, int portal_kbps)
    -> int;

// True when moving from `current_kbps` to `next_kbps` is worth re-targeting a
// running encoder for (see reselect_min_* above).
auto bitrate_change_is_material(int current_kbps, int next_kbps) -> bool;


// ---------------------------------------------------------------------------
// RIST OOB telemetry back-channel (receiver -> encoder). Byte-for-byte
// identical to open-broadcast-encoder/source/lib/lib.h:53-59. The encoder
// rejects any OOB payload whose size != sizeof(wan_telemetry). FROZEN: this
// struct is an ABR control signal, never a monitoring channel — see
// BACKPLANE.md §0/§13.4 (product repo).
// ---------------------------------------------------------------------------

struct __attribute__((packed)) wan_telemetry
{
  uint8_t link_quality;     // 0..100, raw byte (no byte order)
  uint32_t worst_case_rtt;  // milliseconds, network byte order on the wire
};
static_assert(sizeof(wan_telemetry) == sizeof(uint8_t) + sizeof(uint32_t),
              "wan_telemetry must be exactly 5 bytes");

// ---------------------------------------------------------------------------
// Named defaults for configuration fields (CONTRACT §4 recommended values)
// ---------------------------------------------------------------------------

struct receiver_defaults
{
  static constexpr int bandwidth = 6000;
  // Recovery buffer floor must leave room for several retransmit rounds over a
  // high-RTT mobile link. The reorder hold-off must be a SMALL fraction of the
  // buffer (librist default 15 ms) — a large reorder value eats the recovery
  // window and effectively disables retransmission (no NACKs → unrecovered loss).
  static constexpr int buffer_min_ms = 1000;
  static constexpr int buffer_max_ms = 5000;
  static constexpr int rtt_min_ms = 40;
  static constexpr int rtt_max_ms = 500;
  static constexpr int reorder_buffer_ms = 30;
  // How long a peer may be silent before it is declared dead. A flow's session
  // timeout is the MAX across its peers, so THIS value -- the receiver's own peer
  // -- governs the receiver's flow regardless of what a bridge advertises
  // (RISTNet.cpp copies mSessionTimeout onto every peer). librist raises it to at
  // least 4 x keepalive, and then declares a peer dead at
  // max(2 x recovery buffer, this value), so shortening this on its own changes
  // nothing unless --buffer-max comes down with it.
  static constexpr int session_timeout_ms = 5000;
};

// ---------------------------------------------------------------------------
// Configuration (schema_version 5 — TRANSPORT_PROFILE §1.1; v3 adds the
// optional outputs[].transcode object, v4 its `scale`, v5 `standby` + source
// geometry)
// ---------------------------------------------------------------------------

// 4: outputs[].transcode gains `scale`, and `codec` gains "av1". Both change what
// a body MEANS, so an older receiver must reject the body rather than ignore the
// parts it does not know -- a silently dropped upscale is worse than a refusal.
//
// 5: the optional top-level `standby` object (the slate/standby source) and the
// optional source geometry (source.width/height/fps). Also purely additive.
//
// 6: outputs[].type gains "hls" (segmented MPEG-TS pushed to an HTTP(S) ingest
// URL). Additive for both sides — an encoder that never sends it is unchanged —
// but a v5 receiver does not know the type, so the bump is what lets it refuse
// the body instead of failing the output at build time.
inline constexpr int k_schema_version = 6;
inline constexpr std::size_t k_max_outputs = 8;

// The arriving picture's geometry (schema_version 5). /start carried
// source.codec only; a standby source/slate has to match the live picture, so
// its size and rate now cross the wire. 0 = unknown (the encoder did not say),
// never a guessed value -- a slate that assumes 1080p on a 720p session is a
// visible defect, so "unknown" must stay expressible.
struct source_geometry
{
  int width = 0;
  int height = 0;
  int fps = 0;
  auto operator==(const source_geometry&) const -> bool = default;
};

// Standby/slate source (schema_version 5). When `enabled`, the receiver holds a
// slate on air for the whole fan-out while no live media is arriving, so a
// destination connection is never starved into a reconnect. Every field is
// optional on the wire and carries the default below.
//
// It is part of the WIRE config (receiver_config), so it participates in the
// /start idempotency comparison: re-posting the same body with the same standby
// block is a no-op, and changing only the slate is a differing body (409).
struct standby_config
{
  bool enabled = false;
  int width = 0;              // 0 = unknown
  int height = 0;
  int fps = 0;
  int bitrate_kbps = 1500;
  int max_live_gap_s = 1800;
  int live_gap_ms = 1500;
  int live_hold_ms = 500;
  int max_gap_ms = 1000;
  std::string brand_image;    // absolute path inside the container; empty = none
  std::string text = "stream standby";
  auto operator==(const standby_config&) const -> bool = default;
};

struct ingest_config
{
  std::string rist_listen = "rist://@[::]:5000";
  // Connect-mode ingest (trunk). Empty = listen mode, as today: the receiver
  // binds rist_listen and waits for the encoder/relay to dial in. Non-empty =
  // the receiver DIALS this RIST sender instead (no `@`, so librist creates a
  // Receiver Peer in connecting mode) and never binds a listen socket.
  //
  // Why this exists: a BYON venue sender crosses a relay, and the node's
  // receiver sits behind its own NAT — nothing can dial it, so it has to be
  // the caller. Setting BOTH a listen URL and connect_url is a config error
  // (see validate_config): "try both" would half-bind a port nothing reaches
  // and mask the mistake.
  std::string connect_url;
  // SRP client credentials for the trunk. librist's ONLY client-side mechanism
  // is the URL's `username=` / `password=` parameters (RIST_URL_PARAM_SRP_USERNAME
  // / _PASSWORD) — rist_parse_address2 fills rist_peer_config.srp_username /
  // srp_password from them and RISTNet then enables SRP on the peer. There is no
  // settings-struct field for them, so unlike the PSK they legitimately ride the
  // URL; the URL is logged only up to its '?' (see receive.cpp) so they never
  // reach a log line.
  std::string srp_username;
  std::string srp_password;
  int bandwidth = receiver_defaults::bandwidth;
  int buffer_min = receiver_defaults::buffer_min_ms;
  int buffer_max = receiver_defaults::buffer_max_ms;
  int rtt_min = receiver_defaults::rtt_min_ms;
  int rtt_max = receiver_defaults::rtt_max_ms;
  int reorder_buffer = receiver_defaults::reorder_buffer_ms;
  int session_timeout = receiver_defaults::session_timeout_ms;
  auto operator==(const ingest_config&) const -> bool = default;
};

// One fan-out destination. `url` and `key_or_streamid` are secrets-adjacent:
// the key is never echoed or logged, and the URL is validated + redacted per
// CONTRACT §2/§9. The pinned_* fields are runtime state produced by egress
// validation (M1.2): the vetted resolved IP that the pipeline MUST connect to
// (DNS-rebinding resistance — never re-resolve at connect/reconnect). They are
// deliberately excluded from equality so /start idempotency compares the wire
// config, not DNS weather.
struct output_config
{
  std::string id;
  output_proto type = output_proto::rtmp;
  std::string url;
  std::string key_or_streamid;

  std::string host;       // parsed authority host (kept for TLS SNI / tcUrl)
  int port = 0;           // parsed or scheme-default port
  std::string path;       // URL path (RTMP app), no query
  std::string pinned_ip;  // vetted resolved IP literal (connect target)

  // Opt-in per-output transcode (schema_version 3). Part of the wire config,
  // so it participates in equality; the runtime parsed/pinned fields above
  // stay deliberately excluded.
  transcode_config transcode;

  auto operator==(const output_config& other) const -> bool
  {
    return id == other.id && type == other.type && url == other.url
        && key_or_streamid == other.key_or_streamid
        && transcode == other.transcode;
  }
};

struct receiver_config
{
  int schema_version = k_schema_version;
  std::string session_id;
  ingest_config ingest;
  codec in_codec = codec::h264;  // the codec arriving over RIST (source.codec hint)
  // The rest of the `source` object (schema_version 5). `codec` stays in
  // in_codec because every decode/fan-out call site already reads it there;
  // this carries the geometry the slate has to match.
  source_geometry source;
  standby_config standby;        // schema_version 5; disabled by default
  std::vector<output_config> outputs;
  auto operator==(const receiver_config&) const -> bool = default;
};

// Operator-side runtime options that never appear on the wire (CLI flags).
struct runtime_options
{
  std::string psk;          // --psk <hex>; empty = no encryption (self-host)
  int psk_aes = 256;        // --psk-aes 128|256
  std::string record_dir;   // --record-dir; empty = no recording
  int idle_timeout_s = 0;   // --idle-timeout; 0 = off
  // --allow-enhanced-rtmp: permit an h265 transcode target on rtmp/rtmps.
  // H.265 needs the Enhanced FLV muxer (eflvmux); platform eRTMP-HEVC support
  // varies, so the operator opts in explicitly.
  bool allow_enhanced_rtmp = false;
};

// ---------------------------------------------------------------------------
// Egress policy (M1.2 / REVIEW C2) — SSRF & rebinding resistance
// ---------------------------------------------------------------------------

struct egress_policy
{
  // --egress-allow-private: self-host opt-out permitting RFC1918/ULA/CGNAT
  // destinations (LAN restreaming). Loopback, link-local (incl. the cloud
  // metadata range) and multicast stay forbidden even with the opt-out.
  bool allow_private = false;
  // --egress-deny <cidr,...>: unconditional deny-list, applied after the
  // class checks (the hosted agent passes the node subnet + metadata ranges).
  std::vector<std::string> deny_cidrs;
};

// Resolver injection point so validation is unit-testable with a rebinding
// stub. Fills `ips` with numeric literals (IPv4 dotted / IPv6 hex). The
// default implementation is getaddrinfo.
using resolve_fn =
    std::function<bool(const std::string& host, std::vector<std::string>& ips)>;

auto default_resolver() -> resolve_fn;

// Stable-partition `ips` so every IPv4 literal precedes every IPv6 literal,
// preserving getaddrinfo's order within each family. `validate_and_pin_outputs`
// pins `ips.front()` and the pipeline never re-resolves, so the order chosen
// here IS the connect family for the output's whole lifetime. A destination
// that has an A record must therefore connect over IPv4: glibc's RFC 6724 sort
// returns AAAA first whenever the host holds a routable-looking IPv6 address
// (e.g. a docker bridge with ULA/GUA), even when there is no IPv6 default
// route — the container then has a name that "resolves" and cannot connect.
// Exposed for unit testing; `default_resolver` calls it.
auto order_addresses_prefer_ipv4(std::vector<std::string>& ips) -> void;

// Classify an IP literal against the policy. Returns nullptr when the address
// is an acceptable egress target, else a short reason ("loopback",
// "link_local", "private", "multicast", "denylist", "unparsable", ...).
auto forbidden_reason(const std::string& ip_literal,
                      const egress_policy& policy) -> const char*;

// ---------------------------------------------------------------------------
// Runtime state (shared across the control, receive and fanout threads)
// ---------------------------------------------------------------------------

struct receiver_state
{
  std::atomic_bool is_running {false};

  // Guards cfg, session_id, started_at, last_bus_error.
  std::mutex mutex;
  receiver_config cfg;
  std::string session_id;
  std::chrono::steady_clock::time_point started_at;
  std::string last_bus_error;

  // Telemetry mirror (also sent over RIST OOB). Lock-free for /status reads.
  std::atomic<int> link_quality {0};
  std::atomic<uint32_t> worst_rtt {0};
  std::atomic_bool have_peer {false};

  // Media liveness for the --idle-timeout watchdog: absolute payload byte
  // count and the steady-clock time of the last RIST payload.
  std::atomic<uint64_t> rist_bytes {0};
  std::atomic<int64_t> last_payload_ms {0};  // steady_clock ms; 0 = never
};

struct app_context
{
  receiver_state state;
  std::unique_ptr<rist_receive> receive;
  std::unique_ptr<control_server> control;
  std::string auth_token;  // empty => dev/no-auth mode
};

// ---------------------------------------------------------------------------
// Stats snapshots (GET /status outputs[] + GET /stats — TRANSPORT_PROFILE
// §1.3/§1.4). Built from atomics by main's snapshot callback; the /stats
// handler MUST NOT take pipeline locks or block the distribution path.
// ---------------------------------------------------------------------------

// Per-peer view (vendored librist rist_stats_receiver_peer — verified present
// at implementation, closing TRANSPORT_PROFILE §5.1): each link in a bond
// arrives as a separate peer, so this is the per-WAN-path panel view.
struct rist_peer_stat
{
  uint32_t id = 0;            // librist internal peer id
  uint32_t rtt_ms = 0;
  double avg_rtt_ms = 0.0;
  uint64_t received = 0;      // data packets from this peer
  uint64_t received_bytes = 0;
  uint64_t bandwidth_bps = 0;
};

struct rist_flow_stat
{
  double quality = 0.0;
  uint32_t rtt_ms = 0;
  // ~1 s window figures: what the last completed window counted, not a running
  // total. Difference nothing against these.
  uint64_t received_window = 0;
  uint64_t missing = 0;  // live queue depth at window close, not a count
  uint64_t recovered_window = 0;
  uint64_t recovered_one_retry_window = 0;
  uint64_t lost_window = 0;
  uint64_t reordered = 0;
  // Cumulative since the session's listener started: every emission's delta
  // folded in. These are the figures a rate/health consumer differences.
  uint64_t received_total = 0;
  uint64_t recovered_total = 0;
  uint64_t recovered_one_retry_total = 0;
  uint64_t lost_total = 0;
  uint64_t bandwidth_bps = 0;
  uint64_t retry_bandwidth_bps = 0;
  std::vector<rist_peer_stat> peers;
};

// One librist receiver_flow emission. librist memsets flow->stats_instant on
// every emission, so each field is a delta for the interval since the previous
// one, never a running total.
struct rist_flow_delta
{
  uint64_t received = 0;
  uint64_t missing = 0;
  uint64_t recovered = 0;
  uint64_t recovered_one_retry = 0;
  uint64_t lost = 0;
  uint64_t reordered = 0;
  uint32_t worst_rtt_ms = 0;
};

// One closed ~1 s window plus the running totals that include it.
struct rist_flow_window
{
  rist_flow_delta window;
  uint64_t samples = 0;      // emissions folded into this window
  uint64_t received_total = 0;
  uint64_t recovered_total = 0;
  uint64_t recovered_one_retry_total = 0;
  uint64_t lost_total = 0;
};

// Folds per-interval emissions into a ~1 s window and into session-cumulative
// totals. librist emits far more often than 1 Hz (the flow's stats interval is
// never applied upstream, so the callback runs at the protocol loop's event
// rate — measured at ~15/s idle, ~150/s under loss), so a single emission is
// neither a window nor a total and the two figures must be produced separately.
class rist_flow_accumulator
{
public:
  // Fold one emission. Returns true and fills `out` when this emission closes a
  // window of at least `window_ms`; false while the window is still open (the
  // delta is already folded into both the window and the totals).
  auto add(const rist_flow_delta& delta,
           int64_t now_ms,
           int64_t window_ms,
           rist_flow_window& out) -> bool;
  auto reset() -> void;

private:
  bool m_started = false;
  int64_t m_window_start_ms = 0;
  rist_flow_delta m_window;
  rist_flow_delta m_total;
  uint64_t m_samples = 0;
};

struct output_stat
{
  std::string id;
  std::string type;
  std::string state;
  transcode_target transcode = transcode_target::none;  // none = copy-only
  // Chosen encoder element (e.g. "vah264enc") for a transcode output; empty
  // for copy-only (the JSON object is omitted entirely then).
  std::string transcode_encoder;
  // Whole-frame ring drops for this output's frame_ring cursor (transcode
  // outputs only; 0 for copy-only).
  uint64_t frames_dropped = 0;
  int64_t connected_s = 0;
  uint64_t reconnects = 0;
  // Sink truth: cumulative bytes and media buffers handed to the destination's
  // protocol element. The JSON's `bytes_sent` is serialised from this same
  // value, so the two cannot disagree.
  uint64_t bytes_published_total = 0;
  uint64_t frames_published_total = 0;
  // appsrc-push total: raw decoded frames (transcode) or AUs (copy). It is a
  // superset of bytes_published_total and never the socket counter.
  uint64_t bytes_pushed = 0;
  uint64_t dropped_bytes = 0;
  bool audio_dropped = false;
  // Buffers the muxer's audio pad received; 0 with audio_dropped=false is an
  // audio branch that is linked but has published nothing yet.
  uint64_t audio_frames = 0;
  std::string last_error;  // empty = none; never contains URLs/keys
};

struct session_stats
{
  uint64_t ring_size_bytes = 0;
  bool recording_active = false;
  uint64_t recording_bytes = 0;
  uint64_t recording_dropped = 0;
  uint64_t rist_bytes_total = 0;  // ingest byte counter (agent derives rate)
  rist_flow_stat rist;
  std::vector<output_stat> outputs;
};

// ---------------------------------------------------------------------------
// librist log sink: consecutive identical librist lines collapse to the first
// plus a periodic repeat count (librist emits the same ERROR once a second for
// as long as the condition holds — e.g. "the peer sent clear communication"
// during an encoder's keying window — which otherwise floods the container
// log and hides everything else).
// ---------------------------------------------------------------------------
void librist_log_write(const char* msg);

// ---------------------------------------------------------------------------
// Enum <-> string helpers (docs/CONTRACT.md §3)
// ---------------------------------------------------------------------------

auto to_string(codec cod) noexcept -> const char*;
auto to_string(output_proto proto) noexcept -> const char*;
auto to_string(transcode_target target) noexcept -> const char*;

auto parse_codec(std::string_view str, codec& out) noexcept -> bool;
auto parse_output_proto(std::string_view str, output_proto& out) noexcept
    -> bool;
// Parse a transcode target codec ("h264"|"h265"). "none" is NOT accepted:
// copy-only is expressed by omitting the transcode object, so a present
// transcode.codec must name a real target codec.
auto parse_transcode_target(std::string_view str,
                            transcode_target& out) noexcept -> bool;

// Build the RIST listener URL the receiver hands to initReceiver. Mirrors the
// encoder's recovery params and appends timing-mode=0 (SOURCE — every RIST hop
// runs SOURCE; ARRIVAL SIGABRTs under the double hop, see CONTRACT §4). The
// base (scheme + "@host:port") is taken from ingest.rist_listen up to any '?'.
// NOTE: it does NOT append a profile= URL param — librist's URL parser rejects
// it; the ADVANCED profile is set via RISTNetReceiverSettings.mProfile
// (see receive.cpp). The PSK never enters this URL (secrets never enter URLs);
// it travels via RISTNetReceiverSettings.mPSK.
auto build_listener_url(const ingest_config& ingest) -> std::string;

// Build the CONNECT-mode URL: the one the receiver dials, for a trunk ingest
// where a relay's listening sender holds the far end. Same tuning parameters
// as build_listener_url (including timing-mode=0 — the trunk is a THIRD hop and
// the ARRIVAL assertion is worse over three, not better: measured on the real
// chain, see DECISIONS.md §24) but the base keeps NO '@', because '@' means
// "this end binds" and a connect-mode receiver must not bind anything.
// Returns an empty string when ingest.connect_url is empty.
auto build_connect_url(const ingest_config& ingest) -> std::string;

// True when this ingest config dials a peer instead of binding a listener.
auto ingest_is_connect_mode(const ingest_config& ingest) noexcept -> bool;

// The part of a RIST URL that may be logged: scheme, host and port, with the
// query (SRP credentials and tuning) removed. Every log line that names an
// endpoint goes through this.
auto loggable_endpoint(std::string_view url) -> std::string;

// Parse the numeric port from a "rist://@[::]:PORT" / "rist://@host:PORT"
// listen URL. Returns -1 if it cannot be determined.
auto listen_port_from_url(const std::string& rist_listen) noexcept -> int;

// Parse "scheme://host:port[/path][?...]" into host + port (handles bracketed
// IPv6). Returns false if host/port cannot be determined.
auto parse_authority(const std::string& url,
                     std::string& host,
                     int& port) noexcept -> bool;

// ---------------------------------------------------------------------------
// Validation (pure: no GStreamer, no JSON). Field-shape/type checks live in the
// JSON parser (control.cpp); these are the cross-field/value rules of
// CONTRACT §4 / TRANSPORT_PROFILE §1.1–1.2 that do not need the GStreamer
// registry.
// ---------------------------------------------------------------------------

struct validation_result
{
  bool ok = true;
  std::string error_code;  // e.g. "out_of_range", "bad_url", "forbidden_destination"
  std::string field;       // e.g. "ingest.bandwidth", "outputs[1].url"
  std::string message;
};

// Structural validation: ingest bounds, outputs count/id uniqueness,
// scheme/type match, URL parse + pipeline safety, rtmp_codec_unsupported.
// Fills outputs[].host/port/path as a side effect (parse once).
auto validate_config(receiver_config& cfg) -> validation_result;

// Egress validation (M1.2): resolve every output host through `resolve`,
// reject forbidden destinations per `policy`, and PIN the vetted IP into
// outputs[].pinned_ip. Error code "forbidden_destination" names the output ID
// only (never the resolved IP — don't leak topology). Call after
// validate_config; separated so unit tests can inject a rebinding resolver.
auto validate_and_pin_outputs(receiver_config& cfg,
                              const egress_policy& policy,
                              const resolve_fn& resolve) -> validation_result;

// True if `str` is safe to interpolate into a single-quoted gst_parse_launch
// property value (no quote-escape / control characters).
auto is_pipeline_safe(std::string_view str) noexcept -> bool;

// ---------------------------------------------------------------------------
// Element availability (TRANSPORT_PROFILE §1.2 element_unavailable)
// ---------------------------------------------------------------------------

// One element requirement. ANY listed factory name satisfies it — a transcode
// chain lists a VAAPI and a software alternative, so presence must be
// "any of". `transcode` marks the requirement as belonging to the opt-in
// transcode chain (so /start reports transcode_unavailable, not
// element_unavailable, when it is the one missing).
struct element_requirement
{
  std::vector<std::string> names;
  bool transcode = false;
  auto operator==(const element_requirement&) const -> bool = default;
};

// Elements one output template needs: the base chain for `proto`, plus the
// decode -> convert -> encode chain when `transcode.target != none` (the
// decoder is chosen from the source `in_codec`).
auto required_elements(output_proto proto,
                       const transcode_config& transcode,
                       codec in_codec) -> std::vector<element_requirement>;

// Registry probe, injected for testability: the real implementation is
// gst_element_factory_find; unit tests pass a stub.
using element_present_fn = std::function<bool(const char*)>;

struct missing_requirement
{
  std::string element;  // first name of the unsatisfied requirement
  bool transcode = false;
  auto operator==(const missing_requirement&) const -> bool = default;
};

// First requirement not satisfied by `present`, or nullopt when all are met.
auto first_missing_requirement(const std::vector<element_requirement>& reqs,
                               const element_present_fn& present)
    -> std::optional<missing_requirement>;

// ---------------------------------------------------------------------------
// Transcode element selection (single source of truth)
//
// These functions own the element alternatives for the opt-in transcode tier.
// required_elements() preflights exactly these, and the runtime decoder/output
// pick from them at build time, so preflight and runtime can never disagree.
// Hardware (VAAPI/RADV) is listed first, software fallback second.
// ---------------------------------------------------------------------------

// Decoder for the arriving elementary stream, keyed by the source codec.
// Ordered hardware first, software last; the decode stage walks this list
// attempt by attempt rather than committing to its first entry.
auto transcode_decoder_alternatives(codec in_codec) -> std::vector<std::string>;

// The usable subset of transcode_decoder_alternatives(), in the same order:
// every decoder the registry has, hardware first. The decode stage builds from
// this list and degrades to the next entry when an attempt produces no frames,
// so a hardware decoder the driver advertises but the element cannot negotiate
// (VAAPI on RDNA4 refuses some AV1 streams) costs one attempt, not the stage.
auto transcode_decoder_chain(codec in_codec, const element_present_fn& present)
    -> std::vector<std::string>;

// Elementary-stream parser ahead of the decoder, keyed by the source codec.
auto transcode_source_parser_alternatives(codec in_codec)
    -> std::vector<std::string>;

// Encoder for the target codec (the output's transcode target).
auto transcode_encoder_alternatives(transcode_target target)
    -> std::vector<std::string>;

// Target-codec parser element name ("h264parse" / "h265parse"); nullptr for
// transcode_target::none.
auto transcode_target_parser(transcode_target target) -> const char*;

// Muxer for a transcode output: flvmux (h264 rtmp/rtmps), eflvmux (h265
// rtmp/rtmps — Enhanced FLV; legacy flvmux cannot carry H.265), mpegtsmux
// (h264/h265 srt/rist). nullptr for a copy-only config.
auto transcode_muxer(output_proto proto, transcode_target target) -> const char*;

// First alternative for which `present` returns true, or nullopt when none is
// available (the preflight reports the missing requirement).
auto choose_present(const std::vector<std::string>& alternatives,
                    const element_present_fn& present)
    -> std::optional<std::string>;

// Reject an h265 transcode target on an rtmp/rtmps output unless the operator
// passed --allow-enhanced-rtmp. Returns 400 bad_enum naming
// outputs[i].transcode.codec; the runtime null-flag check mirrors this so the
// flag and the pipeline are never inconsistent.
auto validate_transcode_targets(const receiver_config& cfg,
                                bool allow_enhanced_rtmp) -> validation_result;

#endif  // OPEN_BROADCAST_RECEIVER_SOURCE_LIB_LIB_H
