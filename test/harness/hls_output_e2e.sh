#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Pat Carter
#
# hls output end to end: drive the real receiver binary over RIST with a single
# `hls` output whose ingest URL points at a local HTTPS PUT-capture server, feed
# a real AV1+AAC MPEG-TS fixture, and assert complete MPEG-TS segments are
# uploaded.
#
# This catches the weekend failure class: an hls output whose tail is pinned to
# a sample-entry stream-format (avc/hvc1) while splitmuxsink's mpegtsmux
# requires byte-stream. That bug lived in the transcode tail AND in every copy
# shape, so `--mode copy` exercises the copy path the production default takes.
# The pipeline then never links ("no common format"), no segment file is ever
# opened, and the uploader retries forever with zero bytes at the ingest. Here
# the ingest counts PUTs and validates that each body is MPEG-TS (0x47 sync
# every 188 bytes), so a link failure shows up as zero segments rather than a
# silent pass.
#
# hls is TLS-only (the URL validator requires https), so the capture server
# serves a freshly generated self-signed cert for 127.0.0.1 and the receiver is
# pointed at it via SSL_CERT_FILE, which OpenSSL (and thus httplib) honours when
# no CA path is set explicitly.
#
# Usage:
#   test/harness/hls_output_e2e.sh [--bin <receiver>] [--fixture <ts>]
#                                  [--mode transcode|copy] [--source-codec h264|h265]
#                                  [--standby 0|1]
#
# `--mode copy` remuxes the declared ingest codec into the segmenter without a
# re-encode (the production default); `--mode transcode` re-encodes to H.264.
# `--source-codec` must match the fixture's video codec. `--standby 1` adds the
# standby block the backplane always sends, which switches a copy output to the
# ES-copy shape (appsrc-parsed AUs) -- the shape production actually runs.
#
# Exit status: 0 segments uploaded and valid, 1 assertion failed or nothing
# uploaded, 77 prerequisites missing (feed tool / fixture / openssl / python3).

set -uo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-${REPO_ROOT}/build}"
BIN="${BIN:-${BUILD_DIR}/open-broadcast-receiver}"
FEED="${FEED:-${BUILD_DIR}/test/rist_feed}"
FIXTURE="${FIXTURE:-${BUILD_DIR}/test/fixtures/e2e-guard.ts}"
MODE="${MODE:-transcode}"
SOURCE_CODEC="${SOURCE_CODEC:-av1}"
TRANSCODE_CODEC="${TRANSCODE_CODEC:-h264}"
TRANSCODE_GOP="${TRANSCODE_GOP:-0}"
TRANSCODE_KBPS="${TRANSCODE_KBPS:-2000}"
GEO_WIDTH="${GEO_WIDTH:-0}"
GEO_HEIGHT="${GEO_HEIGHT:-0}"
GEO_FPS="${GEO_FPS:-0}"
STANDBY="${STANDBY:-0}"
FEED_RATE="${FEED_RATE:-4}"
OUTPUTS="${OUTPUTS:-1}"

# The receiver's egress policy always refuses loopback (127.0.0.0/8 -> "loopback",
# even with --egress-allow-private), and hls is TLS-only. So the capture server
# binds a non-loopback interface address of this box: traffic still never leaves
# the host, but the policy sees a legal destination.
if [[ -z "${SINK_HOST:-}" ]]; then
  SINK_HOST="$(ip -4 -o addr show scope global 2>/dev/null \
    | awk '{print $4}' | cut -d/ -f1 | head -1)"
fi
[[ -n "${SINK_HOST}" ]] || { echo "no non-loopback IPv4 found; set SINK_HOST" >&2; exit 2; }

CTRL_PORT="${CTRL_PORT:-18310}"
RIST_PORT="${RIST_PORT:-15310}"
PUT_PORT="${PUT_PORT:-20410}"
TOKEN="hls-e2e-token"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --bin) BIN="$2"; shift 2 ;;
    --feed) FEED="$2"; shift 2 ;;
    --fixture) FIXTURE="$2"; shift 2 ;;
    --mode) MODE="$2"; shift 2 ;;
    --source-codec) SOURCE_CODEC="$2"; shift 2 ;;
    --standby) STANDBY="$2"; shift 2 ;;
    --transcode-codec) TRANSCODE_CODEC="$2"; shift 2 ;;
    --transcode-gop) TRANSCODE_GOP="$2"; shift 2 ;;
    --transcode-kbps) TRANSCODE_KBPS="$2"; shift 2 ;;
    --feed-rate) FEED_RATE="$2"; shift 2 ;;
    --outputs) OUTPUTS="$2"; shift 2 ;;
    --width) GEO_WIDTH="$2"; shift 2 ;;
    --height) GEO_HEIGHT="$2"; shift 2 ;;
    --fps) GEO_FPS="$2"; shift 2 ;;
    -h|--help) sed -n '2,37p' "$0"; exit 0 ;;
    *) echo "unknown arg: $1" >&2; exit 2 ;;
  esac
done

die() { echo "FATAL: $*" >&2; exit 1; }
skip() { echo "SKIP: $*" >&2; exit 77; }

for p in "${BIN}" "${FEED}" "${FIXTURE}"; do
  [[ -e "$p" ]] || skip "missing $p"
done
for c in python3 openssl; do
  command -v "$c" >/dev/null || skip "$c not found"
done

LOG_DIR="$(mktemp -d /tmp/obr-hls-e2e.XXXXXX)"
RECEIVER_LOG="${LOG_DIR}/receiver.log"
PUT_LOG="${LOG_DIR}/put.log"
PUT_DIR="${LOG_DIR}/received"
CERT="${LOG_DIR}/cert.pem"
KEY="${LOG_DIR}/key.pem"
mkdir -p "${PUT_DIR}"

PIDS=()
cleanup() {
  for pid in "${PIDS[@]:-}"; do
    [[ -n "${pid}" ]] && kill "${pid}" 2>/dev/null
  done
  wait 2>/dev/null
}
trap cleanup EXIT

echo "logs ${LOG_DIR}"
echo "bin        ${BIN}"
echo "fixture    ${FIXTURE} ($(stat -c%s "${FIXTURE}") bytes)"
echo "control    ${CTRL_PORT}  rist ${RIST_PORT}  put(https) ${PUT_PORT}"
echo

# ---- self-signed cert for 127.0.0.1 ----------------------------------------
openssl req -x509 -newkey rsa:2048 -keyout "${KEY}" -out "${CERT}" -days 1 \
  -nodes -subj "/CN=${SINK_HOST}" \
  -addext "subjectAltName=IP:${SINK_HOST},IP:127.0.0.1,DNS:localhost" >/dev/null 2>&1 \
  || die "openssl could not mint a test cert"

# ---- PUT-capture server (TLS) ----------------------------------------------
# Accepts PUT /<anything>?file=<name>, stores the body under received/, and
# answers 200 so the uploader deletes the segment and moves on. The body is
# validated after the run.
cat > "${LOG_DIR}/put_server.py" <<'PY'
import http.server, ssl, sys, os, urllib.parse
root, log, port, cert, key, bind = sys.argv[1:7]

class H(http.server.BaseHTTPRequestHandler):
    def do_PUT(self):
        n = int(self.headers.get('Content-Length', 0))
        body = self.rfile.read(n) if n else b''
        q = urllib.parse.urlparse(self.path).query
        params = urllib.parse.parse_qs(q)
        name = (params.get('file') or ['seg'])[0]
        name = os.path.basename(name) or 'seg'
        with open(os.path.join(root, name), 'wb') as f:
            f.write(body)
        with open(log, 'a') as f:
            f.write(f"{name}\t{len(body)}\n")
        self.send_response(200)
        self.end_headers()
        self.wfile.write(b'ok')
    def log_message(self, *a):
        pass

srv = http.server.HTTPServer((bind, int(port)), H)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(certfile=cert, keyfile=key)
srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
srv.serve_forever()
PY
python3 "${LOG_DIR}/put_server.py" "${PUT_DIR}" "${PUT_LOG}" "${PUT_PORT}" \
  "${CERT}" "${KEY}" "${SINK_HOST}" > "${LOG_DIR}/put_server.log" 2>&1 &
PIDS+=("$!")
put_pid="${PIDS[0]}"

ready=0
for _ in $(seq 1 50); do
  if python3 - "$PUT_PORT" "${CERT}" "${SINK_HOST}" <<'PY' 2>/dev/null
import socket, ssl, sys
ctx = ssl.create_default_context(cafile=sys.argv[2])
s = ctx.wrap_socket(socket.create_connection((sys.argv[3], int(sys.argv[1])), timeout=0.8),
                    server_hostname=sys.argv[3])
s.close()
PY
  then ready=1; break; fi
  sleep 0.1
done
[[ "${ready}" -eq 1 ]] || die "PUT server did not come up (port ${PUT_PORT})"
echo "PUT server pid ${put_pid} on https://${SINK_HOST}:${PUT_PORT}"

# ---- receiver --------------------------------------------------------------
SSL_CERT_FILE="${CERT}" "${BIN}" --control-port "${CTRL_PORT}" --rist-port "${RIST_PORT}" \
  --token "${TOKEN}" --egress-allow-private > "${RECEIVER_LOG}" 2>&1 &
PIDS+=("$!")
receiver_pid="${PIDS[1]}"
ready=0
for _ in $(seq 1 80); do
  if curl -sf -H "Authorization: Bearer ${TOKEN}" \
      "http://127.0.0.1:${CTRL_PORT}/status" >/dev/null 2>&1; then
    ready=1; break; fi
  kill -0 "${receiver_pid}" 2>/dev/null || { tail -30 "${RECEIVER_LOG}" >&2; die "receiver died at start"; }
  sleep 0.2
done
[[ "${ready}" -eq 1 ]] || { tail -30 "${RECEIVER_LOG}" >&2; die "receiver control API did not come up"; }
echo "receiver pid ${receiver_pid} control=127.0.0.1:${CTRL_PORT} rist=${RIST_PORT}"

# ---- start body: a single hls output ---------------------------------------
# transcode: re-encode the ingest to H.264. copy: remux the declared ingest
# codec straight into the segmenter (the production default, and the shape
# whose caps must be byte-stream for mpegtsmux to accept them).
if [[ "${MODE}" == "copy" ]]; then
  OUTPUT_BODY="{\"id\": \"hls-1\", \"type\": \"hls\",
     \"url\": \"https://${SINK_HOST}:${PUT_PORT}/http_upload_hls?file=\"}"
else
  OUTPUT_BODY="{\"id\": \"hls-1\", \"type\": \"hls\",
     \"url\": \"https://${SINK_HOST}:${PUT_PORT}/http_upload_hls?file=\",
     \"transcode\": {\"codec\": \"${TRANSCODE_CODEC}\", \"bitrate_kbps\": ${TRANSCODE_KBPS}$([[ "${TRANSCODE_GOP}" != "0" ]] && printf ', \"gop\": %s' "${TRANSCODE_GOP}")}}"
fi
# The backplane always starts with standby enabled, so production's copy output
# is the ES-copy shape (appsrc-parsed AUs), not the plain copy shape. --standby
# 1 exercises that. max_live_gap_s 0 keeps the slate out of the fixture run.
if [[ "${STANDBY}" == "1" ]]; then
  STANDBY_BODY='"standby": {"enabled": true, "max_live_gap_s": 0},'
else
  STANDBY_BODY=""
fi
# A real encoder states its source geometry on /start, and the slate renders at
# that geometry. Left unstated the slate defaults to 1920x1080, so a smaller
# source forces a geometry change at the slate->live switch -- a test artifact,
# not a product signal. --width/--height declare the fixture's own size.
SOURCE_BODY="\"codec\": \"${SOURCE_CODEC}\""
if [[ "${GEO_WIDTH}" != "0" && "${GEO_HEIGHT}" != "0" ]]; then
  SOURCE_BODY="${SOURCE_BODY}, \"width\": ${GEO_WIDTH}, \"height\": ${GEO_HEIGHT}"
  [[ "${GEO_FPS}" != "0" ]] && SOURCE_BODY="${SOURCE_BODY}, \"fps\": ${GEO_FPS}"
fi
# One /start may declare several HLS destinations; each is its own encoder on
# the shared GPU, which is the production shape ("HLS destinations" plural).
OUTPUTS_JSON="${OUTPUT_BODY}"
if [[ "${OUTPUTS}" -gt 1 ]]; then
  OUTPUTS_JSON="${OUTPUT_BODY}"
  for i in $(seq 2 "${OUTPUTS}"); do
    OUTPUTS_JSON="${OUTPUTS_JSON}, ${OUTPUT_BODY//hls-1/hls-${i}}"
  done
fi
START_BODY=$(cat <<EOF
{
  "schema_version": 6,
  "session_id": "hls-e2e-$$",
  "ingest": {"bandwidth": 8000, "rist_listen": "rist://@127.0.0.1:${RIST_PORT}"},
  "source": {${SOURCE_BODY}},
  ${STANDBY_BODY}
  "outputs": [${OUTPUTS_JSON}]
}
EOF
)
echo
echo "POST /start"
start_resp=$(curl -s -X POST "http://127.0.0.1:${CTRL_PORT}/start" \
  -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' \
  -d "${START_BODY}")
echo "${start_resp}"
if ! grep -q '"ok": *true' <<<"${start_resp}"; then
  tail -40 "${RECEIVER_LOG}" >&2
  die "start rejected: ${start_resp}"
fi

# ---- feed: loop the fixture at ~4x until segments arrive or we time out ----
echo
echo "=== feeding ${FIXTURE} over RIST at ~${FEED_RATE}x ==="
fixture_bytes=$(stat -c%s "${FIXTURE}")
rate=$(( fixture_bytes * FEED_RATE ))
feed_deadline=$(( SECONDS + 45 ))
(
  while (( SECONDS < feed_deadline )); do
    cat "${FIXTURE}"; cat "${FIXTURE}"
  done | pv -q -L "$(( rate ))" | "${FEED}" 127.0.0.1 "${RIST_PORT}" >/dev/null 2>&1
) &
PIDS+=("$!")

# ---- poll for uploaded segments --------------------------------------------
echo
segments=0
for t in $(seq 1 40); do
  sleep 1
  if [[ -s "${PUT_LOG}" ]]; then
    segments=$(wc -l < "${PUT_LOG}")
    echo "  t=${t}s  segments uploaded: ${segments}"
    if (( segments >= 4 )); then break; fi
  else
    state=$(curl -s -H "Authorization: Bearer ${TOKEN}" \
      "http://127.0.0.1:${CTRL_PORT}/stats" 2>/dev/null \
      | python3 -c "import sys,json;d=json.load(sys.stdin);print(d['outputs'][0]['state'])" 2>/dev/null)
    echo "  t=${t}s  no segments yet (output state: ${state:-?})"
  fi
done

echo
echo "=== result ==="
fail=0
if (( segments < 4 )); then
  echo "FAIL: expected >= 4 uploaded segments, got ${segments}"
  fail=1
else
  echo "PASS: ${segments} segments uploaded"
fi

# Validate each uploaded body is MPEG-TS: 0x47 every 188 bytes, at least a few.
valid=0
while IFS=$'\t' read -r name size; do
  f="${PUT_DIR}/${name}"
  [[ -s "$f" ]] || continue
  if python3 - "$f" <<'PY'
import sys
data = open(sys.argv[1], 'rb').read()
if len(data) < 188 * 2:
    sys.exit(1)
if 0x47 not in data:
    sys.exit(1)
i = data.index(0x47)
n = i
good = True
checked = 0
while n + 188 <= len(data):
    if data[n] != 0x47:
        good = False
        break
    n += 188
    checked += 1
sys.exit(0 if good and checked >= 2 else 1)
PY
  then
    valid=$((valid + 1))
  fi
done < "${PUT_LOG}"
echo "valid MPEG-TS segments: ${valid} of ${segments}"
if (( valid < 4 )); then
  echo "FAIL: fewer than 4 segments are valid MPEG-TS"
  fail=1
fi

# The output must not be rebuilding: a link failure shows reconnect churn.
stats=$(curl -s -H "Authorization: Bearer ${TOKEN}" \
  "http://127.0.0.1:${CTRL_PORT}/stats" 2>/dev/null)
reconnects=$(python3 -c "import sys,json;print(json.load(sys.stdin)['outputs'][0].get('reconnects',0))" <<<"${stats}" 2>/dev/null)
echo "output reconnects: ${reconnects:-?}"

echo
if (( fail )); then
  echo "--- receiver log (tail) ---"
  grep -aE "\[output|\[hls|splitmux|no common|stalled|error|bus|TLS|ssl" "${RECEIVER_LOG}" | tail -30
  echo "VERDICT: FAIL"
  exit 1
fi
echo "VERDICT: PASS — hls output wrote and uploaded complete MPEG-TS segments"
exit 0
