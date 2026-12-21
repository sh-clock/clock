#!/usr/bin/env bash
#
# run.sh — §8.5 setup-channel host selftest (session 24, bus v5.8):
# the REAL main/setup_channel.c (C61 engine personality) +
# main/crypto_engine.c + main/bus_proto.c compiled against fake_idf
# shims (virtual-clock FreeRTOS, in-RAM NVS, OpenSSL-backed PSA incl.
# X25519) and driven by a fake CLI that computes its side with OpenSSL
# DIRECTLY. Covers the full pairing dance (ephemeral exchange ->
# K_setup cross-check via the SAS digits -> SAS_SHOW/SAS_CONFIRM ->
# sealed {aes1,auth_clock} accepted -> NVS populated) and the reject
# matrix (before-confirm, wrong-AAD, tampered seal, tampered nonce,
# malformed JSON, bounds, SETUP_WINDOW expiry, post-pairing) plus a
# key-leak audit over every engine TX byte.
#
# Usage: scripts/sas_s24_selftest/run.sh   — exit 0 = all green.

set -euo pipefail
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
SELF="$REPO/scripts/sas_s24_selftest"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

CC=${CC:-gcc}
# -include sdkconfig.h selects the ENGINE personality + feature on.
COMMON=(-std=gnu11 -Wall -Wextra -O1 -g
        -I "$SELF/fake_idf" -I "$REPO/main/include"
        -include "$SELF/fake_idf/sdkconfig.h")
SRC=("$REPO/main/setup_channel.c" "$REPO/main/crypto_engine.c"
     "$REPO/main/bus_proto.c"
     "$SELF/fake_idf/fake_core.c" "$SELF/sas_selftest.c")

echo "== host compile (real setup_channel/crypto_engine/bus_proto + shims) =="
"$CC" "${COMMON[@]}" "${SRC[@]}" -o "$WORK/sas_selftest" -lpthread -lcrypto
# ASan/UBSan: detect_leaks=0 because the harness owns pthreads/mutexes
# that legitimately outlive main (firmware code under test is verified
# for memory errors, not harness allocation lifetimes).
"$CC" "${COMMON[@]}" -fsanitize=address,undefined -fno-omit-frame-pointer \
      "${SRC[@]}" -o "$WORK/sas_selftest_asan" -lpthread -lcrypto
echo "compiled clean"

echo
echo "== plain run =="
"$WORK/sas_selftest" || RC=1
echo
echo "== ASan + UBSan run =="
ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 \
    "$WORK/sas_selftest_asan" || RC=1

if [ "${RC:-0}" -eq 0 ]; then
    echo
    echo "SAS §8.5 SELFTEST PASSED (plain + ASan/UBSan)"
else
    echo "SAS §8.5 SELFTEST FAILED"
fi
exit "${RC:-0}"
