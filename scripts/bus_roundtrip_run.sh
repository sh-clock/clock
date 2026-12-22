#!/usr/bin/env bash
#
# bus_roundtrip_run.sh — host proof for the REAL main/bus_proto.c frame
# layout (session 2's scripts/bus_roundtrip_test.c, until s31 invoked
# only by an ad-hoc gcc line: not in CI, not in the battery, no runner).
# Same shape as the other suite runners: worktree-relative, plain +
# ASan/UBSan variants, exit 0 = all green.
#
# Usage: bash scripts/bus_roundtrip_run.sh   — exit 0 = all green.

set -euo pipefail
REPO="$(cd "$(dirname "$0")/.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
RC=0

CC=${CC:-gcc}
COMMON=(-std=gnu11 -Wall -Wextra -O1 -g -I "$REPO/main/include")
SRC=("$REPO/scripts/bus_roundtrip_test.c" "$REPO/main/bus_proto.c")

echo "== host compile (real bus_proto.c + round-trip test) =="
"$CC" "${COMMON[@]}" "${SRC[@]}" -o "$WORK/bus_roundtrip"
"$CC" "${COMMON[@]}" -fsanitize=address,undefined -fno-omit-frame-pointer \
      "${SRC[@]}" -o "$WORK/bus_roundtrip_asan"
echo "compiled clean"

echo
echo "== plain run =="
"$WORK/bus_roundtrip" || RC=1
echo
echo "== ASan + UBSan run =="
"$WORK/bus_roundtrip_asan" || RC=1

echo
if [ "$RC" -eq 0 ]; then
    echo "BUS ROUND-TRIP SELFTEST PASSED (plain + ASan/UBSan)"
else
    echo "BUS ROUND-TRIP SELFTEST FAILED"
fi
exit "$RC"
