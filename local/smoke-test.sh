#!/usr/bin/env bash
#
# End-to-end smoke test for the local tooling.
#
# Starts the bench server, replays a few samples through the simulator,
# exercises the OTA endpoints including a range download, then shuts
# everything down. No MongoDB, no npm install, no hardware.
#
# Run this first after cloning. If it passes, the tooling works and any
# remaining problem is in the backend config or the device itself.
#
#   ./smoke-test.sh
#
set -uo pipefail

cd "$(dirname "$0")"

PORT="${PORT:-5099}"
BASE="http://127.0.0.1:${PORT}"
LOG="$(mktemp)"
FW="$(mktemp)"
FIFO="$(mktemp -u)"
FAILURES=0

pass() { printf '  ok    %s\n' "$1"; }
fail() { printf '  FAIL  %s\n' "$1"; FAILURES=$((FAILURES + 1)); }

cleanup() {
  [[ -n "${SRV_PID:-}" ]] && kill "$SRV_PID" 2>/dev/null
  wait "${SRV_PID:-}" 2>/dev/null
  rm -f "$LOG" "$FW" "$FIFO"
}
trap cleanup EXIT

echo "=== DTMS local tooling smoke test ==="
echo

# A fake firmware image: 70 KB of deterministic bytes, so the OTA path
# spans three 32 KB range blocks including a short final one.
node -e '
  const fs = require("fs");
  const n = 70000;
  const b = Buffer.alloc(n);
  for (let i = 0; i < n; i++) b[i] = (i * 31 + 7) & 0xff;
  fs.writeFileSync(process.argv[1], b);
' "$FW"
FW_SHA=$(node -e '
  const c = require("crypto"), fs = require("fs");
  process.stdout.write(c.createHash("sha256").update(fs.readFileSync(process.argv[1])).digest("hex"));
' "$FW")
echo "test image: 70000 bytes, sha256 ${FW_SHA:0:16}..."
echo

# --- start the bench server, feeding it an idle stdin so its prompt does
# --- not consume the terminal
mkfifo "$FIFO"
node bench-server.mjs --port "$PORT" --firmware "$FW" --firmware-version 3.0.1 --block-log \
  >"$LOG" 2>&1 <"$FIFO" &
SRV_PID=$!
exec 9>"$FIFO"

for _ in $(seq 1 40); do
  curl -fsS "${BASE}/health" >/dev/null 2>&1 && break
  sleep 0.25
done

echo "--- bench server ---"
if curl -fsS "${BASE}/health" | grep -q '"ok":true'; then
  pass "health endpoint responds"
else
  fail "health endpoint did not respond"
  cat "$LOG"
  exit 1
fi

# --- auth ---
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST "${BASE}/api/data" \
  -H 'Content-Type: application/json' -d '{"device_id":"X"}')
[[ "$code" == "401" ]] && pass "rejects a missing api_key (401)" || fail "expected 401, got $code"

code=$(curl -s -o /dev/null -w '%{http_code}' -X POST "${BASE}/api/data?api_key=wrong" \
  -H 'Content-Type: application/json' -d '{"device_id":"X"}')
[[ "$code" == "401" ]] && pass "rejects a wrong api_key (401)" || fail "expected 401, got $code"

# --- telemetry ---
echo
echo "--- simulator ---"
SIM_OUT=$(node simulate-dtms.mjs --server "$BASE" --count 3 --interval 100 --quiet 2>&1)
if grep -q '3 posts, 3 accepted, 0 failed' <<<"$SIM_OUT"; then
  pass "simulator posted 3 samples and all were accepted"
else
  fail "simulator did not get 3 clean posts"
  echo "$SIM_OUT" | sed 's/^/        /'
fi

if grep -q 'dropped 5 implausible' <<<"$SIM_OUT"; then
  pass "simulator's plausibility gate dropped the 5 known-bad capture rows"
else
  fail "expected the simulator to drop 5 implausible rows"
fi

# The bench server recomputes neutral current from the phase currents.
# On real capture data it must agree with the measured value, otherwise
# one of the two formulas is wrong.
if grep -qE 'N +[0-9.]+A +\(expected [0-9.]+A, delta' "$LOG"; then
  pass "bench server's neutral cross-check agrees with the capture"
else
  fail "neutral cross-check did not run or flagged a mismatch"
  grep -E 'OFF BY|expected' "$LOG" | head -3 | sed 's/^/        /'
fi

# --- dry run must not need a server at all ---
if node simulate-dtms.mjs --dry-run --count 1 2>&1 | grep -q '"i_n_exp"'; then
  pass "dry run emits a v3 payload with i_n_exp"
else
  fail "dry run payload is missing i_n_exp"
fi

# --- OTA ---
echo
echo "--- OTA ---"
CHECK=$(curl -fsS -X POST "${BASE}/api/iot/firmware/check" \
  -H 'Content-Type: application/json' \
  -d '{"device_id":"SIMDTMS000001","current_version":"3.0.0","channel":"stable"}')

grep -q '"update_available":true' <<<"$CHECK" \
  && pass "firmware/check offers an update" || fail "firmware/check offered nothing"

if grep -q "\"sha256\":\"${FW_SHA}\"" <<<"$CHECK"; then
  pass "firmware/check returns the correct sha256"
else
  fail "sha256 in the manifest does not match the image"
  echo "        $CHECK" | head -c 300
fi

grep -q '"size":70000' <<<"$CHECK" \
  && pass "firmware/check returns the correct size" || fail "size is wrong"

# Download in 32 KB range blocks exactly as the firmware does, then
# verify the reassembled image hashes to the advertised digest. This is
# the whole OTA integrity story in one check.
DL_SHA=$(node -e '
  const base = process.argv[1], total = 70000, BLK = 32768;
  (async () => {
    const parts = [];
    for (let start = 0; start < total; start += BLK) {
      const end = Math.min(start + BLK, total);
      const r = await fetch(`${base}/api/iot/firmware/download/3.0.1?token=bench&start=${start}&end=${end}`);
      if (r.status !== 206 && r.status !== 200) { console.error("status " + r.status); process.exit(1); }
      const b = Buffer.from(await r.arrayBuffer());
      if (b.length !== end - start) { console.error(`block ${start}: got ${b.length} want ${end - start}`); process.exit(1); }
      parts.push(b);
    }
    const all = Buffer.concat(parts);
    if (all.length !== total) { console.error(`total ${all.length} != ${total}`); process.exit(1); }
    process.stdout.write(require("crypto").createHash("sha256").update(all).digest("hex"));
  })();
' "$BASE")

if [[ "$DL_SHA" == "$FW_SHA" ]]; then
  pass "image reassembled from 3 range blocks matches its sha256"
else
  fail "range download produced a different image (got ${DL_SHA:0:16}..., want ${FW_SHA:0:16}...)"
fi

if grep -q 'ota range  65536-70000 (4464 B)' "$LOG"; then
  pass "final short block was served at the right offset and length"
else
  fail "short final block was wrong"
  grep 'ota range' "$LOG" | sed 's/^/        /'
fi

code=$(curl -s -o /dev/null -w '%{http_code}' \
  "${BASE}/api/iot/firmware/download/9.9.9?token=bench")
[[ "$code" == "404" ]] && pass "unknown firmware version is a 404" || fail "expected 404, got $code"

code=$(curl -s -o /dev/null -w '%{http_code}' -X POST "${BASE}/api/iot/firmware/status" \
  -H 'Content-Type: application/json' \
  -d '{"device_id":"SIMDTMS000001","status":"success","detail":"3.0.1"}')
[[ "$code" == "200" ]] && pass "firmware/status accepts a report" || fail "expected 200, got $code"

# --- command delivery ---
echo
echo "--- commands ---"
echo "restart" >&9
sleep 0.4
CMD=$(curl -fsS "${BASE}/api/commands/SIMDTMS000001?api_key=cms-device-key-default")
grep -q '"type":"restart"' <<<"$CMD" \
  && pass "queued command is delivered on poll" || fail "command not delivered: $CMD"

CMD=$(curl -fsS "${BASE}/api/commands/SIMDTMS000001?api_key=cms-device-key-default")
grep -q '"command":null' <<<"$CMD" \
  && pass "command queue drains after delivery" || fail "command was delivered twice: $CMD"

echo "ota" >&9
sleep 0.4
CMD=$(curl -fsS "${BASE}/api/commands/SIMDTMS000001?api_key=cms-device-key-default")
if grep -q '"type":"ota"' <<<"$CMD" && grep -q "\"sha256\":\"${FW_SHA}\"" <<<"$CMD"; then
  pass "ota command carries version, url, size and sha256"
else
  fail "ota command params incomplete: $CMD"
fi

echo
if [[ "$FAILURES" -eq 0 ]]; then
  echo "=== all checks passed ==="
else
  echo "=== ${FAILURES} check(s) failed ==="
  echo
  echo "--- bench server log ---"
  cat "$LOG"
fi
exit "$FAILURES"
