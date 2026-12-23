#!/usr/bin/env bash
#
# ld6003_syntax_check.sh — host SYNTAX gate for main/ld6003.c (session 34).
#
# WHY: ld6003.c is NOT in any host build's source list — the stress_s20
# build (scripts/stress_s20/build.sh SRCS) compiles real product files
# but not the P4 UART drivers, and neither host CI selftest links it
# either (grep verified). Until IDF target builds run again, nothing
# would catch a syntax break in the new binary-frame parser. This gate
# compiles the file with `gcc -fsyntax-only` against the fake_idf
# shims in scripts/ld6003_gate/fake_idf for BOTH real-hw profiles:
#   pass 1: CONFIG_IDF_TARGET_ESP32P4  -> the P4 UART3 driver path
#   pass 2: CONFIG_IDF_TARGET_ESP32S3  -> the not-wired stub path
# (CONFIG_CLOCK_SENSOR_SIM undefined in both — sim builds never
# compile this file's hw paths.)
#
# Usage: scripts/ld6003_syntax_check.sh — exit 0 = both paths clean.

set -euo pipefail
REPO="$(cd "$(dirname "$0")/.." && pwd)"
GATE="$REPO/scripts/ld6003_gate"
SRC="$REPO/main/ld6003.c"

CC=${CC:-gcc}
COMMON=(-std=gnu11 -Wall -Wextra -Werror -fsyntax-only
        -I "$GATE/fake_idf" -I "$REPO/main/include" -I "$REPO/main"
        -include "$GATE/fake_idf/sdkconfig.h")

fail=0
echo "== ld6003 syntax gate: P4 real driver path (ESP32P4) =="
if "$CC" "${COMMON[@]}" -DCONFIG_IDF_TARGET_ESP32P4=1 "$SRC"; then
    echo "P4 path: OK"
else
    echo "P4 path: FAIL"
    fail=1
fi

echo "== ld6003 syntax gate: S3 not-wired stub path (ESP32S3) =="
if "$CC" "${COMMON[@]}" -DCONFIG_IDF_TARGET_ESP32S3=1 "$SRC"; then
    echo "S3 stub path: OK"
else
    echo "S3 stub path: FAIL"
    fail=1
fi

exit "$fail"
