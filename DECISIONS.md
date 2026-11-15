# DECISIONS.md — open-broadcast-receiver redevelopment

Date: 2026-05-30
Authors: synthesis architect (verified against encoder + ndi-rist-server + rist-cpp sources)
Status: ACCEPTED. The control-plane decision below is FINAL per the judge; everything else is built around it.

This document records every significant design decision for the new **headless** `open-broadcast-receiver`
(`/home/pat/Projects/open-broadcast/open-broadcast-receiver`, empty git repo, branch `main`, no commits) and the
required changes to the existing `open-broadcast-encoder`. Each decision states the choice, the rationale, and the
alternatives that were rejected. The companion documents are CONTRACT.md (wire format), GSTREAMER.md (verified
pipeline templates) and IMPL_PLAN.md (file tree + change-list).

---

## 0. Context (verified, not assumed)

The following were confirmed by reading the actual files on this box, not from the project summary:

- `wan_telemetry` is `struct __attribute__((packed)) { uint8_t link_quality; uint32_t worst_case_rtt; }` with a
  `static_assert(sizeof(wan_telemetry) == 5)` — `source/lib/lib.h:53-59`.
- `rist_oob_cb` hard-gates on `size != sizeof(wan_telemetry)` (i.e. exactly 5) then `memcpy` + `ntohl(worst_case_rtt)`
  — `source/main.cpp:77-90`.
- The encoder is the RIST **caller**: URL `rist://{host}:{port}?bandwidth=..&buffer-min=..&buffer-max=..&rtt-min=..&rtt-max=..&reorder-buffer=..&timing-mode=2`, **no `@`**, ports step `port + 2*i`, `mProfile = RIST_PROFILE_ADVANCED` — `source/transport/transport.cpp:88-109`.
- Enums are `enum class codec : uint8_t { h264, h265, av1 }` and `enum class encoder : uint8_t { amd, qsv, nvenc, software }` — `source/lib/lib.h:26-39`. **Order is the wire contract for the JSON int mapping.**
- `kEncoderTemplates[encoder][codec]` fragments use `name=videncoder bitrate={}` and terminate in a parse element with `config-interval=1` (except av1) — `source/encode/encode.cpp:197-253`.
- cpp-httplib **0.40.0** is at `/mnt/data/projects/llama.cpp/vendor/cpp-httplib/httplib.h`; `set_bearer_token_auth`, `set_pre_routing_handler`, `set_payload_max_length`, `set_read_timeout`, `set_keep_alive_timeout` all present.
- nlohmann/json **3.12.0** is system-installed at `/usr/include/nlohmann/json.hpp` with a CMake config package.
- The reference `ndi-rist-server/main copy.cpp` uses `RISTNetReceiver` + appsrc with caps `video/mpegts,systemstream=true,packetsize=188` but `mProfile = RIST_PROFILE_MAIN` and an rpclib server on `0.0.0.0:5999`.

---

## 1. Control plane: REST/JSON over HTTP (cpp-httplib + nlohmann/json) — FINAL

**Decision.** The receiver runs an `httplib::Server`; the encoder runs an `httplib::Client`. Bodies are
nlohmann/json. Every request carries `Authorization: Bearer <token>` (mandatory shared secret). Endpoints:
`POST /start` (configure+start), `POST /stop`, `GET /status`, `GET /healthz`. All bodies are versioned with
`"schema_version": 1`. The control plane is **separate from the media path** — see §3.

**Rationale (the dependency math and debuggability decide it):**

1. **Zero new linked libraries.** cpp-httplib is header-only (needs only pthread, already supplied by
   `Threads::Threads` in both repos) and nlohmann/json is system-installed with a CMake config. The entire
   control-plane footprint is *two headers, zero ExternalProject builds*.
2. **The opposite extreme is unbuildable here.** rpclib is **not** on the box (`/usr/include/rpc` is glibc `netdb.h`
   only; no `rpc/server.h`, no pkg-config, no vcpkg). Using it would mean vendoring an unmaintained 2.3.0 tree that
   internally pins `CMAKE_CXX_STANDARD 14`, built under gcc 16 — the single largest unquantified risk for a
   one-controller command bus.
3. **The new payload is nested and versioned.** The redesign requires an *array of outputs*, each with type
   (rtmp/srt/rist), url, key/streamid, params, and per-stream video/audio copy-vs-reencode + codec/encoder/bitrate/upscale.
   Self-describing JSON models this cleanly and additively. The original receiver's flat positional
   `MSGPACK_DEFINE_ARRAY RpcData` (field *order* is the wire contract, single rtmp destination) is exactly the shape
   that silently corrupts when a field is added.
4. **Headless cloud bring-up.** curl-debuggable, line-oriented HTTP with standard status codes (200/400/401/409/500)
   is materially better for an unattended VPS than binary msgpack-rpc on TCP 5999.
5. **The classic HTTP weakness is neutralized here.** Real-time receiver health already arrives over the RIST OOB
   channel (the 5-byte `wan_telemetry`). The control plane only needs request/response configure/start/stop plus a
   pull `GET /status`, so HTTP's polling model is sufficient, and `GET /status` gives the encoder a second,
   media-independent way to detect a wedged receiver.
6. **It fits the repo conventions.** C++20, `Threads::Threads` already linked, RAII/ASan per CLAUDE.md. Software-only
   GStreamer paths on this box validate the full control + pipeline-assembly flow even though only x264/x265/avenc_aac
   are locally testable.

**Alternatives rejected:**

- **rpclib + msgpack-rpc (Proposal 1).** Not on the box; unmaintained, C++14-pinned, unverified under gcc 16. Binary
  on TCP 5999 is not curl/nc-debuggable; no built-in auth/TLS (original bound `0.0.0.0:5999` wide open). RPC's
  synchronous-status advantage is moot because async health already arrives via RIST OOB.
- **Length-prefixed JSON over raw TCP (Proposal 3, runner-up).** Identical zero-new-dependency footprint and correct
  reliable/ordered TCP semantics, but you hand-roll framing, partial-read/short-write handling, max-length
  allocation-DoS guards, socket timeouts, and auth — surface cpp-httplib already provides as library primitives
  (routing, keep-alive/timeout limits, `set_bearer_token_auth`). For one vendored header you remove that whole class
  of hand-rolled bugs and gain curl/Postman debuggability and a TLS compile flag. Choose this only if vendoring even
  one header were unacceptable.
- **Reuse the RIST OOB channel for control.** Wrong substrate. `sendOOBData` is a single `rist_oob_write` with no
  fragmentation/ACK/ordering and is "not protected for network loss"; an OOB write failure can tear down live media
  (see §6 wrapper bug). The encoder already hard-gates OOB to exactly 5 bytes, so the channel is semantically claimed
  by telemetry; a multi-destination configure payload is hundreds of bytes to low-kB with no reassembly layer.
- **gRPC.** Unavailable (no libgrpc, no grpc_cpp_plugin, no vcpkg) and oversized; its strengths are irrelevant for one
  trusted encoder controlling one receiver.

---

## 2. Endpoints, idempotency, and single-controller model

**Decision.** `POST /start` configures and starts in one call; it is idempotent on an identical body (returns 200
describing the running session) and rejects a *second concurrent, differing* session with **409 `already_running`**.
`POST /stop` stops; `session_id` is optional but if present and mismatched returns 409. `GET /status` returns pipeline
state plus telemetry mirrored from the OOB channel. `GET /healthz` is a token-gated liveness probe.

**Rationale.** The receiver serves exactly one encoder. Combining configure+start avoids a partial-config state
machine. Idempotency lets the encoder retry a flaky `POST /start` safely. 409 (not 400) makes "already running"
distinguishable from a malformed request so the encoder can decide to `stop` then re-`start`.

**Rejected:** separate `/configure` + `/start` (extra round trips, partial-state hazard on an unattended daemon);
allowing concurrent sessions (one receiver = one pipeline = one bus, see GSTREAMER.md §1).

---

## 3. Media path unchanged; RIST listener mirrors the caller

**Decision.** The media path stays on RIST/UDP exactly as today. The receiver **listens** with one RIST URL per
stream: `rist://@[::]:PORT?...` (or `rist://@0.0.0.0:PORT?...`). It mirrors the encoder's recovery params and
**`timing-mode=2`** in the URL, and sets `mProfile = RIST_PROFILE_ADVANCED`.

**Rationale.**
- The encoder is the caller (no `@`), so the receiver must listen (`@` makes librist `initiate_conn=0`).
- **Profile must match.** Encoder = ADVANCED (verified transport.cpp:106). The reference receiver used MAIN — this is
  the single load-bearing RIST change. SIMPLE has no OOB channel at all; MAIN vs ADVANCED differ in the control-channel
  feature set the bidirectional OOB telemetry depends on. Mismatch prevents the GRE/RTCP handshake from converging.
- **`reorder-buffer` must be carried in the URL.** The rist-cpp wrapper copies most of `mPeerConfig` into
  `mRistPeerConfig` in `initReceiver` but **omits `recovery_reorder_buffer`**, so the only reliable way to set it on
  the receiver is the URL query string. Put `buffer-min/max`, `rtt-min/max`, `reorder-buffer`, `timing-mode=2` all in
  the listen URL (and set the struct fields as sane defaults).
- **No PSK.** The encoder sets no `mPSK`/`mCNAME`; the receiver must leave them empty or the AES handshake fails
  one-sided.
- **Multi-stream:** the encoder uses `port + 2*i`; add one listen URL per stream with the matching port.

**Rejected:** changing the media transport to SRT/RTP-only (breaks the encoder, discards the working RIST recovery and
OOB back-channel); setting reorder-buffer only via the struct (silently ignored by the wrapper).

---

## 4. Bidirectional OOB telemetry: receiver implements the encoder's existing 5-byte contract

**Decision.** The receiver computes `link_quality` (0–100) and `worst_case_rtt` (ms) from `rist_stats` on each ~1 Hz
`statisticsCallback` and sends exactly 5 bytes back to the encoder peer via `RISTNetReceiver::sendOOBData`, in the
byte-identical layout the encoder already consumes. The same values are cached into receiver state for `GET /status`.

**Rationale.** The encoder already registers `networkOOBDataCallback` and expects this struct; the original receiver
implemented *no* telemetry. On a receiver, the populated stats arm is `stats.stats.receiver_flow`
(`stats_type == RIST_STATS_RECEIVER_FLOW`) — **not** `sender_peer`, which is what the encoder reads on its side.
`receiver_flow.quality` is `received*100/(received+missing)` (0–100 double), matching the 0–100 semantics the
encoder's `scale_encoder_bitrate` drives its adaptive loop with. `worst_case_rtt` = `receiver_flow.rtt` (ms),
optionally maxed over `receiver_flow.peers[].rtt` for a conservative worst-case.

Wire packing must be explicit to avoid any ABI/packing surprise:
```c
uint8_t pkt[5];
pkt[0] = quality_0_100;            // link_quality (raw byte, no byte order)
uint32_t be = htonl(rtt_ms);       // worst_case_rtt, network order
memcpy(&pkt[1], &be, 4);           // send exactly 5 bytes
```
The encoder does `ntohl`. Send one packet per stats tick aligned to the ~1 Hz `statisticsCallback`.

**Rejected:** sending raw host-order ints (encoder would misread RTT); sending the full packed struct pointer (works
but the explicit buffer removes any tail-padding doubt); reading `sender_peer` on the receiver (wrong union arm,
garbage values).

---

## 5. Copy-by-default with optional reencode and multi-destination

**Decision.** The receiver supports three video dispositions per output: **copy** (passthrough h264/h265/av1 parse →
no decode), **reencode** (decode → optional upscale → encode via the `[encoder][codec]` template matrix), each output
selectable independently. Audio is copied (aacparse) by default and reencoded (avdec_aac → avenc_aac) only when an
output requests it. Multiple destinations fan out from a `tee` in a single pipeline. This replaces the original
receiver, which **always** reencoded video and **always** copied audio to a **single** rtmp destination.

**Rationale.** Copy is cheap and lossless and is the common case (the encoder already produced the target codec);
reencode is for transcode/upscale/codec-bridging. Independent per-output disposition is what enables, e.g., copying
h265 to SRT while reencoding to h264 for an RTMP CDN (see §5a). One pipeline = one bus = unified EOS/ERROR/teardown
(GSTREAMER.md §1).

### 5a. RTMP codec constraint is enforced in control logic

**Decision.** `flvmux` (all RTMP output) accepts **only** H.264(avc)+AAC(raw) — verified from sink-pad caps on this
box (no H.265, no AV1). When an output is `type=rtmp|rtmps` and the effective video codec is h265/av1, the receiver
**must** either (a) reject that output with a 400 `bad_enum`/`out_of_range`-class error naming the field, or (b) force
an H.264 reencode sub-branch *just for the RTMP leg* (decode → x264enc/nvh264enc → flvmux) while other outputs copy
the original codec.

**Decision for v1:** **reject** with a clear control-plane error (`error_code: "rtmp_codec_unsupported"`, field
`outputs[i].video.codec`). The forced-reencode path is documented in GSTREAMER.md as a v2 option but is not auto-applied
in v1 to keep behaviour predictable.

**Rationale.** Generating an unparseable/uncombinable pipeline and failing at `gst_parse_launch` is worse on a headless
box than a precise 400 the encoder can surface to the operator.

---

## 6. rist-cpp wrapper: vendor as-is, but patch the OOB-failure teardown

**Decision.** Reuse the encoder's exact `external/rist-cpp` checkout (git submodule or copy) and its ExternalProject
block. **Patch** `RISTNetReceiver::sendOOBData` so a non-zero `rist_oob_write` return **logs and returns false**
instead of calling `destroyReceiver()`.

**Rationale.** As shipped, a single transient OOB telemetry write failure would tear down the entire receiver and
the live media path. Telemetry is best-effort; its failure must never nuke media. Also gate the first OOB send on an
established connection (a captured peer from `networkDataCallback`/`getActiveClients`) and null-check the peer, because
calling before the handshake completes returns an error. The "OOB currently not working in librist" comment in
RISTNet.h is stale for this build — the encoder already consumes these packets in MAIN/ADVANCED.

**Rejected:** relying on the unpatched wrapper (couples telemetry failure to media teardown); calling `rist_oob_write`
directly on a raw ctx (the wrapper does not cleanly expose it; patching the one method is smaller and localized).

### 6a. Telemetry fallback over the control plane (documented, not v1-default)

If OOB proves unreliable on the deployment box, the receiver can POST `link_quality`/`worst_case_rtt` as a tiny JSON
heartbeat to an encoder-side endpoint at the same 1 Hz, feeding the same code path `rist_oob_cb` uses. v1 keeps OOB as
primary; the HTTP fallback is a documented contingency, not built by default.

---

## 7. Headless: no FLTK, no NDI; lifecycle entirely driven by REST

**Decision.** The receiver has no GUI and no NDI dependency. `main` does `gst_init`, parses
`--control-port`/`--rist-port`/`--token`/`--help`, constructs `app_context`, wires control handlers to
receive+restream lifecycle, starts the control server on a background thread, then blocks on a SIGINT/SIGTERM-driven
wait. It is idle until `POST /start`.

**Rationale.** Target is virtualised/cloud servers. All control comes from the encoder. Dropping FLTK/NDI removes the
two heaviest external builds and platform deps.

---

## 8. Dependency strategy (no vcpkg in either repo for these libs)

**Decision.**
- **cpp-httplib:** vendor the single header into each repo's `external/httplib.h` (copy of the verified 0.40.0 file),
  pin the version, add `<repo>/external` to the relevant target include dirs, `#include "httplib.h"`. Plain HTTP needs
  only pthread (`Threads::Threads`); no OpenSSL define for v1.
- **nlohmann/json:** `find_package(nlohmann_json 3.2 REQUIRED)` against the system package; link
  `nlohmann_json::nlohmann_json` on the modules that (de)serialize. Do **not** vendor — the system package is
  authoritative.
- **rist-cpp:** unchanged ExternalProject, exposing IMPORTED `rist`/`ristnet`.
- **GStreamer:** `pkg_search_module(... IMPORTED_TARGET ...)`, `PkgConfig::gstreamer*`, no vendoring.

**Rationale.** Matches what is verified present on the box and the encoder's existing patterns; zero new build systems.

**Risk — vendored header drift.** Both repos carry a copy of httplib.h. Pin/version it (record `CPPHTTPLIB_VERSION
"0.40.0"`), keep the two copies byte-identical, and update them together.

---

## 9. Security / auth

**Decision.**
- Mandatory `Authorization: Bearer <token>` on **every** route, including `/status` and `/healthz`, enforced via
  `set_pre_routing_handler` with a constant-time compare; reject with 401 otherwise.
- Token delivered out-of-band (env/config, never committed). Redact the token and `key_or_streamid` in all logs and
  in `GET /status` output.
- Bind to a private/management interface, or `0.0.0.0` only behind a cloud security-group source-IP allowlist /
  WireGuard. Expose publicly only with TLS via `-DCPPHTTPLIB_OPENSSL_SUPPORT` (OpenSSL present).
- **Server-side validation before any `gst_parse_launch`:** URL scheme allowlist (`rtmp`/`rtmps`/`srt`/`rist` only).
  **Every** interpolated value is single-quoted in the launch string, so `is_pipeline_safe` bans only the
  quote-escape set (`'`, `"`, `\`, control chars) — deliberately *not* `&`/`?`/`=`, which occur in valid SRT/RIST
  query URLs. Because the RIST `ristsink address=` is a bare token, `validate_config` additionally requires the
  `srt`/`rist` authority to parse and the host to be a clean token (`[A-Za-z0-9.:_\-\[\]]`), and the RIST port to be
  even (RTCP uses `port+1`). Clamp `bitrate`/`width`/`height`/`port`/buffers to bounds; range-check codec/encoder
  enums. (This refinement — quote-everything + host-token + even-port — closed an `address=` injection gap found in
  adversarial review.)
- Set read/write/keep-alive timeouts and `set_payload_max_length` so one stuck or malicious client cannot exhaust
  threads; treat as single-controller and reject the second concurrent `/start` with 409.

**Rationale.** `POST /start` can stream anywhere and `POST /stop` can DoS the broadcast; the body carries RTMP keys
/ SRT streamids and the header carries the bearer token. Pipeline-string injection via `url`/`key_or_streamid` is the
top risk. These mitigations are all library primitives or cheap string checks.

**Rejected:** unauthenticated `/status` or `/healthz` (information disclosure / liveness probing of a control daemon);
trusting the client to sanitize URLs.

---

## 10. Repo layout

**Decision.** Mirror the encoder's modular layout, minus FLTK/NDI:
`source/lib` (shared types + JSON conversion), `source/receive` (RISTNetReceiver wrapper + OOB telemetry),
`source/restream` (GStreamer pipeline manager — the analogue of `encode/`), `source/control` (httplib REST server),
`source/main.cpp`. CMake mirrors the encoder: `cmake/prelude.cmake`, `cmake/variables.cmake`,
`cmake/ExternalBuilds.cmake` (rist-cpp only). See IMPL_PLAN.md for the full tree.

**Rationale.** Lowest cognitive load for engineers moving between the two repos; reuses the encoder's proven CMake
patterns and teardown discipline.

---

## 11. Bug fixes carried over

- **Listener URL `&` bug:** the original ndi-rist-server emitted `bandwidth={}buffer-min=` with a missing `&`. The new
  `build_listener_url` emits `bandwidth={}&buffer-min=...`.
- **Profile:** MAIN → ADVANCED (see §3).
- **`profile=` URL param:** this librist build rejects an unknown `profile` URL parameter and fails the whole listener;
  the listener URL carries only `timing-mode=2`, and the ADVANCED profile is set via `mProfile`.
- **OOB teardown:** patch `sendOOBData` (see §6).
- **Receiver teardown order:** `destroyReceiver()` is called *before* clearing callbacks (and without a prior
  `closeAllClientConnections()`), so the librist stats thread cannot race peer destruction via `sendOOBData`.
- **`ristsink address=` injection / even port / secret redaction:** see §9 — found and fixed in adversarial review.

---

## 12. Open questions deferred (not blocking v1)

1. Whether `worst_case_rtt` should be `receiver_flow.rtt` (avg over live peers) or `max(peers[].rtt)`. v1 uses
   `receiver_flow.rtt` with the max-over-peers refinement noted in GSTREAMER/IMPL plans.
2. Whether the encoder should auto-derive the receiver RIST listener port from `output_cfg`. v1 keeps control-host and
   RIST-host independent in the UI but recommends deriving.
3. Whether TLS is mandatory for the deployment topology. v1 ships plain HTTP + token; TLS is a compile flag for public
   hops.

---

# Transport profile decisions (2026-07-18)

## 13. Fan-out mechanism: N independent pipelines over an in-process SPMC ring

**Choice.** One self-contained GStreamer pipeline per output, each fed from its own cursor into a single
in-process single-producer/multi-consumer byte ring written by the RIST data callback. (Adopted from
TRANSPORT_PROFILE.md §3, product repo — full analysis there.)

**Rationale.** The requirement is output independence: a slow, rejecting, or flapping destination must not
disturb the others. Per-output pipelines make errors local *by construction* — a failed output is destroyed and
rebuilt, never surgically unlinked; the ring decouples every consumer from ingest (producer never blocks;
per-consumer drop-oldest at TS-packet boundaries with `dropped_bytes` accounting).

**Rejected.**
- *Single pipeline with `tee` + per-branch queues*: any branch error is pipeline-fatal by default; containment
  means pad-block/unlink/flush surgery on a live pipeline on every reconnect — the most bug-prone area of
  GStreamer programming. A full non-leaky queue stalls the tee (couples every output); `leaky=downstream` drops
  at unpredictable granularity with no per-consumer accounting.
- *Process per output*: the session container is already the isolation boundary that matters; a per-output
  process adds an in-container supervisor, IPC framing, and N× runtime footprint to isolate a customer from
  themselves. **Revisit trigger:** if production shows crash-class failures attributable to a specific sink
  element, promote that output type only to a child process behind the same consumer interface.

## 14. Reconnect policy: retry forever; the only terminal error is rtmp_codec_unsupported

**Choice.** Backoff 1 s → ×2 → 30 s cap, retrying indefinitely while the session runs; the ladder resets after a
run stable for 30 s. Terminal per-output state only for `rtmp_codec_unsupported` (a non-H.264 ES cannot enter
FLV; cannot self-heal).

**Rationale.** A live event must ride out a platform's 5-minute ingest outage without operator action. Many RTMP
ingests close the TCP connection on a bad stream key — indistinguishable from a transient reset at the sink's
error surface — so auth-failure classification is unreliable; misclassification either hammers a platform
forever or kills a healthy output during a platform blip. Advisory thresholds ("check your stream key") belong
in the panel/agent, driven by `reconnects` + `last_error`.

**Rejected.** The earlier "5 consecutive auth failures ⇒ terminal" rule (built on signals the sink cannot
actually distinguish). Backlog: catalogue real `rtmp2sink` error surfaces per platform during integration
testing before considering terminal classification.

**Observed.** Live test 2026-07-18: with no media flowing, SRS closes the idle RTMP connection repeatedly; the
retry ladder rode through it and the output recovered the moment media arrived — exactly the behaviour the
policy was chosen for. Kill/restart of SRS mid-stream: rtmp output cycled reconnecting→running while the SRT
output and recording ran undisturbed.

## 15. Egress validation: pin the vetted IP; rtmps connects by hostname

**Choice.** `/start` resolves every output destination, rejects loopback/link-local (incl. metadata)/RFC1918/
ULA/CGNAT/multicast and `--egress-deny` CIDRs (any forbidden record rejects the whole name), then **pins** the
vetted IP: rtmp/srt/rist pipelines connect to the pinned IP and never re-resolve — a post-validation DNS rebind
has nothing to attack. `rtmps` is the exception: it connects by **hostname**, because TLS certificate validation
against the real hostname is itself the rebinding defence for TLS destinations (an attacker's private endpoint
cannot present a valid public-CA cert for the platform host), and SNI/verification break on a bare IP.
`forbidden_destination` errors name the output id, never the resolved IP (no topology leak). Self-host opt-out
`--egress-allow-private` admits RFC1918/ULA only.

**Rejected.** Validating without pinning (loses to rebinding); connecting rtmps to the pinned IP with manual SNI
override (fights the TLS stack, breaks cert validation semantics); treating the tcUrl hostname as load-bearing
for plain rtmp (verified against SRS: publishing with an IP tcUrl works; platform ingests to be confirmed in the
integration rig — if one rejects IP tcUrl, revisit with a resolver shim rather than dropping the pin).

## 16. Session teardown order: producer first

**Choice.** Construction: ring → recorder → outputs → RIST listener last (data flows only once every consumer
exists). Teardown: RIST first (`destroyReceiver` joins librist workers, so the producer can never touch a dead
ring), then ring close (wakes blocked consumers), then outputs/recorder, then the ring.

**Rationale.** TRANSPORT_PROFILE §3.6's sketch ("consumers, then ring, then RIST") leaves a live producer
writing into a ring being destroyed; reversing to producer-first is the memory-safe order and costs nothing at
/stop time (the session is ending anyway).

## 17. Listener bind fallback

**Choice.** The default listener is dual-stack `rist://@[::]`; if that bind fails (IPv6-less container/VPS), the
receiver retries once on `rist://@0.0.0.0` and logs the fallback.

**Rationale.** v6-less hosts are common in container fleets; failing the whole session over an address-family
gap is operator-hostile. **Rejected:** a CLI flag for address family (one more knob for something detectable).

## 18. Destination resolution prefers IPv4 when the name has an A record

**Choice.** `default_resolver()` stable-partitions its result so every IPv4 literal precedes every IPv6 one
(`order_addresses_prefer_ipv4`), leaving all records in place, in `getaddrinfo` order within each family, for
egress vetting. Because §15 pins `ips.front()` and the pipeline never re-resolves, the front of that list is the
connect family for the output's lifetime.

**Rationale.** glibc's RFC 6724 sort is not a statement about reachability: on a host or container with a
routable-looking IPv6 address it can return AAAA first even when there is no IPv6 default route (docker bridges,
v6-enabled nodes without upstream v6). `rtmp2sink` does not do happy-eyeballs: it takes the first address it is
handed. A dual-stack name on a single-stack box then fails as "cannot connect" against a destination that is
perfectly reachable over IPv4 — which is what a pinned `--add-host a.rtmp.youtube.com:<ip>` was papering over.
Preferring A records is the smallest change that removes the pin: no new element, no second connect path, and an
AAAA-only destination still resolves and pins an IPv6 address. Every record is still vetted, so the
"any private record rejects the name" rebinding rule (§15) is untouched.

**Rejected.** `AI_ADDRCONFIG` (silently drops AAAA records and only reflects the *local* address config, which
is exactly the thing that is wrong in this failure); and a happy-eyeballs connect loop in the sink path (more
moving parts than the bug). See §20 for the image-level `/etc/gai.conf` layer, which covers the paths that dial
by name (rtmps) rather than by pin.

**Pinning is per attempt, not per session.** The pin is what makes a single `getaddrinfo` answer safe to use, not
a promise that the answer stays valid. `output::worker` re-resolves and re-vets the name before every reconnect,
so an address a CDN retires costs one backoff interval instead of the rest of the session; when the fresh answer
is refused by the egress policy the previous pin is kept and the attempt fails visibly. The vetted list is never
reused across attempts, which is what keeps §15's rebinding rule true per attempt rather than merely at `/start`.

## 19. The decode branch pins the parser's output to the decoder's sink caps

**Choice.** `decoder_branch_caps()` reads the chosen decoder's sink template from the registry, keeps the fields
it fixes to a single value, and `decoder_template()` puts them on a caps filter between the source parser and the
decoder: `av1parse ! video/x-av1,profile=main,alignment=frame ! vaav1dec` for the hardware path,
`av1parse ! video/x-av1,stream-format=obu-stream,alignment=tu ! av1dec` for the software path, and
`h264parse ! video/x-h264,alignment=au ! vah264dec` for H.264. Fields the element lists or leaves as ranges
(`profile` on `vah264dec`, `width`) are not pinned. The parser's caps event, and a refused video pad on the
demuxer, are inspected against the same template; when they cannot intersect, the attempt is retired with the
field that was refused (`profile=high, the decoder accepts profile=main`).

**Rationale.** `av1parse` accepts `alignment={obu,tu,frame}` on its src pad and produces `alignment=tu` when
nothing constrains it — the software decoder's layout — while `vaav1dec` takes `alignment=frame` and nothing
else. Frame alignment therefore existed on the branch only if negotiation happened to ask for it, and the wrong
outcome was a hardware decoder fed a stream it refuses: `not-negotiated (-4)` from `av1parse`, the pipeline parked
in `ASYNC`, an empty frame ring, and an output that never sends a byte. Reading the caps from the element rather
than writing them in the receiver keeps the two in step when a plugin changes what it declares, and makes the
refusal name a field instead of a flow error. Decoding the same main-profile stream TU-aligned fails and
frame-aligned succeeds, which is the whole of the bug.

**Rejected.** `decodebin`/`decodebin3` (the requirement is declared-codec branches and a named hardware decoder,
not discovery). A hardcoded per-codec caps table in the receiver (drifts silently from the installed plugin).
`av1parse`'s own default layout plus waiting for `not-negotiated` to be reported by the bus: the failure then
costs the no-frame window and names no field, and on a session whose only output is a transcode tier the whole
output is down for those seconds.

## 20. The image ranks IPv4 first too, because not every caller dials a pin

**Choice.** The runtime stage ships `/etc/gai.conf` with
`precedence ::ffff:0:0/96 100` as a normal image layer, alongside §18's A-record pin. The pin covers the rtmp
path (which connects to the vetted literal); the policy covers every caller that dials a NAME inside this image,
which is the rtmps path (hostname kept so TLS validates against the platform, not an address) and anything else
that ends up in `getaddrinfo`.

**Rationale.** Measured on this image (`debian:sid`, glibc in the container):

- container on the default bridge (only `::1` on `lo`): `getaddrinfo(AF_UNSPEC)` already returns all A records
  before the AAAA ones with OR without the file. Rule 3 ("avoid unusable destinations") has already demoted the
  family, so the recipe is inert here — which is why measuring it on a single-stack container makes it look like
  a no-op.
- container on an IPv6 network with a GUA (`2001:db8:77::/64`): WITHOUT the file the answer is
  `v6 v6 v6 v6 v4 v4 v4 v4` — the production failure, and one `--add-host` away from the usual workaround. WITH
  the file it is `v4 v4 v4 v4 v6 v6 v6 v6`.

So the earlier claim that "glibc's rule 5 is evaluated before precedence, the recipe is a no-op" holds only on a
host where IPv6 is unusable anyway; on the host shape that actually breaks (a v6 address present, no v6 path out)
the file is exactly what reorders the answer. Both layers stay: the pin is what makes the vetted list
authoritative, and the policy is what keeps a name-dialled connection on the same family. Neither depends on a
specific address.

**Rejected.** Writing `/etc/gai.conf` at runtime from the entrypoint (the layer is read-only, and a run-time
mutation would be invisible to `docker inspect` and to the next image build). `--add-host a.rtmp.youtube.com:<ip>`
at container start: pins one A record of a rotating set, and the pin outlives every reason it was chosen.
`AI_ADDRCONFIG` in the resolver (§18).

## 21. Transcode rate comes from the measured link, not from destination metadata

**Choice.** `derive_transcode_bitrate_kbps()` returns `min(90% of the measured ingest rate, 24000 kbps)`, with a
1000 kbps floor that yields when the link itself measures below it, and hysteresis (≥500 kbps AND ≥10%) before a
running encoder is re-targeted. `outputs[].transcode.bitrate_kbps` is used only until a measurement exists. The
measurement is payload bytes arriving over RIST, sampled once a second by a controller thread in `main`; the
output re-derives and writes `bitrate` on the live `venc` when the change is material.

**Rationale.** The portal derives the transcode rate from the destination row (codec, resolution, frame rate) and
emits ~29860 kbps for a 1440p h265 destination on a ~20 Mbit cellular uplink: a number four times what the path
has ever carried, produced without any knowledge of the link. The receiver is the only place in the chain that
sees the rate the link actually delivers, and a transcode target above the rate the same content is arriving at
cannot be justified by anything the receiver knows. Deriving it there keeps the value honest without a new wire
field, a portal round-trip, or a second control channel; the portal value survives as the fallback for the first
second and for a silent window, so nothing regresses before the first sample.

**Rejected.** Adding a `measured_kbps` field to the wire contract (the encoder does not report one either — it
left `measured_budget_kbps` empty on purpose — so the field would be filled by the one end that has no
measurement). Capping the portal value instead of replacing it: the portal's figure is not an upper bound, so a
cap leaves a 29860 target in place on every link that measures lower. A per-frame ABR loop on the transcode
output (the encoder is CBR and the measurement is a 1 s window; re-targeting on a 10% band is the same control
at a rate the VAAPI rate control can follow).

## 22. A connect attempt opens at a bootstrap rate and is not judged by the mid-stream stall window

**Choice.** An attempt whose destination has not confirmed a publish runs the encoder at
`derive_transcode_bootstrap_kbps()`: the declared `bitrate_kbps` when the link has no measurement yet, otherwise
`min(declared bitrate or 2000 kbps, the measured target)`. Publish is confirmed when a second buffer reaches the
destination sink's sink pad — the first one is held for the RTMP handshake, chunk-size and publish exchange, so a
second arrival means that exchange returned and the server took media. Confirmation applies the measured target
(§21, unchanged) and hands the transit buffer over to the 5 s stall window; before confirmation a 20 s connect
window bounds the attempt instead.

**Rationale.** `rtmp2sink` holds the first FLV tag for the length of the handshake and publish exchange (6-7 s
against a local sink). A rebuild that opened at the measured-link target filled the transit buffer inside the
5 s stall window, so the watchdog tore the output down before the header could land, and every subsequent
attempt did the same: a dropped publish never came back. The two failure modes are different and need different
budgets — a buffer held while the connect exchange is in flight is a connect in progress, and only a buffer held
after media has been accepted is a sink that stopped draining.

**Rejected.** Raising the single stall timeout to cover both cases: it would leave a genuinely wedged mid-stream
sink undetected for the connect window on every attempt, and it would not fix the fill rate that makes the window
unreachable in the first place. Lowering the steady-state rate instead of the connect rate: measured-link
tracking is the reason §21 exists. Dropping the bootstrap and relying on the connect window alone: the buffer
still fills, so the first publish after a drop lands only if the handshake completes before the buffer is full.

---

## 23. Publish bytes are measured at the destination sink pad, not at the appsrc

**Choice.** `outputs[].bytes_published_total` in `GET /stats` is the sum of buffer sizes seen by a probe on the
destination element's sink pad (`rtmp2sink`/`srtsink`/`ristsink`), and `frames_published_total` the count of those
buffers. `bytes_sent` is serialised from the same value as a deprecated alias. The `rist` block carries both
`*_window` (the last completed ~1 s window) and `*_total` (cumulative since the session's listener started).

**Rationale.** The previous counter summed bytes pushed into the video/audio appsrc, which on a transcode output
are raw decoded frames: a 30 s AV1→H.264 run reported 328,538,552 bytes against 18,226,344 on the container's
eth0 and a 17,877,749-byte recording. Sink-pad bytes are the muxed protocol payload, the closest point in the
process to the wire, and they track the destination's own counter to ~1% (`receiver_e2e_guard`: 475457 against
470601 received). librist's flow counters are per-interval deltas, so a single reading is neither a window nor a
total; exposing only one number forced every consumer to guess, and the node agent guessed wrong.

**Rejected.** Reading `rtmp2sink`'s internal written-bytes counter: not exposed as a property. Counting at the
muxer's src pad: identical for RTMP but skips any byte the sink itself adds or drops, and is upstream of the
protocol exchange. Reporting only a cumulative RIST figure: the OOB ABR signal and the quality ratio are
window-scoped, so both shapes are needed.

---

## 24. Trunk ingest: connect mode, and the relay as a mode of this binary

**Choice.** `ingest.connect_url` (CLI `--connect-url`, env `OBR_TRUNK_URL`) makes the receiver **dial** a RIST
peer instead of binding a listener, and `--relay-in`/`--relay-out` make the same binary a packet-pump relay that
binds both legs. A connect-mode ingest is mutually exclusive with a non-default listen URL and with an explicit
`--rist-port`; `validate_ingest` refuses the combination rather than half-applying it.

**Rationale.** A BYON venue and a hosted node are each behind NAT, so neither can dial the other; the venue's
media has to cross a relay that both sides can reach. The relay's **out** leg is a bound (`@`) sender and the
node's receiver dials it, which is the one shape that needs no signalling and no endpoint exchange: a listening
sender learns its peer from the first inbound packet, so the relay never needs to know the node's address. The
relay is part of the receiver image rather than a second container because it shares the pinning, the librist
build and the entrypoint contract, and because a second image is a second thing to sign, ship and version-skew.

**Verified on this box (librist 0.2.20), three hops (ristsender → relay → connect-mode receiver):**

- `timing-mode=0` (SOURCE) holds on the three-hop chain — no ARRIVAL assertion, no SIGABRT, and no reordering.
  It is re-measured, not inherited from the two-hop finding (§ the comment at `lib.cpp:513`).
- SRP: the **connecting** peer authenticates with URL parameters `username=`/`password=` (librist's
  `RIST_URL_PARAM_SRP_USERNAME`/`_PASSWORD`); the `ristsrppasswd` **verifier file** belongs to the listening
  sender. Reading that file in connect mode is the wrong mechanism and does not authenticate.
- The verifier file's 5th field is the credential's hash version (0 = librist's pre-0.2.16 combined hash,
  1 = the RFC 5054-correct hash), and the 4th field is the constant line-format marker `3`. Serving the wrong
  line fails the handshake outright (`[EAP-SRP] Authentication failed`), so the lookup serves the version the
  peer's handshake uses and reports it back (librist derives `eapversion3` from it).
- `rist_parse_address2(url, NULL)` is the only correct way to seed a `rist_peer_config`: a zero-initialised
  struct is **not** the defaults (it means `bufmin=0`/`bufmax=0` and `rttmin=rttmax=3`, i.e. recovery effectively
  off). Measured: with zeroed configs the relay accepted the venue's RIST session and delivered zero payload;
  with library defaults the same chain delivered every packet.

**Harness.** `test/harness/relay_trunk_e2e.sh` feeds numbered 188-byte packets through ristsender → relay →
`connect_ingest_probe` (the shipped `rist_receive` in connect mode) and asserts that, after the handshake, the
sequence set is contiguous: 600 sent, 600 relayed, 600 received, zero gaps, zero duplicates. It also runs a
wrong-password control and requires zero bytes and an `Authentication failed`, so a broken auth path cannot pass.

**Rejected.** Making the node's receiver the listener (impossible behind NAT, and it was the original bug this
work exists to fix). Restamping sequence numbers in the relay: hides venue loss from the far end and makes the
receiver's own loss accounting meaningless. A separate `rist2rist`-based sidecar container: an extra image, an
extra process to supervise, and no shared config contract.

---

## 25. HLS outputs: the only HEVC path to a platform, segmented over HTTPS PUT

**Choice.** `outputs[].type = "hls"` (schema_version 6, `output_proto::hls` = 4) is a distinct destination type,
not a new codec. The output's pipeline ends in `splitmuxsink muxer=mpegtsmux` writing 2 s `%05d.ts` fragments into
a per-output spool directory, and `fanout/hls_uploader` drains that directory with one HTTPS `PUT` per segment to
`url + &file=<segment>`. Copy mode carries **both** H.264 and H.265; transcode targets h264/h265 only.

**Rationale.** YouTube's RTMP/RTMPS ingest accepts H.264 only, and its only live HEVC path is HLS ingest —
segmented MPEG-TS pushed by HTTP PUT to `a.upload.youtube.com/http_upload_hls?…&file=<name>` (Google's
ingestion-protocol comparison; the ingest-limits reference records it). So "H.265 to YouTube" is this destination,
and the copy tier is the point: an ingest that already carries HEVC reaches the destination **without a re-encode**,
which is the whole cost argument for the tier. The type is appended (4) because the enum's integer order is the
wire contract, and `schema_version` moves to 6 so a v5 receiver refuses the body rather than failing the output at
build time. Segmentation is `splitmuxsink` rather than a second mux plus `splitfilesrc` shaping: it is one element
that cuts on keyframes, names the fragments and owns the muxer, and its muxer's audio pad is reachable as the
segmenter's own `audio_%u` request pad — so the existing AAC branch attaches unchanged.

**Costs, accepted.** Latency: a segment is only publishable once the segmenter has started the next one, so the
destination is at least one segment (2 s) plus the upload behind live — worse than RTMP, and invisible to the
encoder, which still sees a `/start` it has always sent. The spool is **ephemeral**:
`<temp_directory_path>/obr-hls/<output id>`, emptied when an attempt is built and removed with it, so a segment is
never published as current media after a reconnect. The uploader is the publish truth for this type (no sink pad
exists): `bytes_published`/`frames_published` count accepted segments, and the first 2xx is what retires the
connect window.

**Verified on this box.** The ts-copy template run against real H.264-in-TS and H.265-in-TS sources writes
2 s MPEG-TS fragments carrying video + AAC, H.265 included and with no re-encode; `hls_uploader_test` drives the
publisher against a real `httplib::Server` and asserts ordered PUTs, the `file=` form, delete-on-2xx and
retry-on-5xx. **Not verified:** a real YouTube ingest end-to-end (it needs a live broadcast and its ingest URL —
a separate proof, recorded in the proof registry).

**Rejected.** Re-encoding to H.264 for YouTube (loses the H.265 path entirely and costs a GPU encode per
destination). A second mux plus `filesink` and a file-watching cutter: more elements, the same result, and no
keyframe alignment guarantee. Treating a 4xx from the ingest as terminal: the receiver's only terminal class stays
`rtmp_codec_unsupported`; an ingest URL is fixed by re-posting `/start`, and the watchdogs end a hopeless attempt
in the meantime. Putting the config's userinfo into the URL: the ingest's own auth lives in the query and is
carried verbatim, so credentials in the userinfo are refused at `/start`.
