#!/usr/bin/env bash
#
# run.sh — LIVE end-to-end test of the C61's REAL protocol stack (the
# main/ sources, unmodified) against the deployed production worker
# https://api.sh-clock.workers.dev (protocol v5.1). Wave 4, session 49.
#
#   S0 connectivity (no-auth GET /version; no route -> SKIPPED, exit 0)
#   S1 invite unlock (argon2id KEK -> AES1, AUTH_UI cross-check vs JS)
#   S2 provisioning via the product crypto_engine_setup_install entry
#   S3 GET /config through the product net_get() path
#   S4 UI-class row PUT (harness plays the phone, §6 AAD, AUTH_UI)
#   S5 product sync_rows(): manifest walk + GET + decrypt + ROWS_BATCH
#   S6 product ws_client over REAL wss (engine class) vs a Node UI
#      counterparty running the deployed client repo's crypto: status
#      + ring (clock->ui), presence + exit_proof (ui->clock), §10
#      replay rejection
#   S7 cleanup: UI-class DELETE (+ idempotent) + engine GET -> 404
#
# Product sources compile UNCHANGED against the ws_selftest fake_idf
# core plus this directory's live transport shims (real TLS + RFC
# 6455, real HTTPS). Secrets are read at RUNTIME from env or the
# owner's download dir — nothing secret is committed.
#
# Usage: scripts/live_e2e/run.sh   — exit 0 = all green / skipped.

set -euo pipefail
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
SELF="$REPO/scripts/live_e2e"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
RC=0

# ---- credentials (runtime only) --------------------------------------------
E2E_DIR="${LIVE_E2E_DIR:-$REPO/../../download/e2e}"
if [ -z "${LIVE_E2E_PASSWORD:-}" ]; then
    # owner-documented TEST password (download/e2e/README.md — outside
    # the repo; TEST ONLY per the deployment owner)
    LIVE_E2E_PASSWORD="$(grep -o 'password: `[^`]*`' "$E2E_DIR/README.md" 2>/dev/null \
        | head -1 | sed 's/^password: `//; s/`$//')"
fi
export LIVE_E2E_PASSWORD
export LIVE_E2E_INVITE="${LIVE_E2E_INVITE:-$E2E_DIR/TEST_invite.json}"
export LIVE_E2E_UI_JS="$SELF/ui_side.js"
export LIVE_E2E_CRYPTO="${LIVE_E2E_CRYPTO:-$REPO/../client/lib/crypto.js}"

if [ -z "$LIVE_E2E_PASSWORD" ]; then
    echo "LIVE E2E: no test password (set LIVE_E2E_PASSWORD or point LIVE_E2E_DIR at the owner's e2e folder)" >&2
    exit 1
fi
if [ ! -f "$LIVE_E2E_INVITE" ]; then
    echo "LIVE E2E: invite not found: $LIVE_E2E_INVITE" >&2
    exit 1
fi

ARGON2="${LIVE_E2E_ARGON2:-}"
if [ -z "$ARGON2" ]; then
    for cand in /usr/lib/x86_64-linux-gnu/libargon2.so.1 \
                /usr/lib64/libargon2.so.1 /usr/lib/libargon2.so.1; do
        [ -f "$cand" ] && ARGON2="$cand" && break
    done
fi
if [ -z "$ARGON2" ]; then
    echo "LIVE E2E: libargon2 not found (argon2id is the deployed KDF)" >&2
    exit 1
fi

CC=${CC:-gcc}
COMMON=(-std=gnu11 -Wall -Wextra -O1 -g
        -I "$SELF/fake_idf" -I "$REPO/scripts/ws_selftest/fake_idf"
        -I "$REPO/main/include" -I "$REPO/main"
        -DCLOCK_SERVER_URL_DEFAULT="\"https://api.sh-clock.workers.dev\"")
SRC=("$REPO/main/ws_frame.c" "$REPO/main/ws_client.c"
     "$REPO/main/crypto_engine.c" "$REPO/main/bus_proto.c"
     "$REPO/main/net_rows.c"
     "$REPO/scripts/ws_selftest/fake_idf/fake_impl.c"
     "$SELF/fake_idf/esp_websocket_client.c"
     "$SELF/fake_idf/esp_http_client.c"
     "$SELF/fake_idf/live_stubs.c"
     "$SELF/live_e2e.c")

echo "== host compile (REAL ws_frame/ws_client/crypto_engine/bus_proto/net_rows/net_client + live TLS shims) =="
"$CC" "${COMMON[@]}" "${SRC[@]}" -o "$WORK/live_e2e" \
      -lpthread -lssl -lcrypto "$ARGON2"
"$CC" "${COMMON[@]}" -fsanitize=address,undefined -fno-omit-frame-pointer \
      "${SRC[@]}" -o "$WORK/live_e2e_asan" \
      -lpthread -lssl -lcrypto "$ARGON2"
echo "compiled clean"

# Sandbox quirk (same as net_selftest): the ASan runtime must be FIRST
# or the sanitizer interceptors do not engage.
ASAN_PRELOAD="$($CC -print-file-name=libasan.so)"

echo
echo "== LIVE run (plain) =="
"$WORK/live_e2e" || RC=1
echo
echo "== LIVE run (ASan + UBSan) =="
LD_PRELOAD="$ASAN_PRELOAD" "$WORK/live_e2e_asan" || RC=1

echo
if [ "$RC" -eq 0 ]; then
    echo "LIVE E2E PASSED (plain + ASan/UBSan, against the production worker)"
else
    echo "LIVE E2E FAILED (see the per-step FAIL lines above)"
fi
exit "$RC"
