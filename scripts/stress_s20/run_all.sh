#!/bin/bash
# run_all.sh — run the FULL stress_s20 scenario set through one binary.
#
# The suite's 10 scenarios (stress_driver.c main dispatch):
#   timeline ramp dropouts longrun staticwake nightalarm alarmswitch
#   historyday (case 13, S24) historywarm historysparse
#
# Usage: run_all.sh <binary> <outdir> <suffix>
#   <binary>  e.g. /tmp/stress20/build/stress_s20 (or the _asan one)
#   <outdir>  where run_<suffix>_<scenario>.log files are written
#   <suffix>  log name suffix, "plain" or "asan"
# Each scenario gets a FRESH capture dir /tmp/stress20/run_<scenario>
# (the history scenarios store their CSV store under it, so reruns must
# start clean). Prints a summary table; exits non-zero if any scenario
# failed (assert failures or crash rc).
set -u
BIN="${1:?binary}"
LOG="${2:?outdir}"
SUF="${3:?suffix}"
mkdir -p "$LOG"

SCENARIOS="timeline ramp dropouts longrun staticwake nightalarm alarmswitch wakeword nightescape dualalarm \
historyday historywarm historysparse"

fails=0
printf "%-14s %-6s %-8s %-8s %s\n" SCENARIO RC ASSERTS FAILED POOL_AFTER_SETTINGS
for s in $SCENARIOS; do
    # historywarm is the REBOOT of historyday's clock: it reads the store
    # historyday committed (stress_driver.c scenario_historywarm opens
    # $g_out/hist_day), so it must run into the SAME outdir — a fresh
    # dir would boot an empty store and fail every backfill assert.
    out="/tmp/stress20/run_$s"
    if [ "$s" = "historywarm" ]; then
        out="/tmp/stress20/run_historyday"
    else
        rm -rf "$out"
    fi
    t0=$(date +%s)
    "$BIN" "$s" "$out" >"$LOG/run_${SUF}_$s.log" 2>&1
    rc=$?
    t1=$(date +%s)
    a=$(grep -c '^EVT ASSERT' "$LOG/run_${SUF}_$s.log" 2>/dev/null || true)
    f=$(sed -n 's/^EVT SUMMARY asserts=\([0-9]*\) failed=\([0-9]*\).*/\1 \2/p' \
        "$LOG/run_${SUF}_$s.log" | tail -1)
    [ -z "$f" ] && f="0 0"
    af=$(echo "$f" | cut -d' ' -f2)
    pool=$(sed -n 's/^EVT POOL after_settings_init free=\([0-9]*\).*/\1/p' \
        "$LOG/run_${SUF}_$s.log" | head -1)
    [ -z "$pool" ] && pool=CRASHED
    if [ "$rc" -ne 0 ] || [ "$af" != "0" ]; then
        fails=$((fails + 1))
        st="FAIL"
    else
        st="pass"
    fi
    printf "%-14s %-6s %-8s %-8s %s B (%ss)\n" "$s" "$rc" \
        "$(echo "$f" | cut -d' ' -f1)" "$af" "${pool:-?}" "$((t1 - t0))"
    [ "$st" = "pass" ] || echo "    -> see $LOG/run_${SUF}_$s.log"
done
echo "scenarios failed: $fails / 13"
exit $((fails > 0))
