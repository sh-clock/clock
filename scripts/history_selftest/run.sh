#!/usr/bin/env bash
#
# run.sh — host selftest for main/sensor_history.c (the graph-UI store).
#   1. gcc host compile of the real main/sensor_history.c (file backend,
#      fake IDF headers) + the test, -Wall -Wextra -Werror, two variants:
#      normal + -DSENSOR_HISTORY_NO_STORAGE (the "storage disabled"
#      branch must also compile and stay RAM-only).
#   2. Plain runs of every mode (48h live run, warm-start backfill from
#      the same dir, midnight rollover, 5-minute flush rule, no-storage
#      degradation, 30-day retention prune, concurrent producer/query
#      thread hammering push while the main thread queries — the query
#      path's seqlock proof: no torn samples, exact counts).
#   3. The whole suite again under ASan + UBSan.
#
# Usage: scripts/history_selftest/run.sh
# Exit: 0 = all green, nonzero = a check failed.

set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
SELF="$REPO/scripts/history_selftest"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
RC=0

CC=${CC:-gcc}
# -pthread: the `concurrency` mode runs the producer on a real thread.
COMMON=(-std=gnu11 -Wall -Wextra -Werror -O1 -pthread
        -I "$SELF/fake_idf" -I "$REPO/main/include")

echo "== host compile (real main/sensor_history.c + test, -Werror) =="
# shellcheck disable=SC2086
$CC "${COMMON[@]}" "$REPO/main/sensor_history.c" \
    "$SELF/history_selftest.c" -lm -o "$WORK/history_selftest"
$CC "${COMMON[@]}" -DSENSOR_HISTORY_NO_STORAGE "$REPO/main/sensor_history.c" \
    "$SELF/history_selftest.c" -lm -o "$WORK/history_selftest_nostorage"
echo "compiled clean (rc=0)"

run_mode() {   # run_mode <label> <binary> <mode> [dir]
    local label="$1" bin="$2" mode="$3" dir="${4:-}"
    echo
    echo "== $label =="
    if [ -n "$dir" ]; then
        mkdir -p "$dir"
    fi
    if ! "$bin" "$mode" "$dir"; then
        RC=1
    fi
}

run_suite() {   # run_suite <label> <binary> <root>
    local label="$1" bin="$2" root="$3"
    rm -rf "$root"
    run_mode "$label: 48h live run + queries" "$bin" live "$root/live"
    run_mode "$label: warm-start backfill from the same files" "$bin" backfill "$root/live"
    run_mode "$label: midnight rollover + 64-line batching" "$bin" rollover "$root/roll"
    run_mode "$label: 5-minute flush rule" "$bin" timedflush "$root/time"
    run_mode "$label: no-storage degradation (RAM window only)" "$bin" degrade "$root/degr"
    run_mode "$label: 30-day retention prune" "$bin" prune "$root/prune"
    run_mode "$label: card-full ENOSPC recovery + dead-card degrade" "$bin" enospc "$root/enospc"
    run_mode "$label: concurrent producer/query (query seqlock)" "$bin" concurrency "$root/conc"
}

run_suite "plain" "$WORK/history_selftest" "$WORK/plain"

echo
echo "== storage-disabled variant (-DSENSOR_HISTORY_NO_STORAGE) =="
mkdir -p "$WORK/none"
if ! "$WORK/history_selftest_nostorage" none "$WORK/none"; then
    RC=1
fi

echo
echo "== ASan + UBSan run =="
$CC "${COMMON[@]}" -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$REPO/main/sensor_history.c" "$SELF/history_selftest.c" -lm \
    -o "$WORK/history_selftest_asan"
run_suite "asan" "$WORK/history_selftest_asan" "$WORK/asan"

echo
if [ "$RC" -eq 0 ]; then
    echo "HISTORY SELFTEST PASSED (plain + storage-disabled + ASan/UBSan)"
else
    echo "HISTORY SELFTEST FAILED"
fi
exit "$RC"
