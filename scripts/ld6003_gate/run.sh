#!/usr/bin/env bash
#
# ld6003_gate/run.sh — host functional gate for the REAL
# main/ld6003_frame.c codec (wave 11A). The syntax gate
# (scripts/ld6003_syntax_check.sh) only proves ld6003.c parses; the
# codec itself had NO committed functional test — session 34's 10-case
# proof was scratch in /tmp. This runs
# scripts/ld6003_gate/ld6003_frame_test.c, whose vectors transcribe the
# owner's WORKING example (ld6003_user_example.c) byte-for-byte,
# including its capture values (device ID B8 5B 07 40 07 78, HR 73,
# breath 12). Same shape as the other suite runners: plain + ASan/UBSan,
# exit 0 = all green.
#
# Usage: bash scripts/ld6003_gate/run.sh   — exit 0 = all green.

set -euo pipefail
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
RC=0

CC=${CC:-gcc}
COMMON=(-std=gnu11 -Wall -Wextra -O1 -g -I "$REPO/main/include")
SRC=("$REPO/scripts/ld6003_gate/ld6003_frame_test.c" "$REPO/main/ld6003_frame.c")

echo "== host compile (real ld6003_frame.c + owner-example vectors) =="
"$CC" "${COMMON[@]}" "${SRC[@]}" -o "$WORK/ld6003_frame_test"
"$CC" "${COMMON[@]}" -fsanitize=address,undefined -fno-omit-frame-pointer \
      "${SRC[@]}" -o "$WORK/ld6003_frame_test_asan"
echo "compiled clean"

echo
echo "== plain run =="
"$WORK/ld6003_frame_test" || RC=1
echo
echo "== ASan + UBSan run =="
"$WORK/ld6003_frame_test_asan" || RC=1

echo
if [ "$RC" -eq 0 ]; then
    echo "LD6003 FRAME SELFTEST PASSED (plain + ASan/UBSan)"
else
    echo "LD6003 FRAME SELFTEST FAILED"
fi
exit "$RC"
