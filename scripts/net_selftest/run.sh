#!/usr/bin/env bash
#
# run.sh — host selftest for the net/row ingest chain (session 24):
# the REAL engine sources (net_client.c manifest walk / net_rows.c
# envelope ingest / crypto_engine.c / bus_proto.c) and the REAL app
# row-ingest sources (row_json.c rows_batch_apply + cal/todo parsers,
# clock_app.c caches), compiled against fake_idf shims (scripted HTTP
# server, in-memory NVS, OpenSSL-backed PSA) and driven by
# net_selftest.c: 99-row manifest walk (exactly-once fetch — the
# infinite-loop regression), 16-event bucket ingest -> chunked bus
# transport -> reassembly -> cache, malformed-row matrix, caps, ASan.
#
# Usage: scripts/net_selftest/run.sh   — exit 0 = all green.

set -euo pipefail
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
SELF="$REPO/scripts/net_selftest"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
RC=0

CC=${CC:-gcc}
COMMON=(-std=gnu11 -Wall -Wextra -O1 -g
        -I "$SELF/fake_idf" -I "$REPO/main/include" -I "$REPO/main"
        -include "$SELF/fake_idf/sdkconfig.h")
SRC=("$REPO/main/net_rows.c"
     "$REPO/main/crypto_engine.c"
     "$REPO/main/bus_proto.c"
     "$REPO/main/row_json.c"
     "$REPO/main/clock_app.c"
     "$REPO/main/ws_frame.c"
     "$SELF/fake_idf/fake_impl.c"
     "$SELF/fake_idf/esp_http_client.c"
     "$SELF/net_selftest.c")

echo "== host compile (real net_client/net_rows/crypto_engine/bus_proto/row_json/clock_app + shims) =="
"$CC" "${COMMON[@]}" "${SRC[@]}" -o "$WORK/net_selftest" -lcrypto -lpthread
"$CC" "${COMMON[@]}" -fsanitize=address,undefined -fno-omit-frame-pointer \
      "${SRC[@]}" -o "$WORK/net_selftest_asan" -lcrypto -lpthread
echo "compiled clean"

# Sandbox quirk: the ASan runtime must be FIRST in the library list or
# the sanitizer interceptors do not engage; LD_PRELOAD guarantees it.
ASAN_PRELOAD="$($CC -print-file-name=libasan.so)"

echo
echo "== plain run =="
"$WORK/net_selftest" || RC=1
echo
echo "== ASan + UBSan run =="
LD_PRELOAD="$ASAN_PRELOAD" "$WORK/net_selftest_asan" || RC=1
echo
if [ "$RC" -eq 0 ]; then
    echo "NET INGEST SELFTEST PASSED (plain + ASan/UBSan)"
else
    echo "NET INGEST SELFTEST FAILED"
fi
exit "$RC"
