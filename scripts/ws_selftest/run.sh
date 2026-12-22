#!/usr/bin/env bash
#
# run.sh — host selftest for the WS radar wiring (session 24, §10):
# the REAL main/ws_frame.c + main/ws_client.c + main/crypto_engine.c +
# main/bus_proto.c compiled against fake_idf shims (virtual-time
# FreeRTOS, OpenSSL-backed PSA, POSIX-socket websocket transport) and
# driven by ws_selftest.c through a local socket server.
#   1. gcc host compile, -Wall -Wextra (plain + ASan/UBSan variants)
#   2. codec roundtrips incl. AAD binding (flip kind/ts/ct/nonce must fail)
#      + INDEPENDENT OpenSSL HKDF/GCM/HMAC cross-checks (K_c2u domain,
#      AAD "ws"||kind||ts, occ)
#   3. replay window ±120 s (accept 120, reject 121 both sides)
#   4. exit_proof acceptance vs rejection (wrong date/alm, no
#      outstanding occurrence, stale ts) + local proof sealing; the
#      clock NEVER sends exit_proof on the WS (asserted)
#   5. ring/silenced/snoozed emission (§10 JSON shape, occ sealed by
#      the engine) from scripted alarm-engine interactions
#   6. reconnect backoff 30->600 s with jitter + ping cadence 300±60 s
#      + periodic status frames piggybacked on the ping cadence
#   7. session 30: §10 ui status "state" -> PRESENCE relay (away -> 0,
#      present/night -> 1, null/absent/unknown/clock-src -> no relay)
#
# PLUS the P4-hop binary (session 30, p4_selftest.c): the REAL
# bus_client.c + alarm_engine.c + alarm_state.c + clock_app.c +
# row_json.c against the same shims plus a fake driver/uart (RX
# injection / TX capture) — one case per §10-wired command that must
# act on the P4: EXIT_PROOF_SEALED ends the ringing alarm,
# PRESENCE(0) absence-proofs it, PRESENCE(1) cancels, radar shadows
# the phone, night regression stays fixed. Both binaries run plain +
# ASan/UBSan.
#
# Usage: scripts/ws_selftest/run.sh   — exit 0 = all green.

set -euo pipefail
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
SELF="$REPO/scripts/ws_selftest"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
RC=0

CC=${CC:-gcc}
COMMON=(-std=gnu11 -Wall -Wextra -O1 -g
        -I "$SELF/fake_idf" -I "$REPO/main/include")
SRC=("$REPO/main/ws_frame.c" "$REPO/main/ws_client.c"
     "$REPO/main/crypto_engine.c" "$REPO/main/bus_proto.c"
     "$SELF/fake_idf/fake_impl.c" "$SELF/fake_idf/esp_websocket_client.c"
     "$SELF/ws_selftest.c")

echo "== host compile (real ws_frame/ws_client/crypto_engine/bus_proto + shims) =="
"$CC" "${COMMON[@]}" "${SRC[@]}" -o "$WORK/ws_selftest" -lpthread -lcrypto
"$CC" "${COMMON[@]}" -fsanitize=address,undefined -fno-omit-frame-pointer \
      "${SRC[@]}" -o "$WORK/ws_selftest_asan" -lpthread -lcrypto
echo "compiled clean"

echo
echo "== plain run =="
"$WORK/ws_selftest" || RC=1
echo
echo "== ASan + UBSan run =="
"$WORK/ws_selftest_asan" || RC=1

echo
echo "== host compile (P4 hop: real bus_client/alarm_engine/alarm_state/clock_app/row_json) =="
P4SRC=("$REPO/main/bus_client.c" "$REPO/main/alarm_engine.c"
       "$REPO/main/alarm_state.c" "$REPO/main/clock_app.c"
       "$REPO/main/row_json.c" "$REPO/main/bus_proto.c"
       "$SELF/fake_idf/fake_impl.c" "$SELF/p4_selftest.c")
"$CC" "${COMMON[@]}" -include "$SELF/p4_sdkconfig.h" \
      "${P4SRC[@]}" -o "$WORK/p4_selftest" -lpthread -lcrypto
"$CC" "${COMMON[@]}" -include "$SELF/p4_sdkconfig.h" \
      -fsanitize=address,undefined -fno-omit-frame-pointer \
      "${P4SRC[@]}" -o "$WORK/p4_selftest_asan" -lpthread -lcrypto
echo "compiled clean"

echo
echo "== P4 hop plain run =="
"$WORK/p4_selftest" || RC=1
echo
echo "== P4 hop ASan + UBSan run =="
"$WORK/p4_selftest_asan" || RC=1

echo
if [ "$RC" -eq 0 ]; then
    echo "WS SELFTEST PASSED (engine + P4 hop, plain + ASan/UBSan)"
else
    echo "WS SELFTEST FAILED"
fi
exit "$RC"
