#!/bin/bash
# s24_battery.sh — S24 standing battery rerun (session-28 F3 fix).
#
# Suites (EVERY rc is registered and aggregated — see SUMMARY TABLE at the
# end; the script exits non-zero if ANY suite failed):
#   [1]  wp fuzz run1 (52 cases)
#   [2]  wp fuzz run2 (same GLBs)
#   [3]  determinism compare (run1 vs run2 findings)
#   [4]  wp lifecycle stress (3 assets x 4 modes = 12)
#   [5]  render regression room
#   [6]  render regression su0303
#   [7]  render regression scfeff
#   [8]  byte-identity frames        vs HEAD baseline manifest
#   [9]  byte-identity frames_su0303 vs HEAD baseline manifest
#   [10] byte-identity frames_scfeff vs HEAD baseline manifest
#   [11] host_harness golden gate
#   [12] renderer-input staging (PPMs / run_*.log / stats.json /
#        findings.json copied from scratch into LOG_DIR/histB24 so a
#        sandbox recycle cannot orphan them)
#   [13]-[19] s31: the protocol/dataplane suites (bus round-trip,
#        net ingest, ws engine+P4, sas §8.5, history store, OTA
#        Ed25519, OTA stream/epoch) — previously in no aggregate.
#
# The stress_s20 history runs (run_historyday/warm/sparse) stay SEPARATE
# (unchanged contract): this battery does not run them, but step [12]
# stages whatever of their artifacts is present in the scratch dir.
#
# Exit status: 0 iff every suite exited 0; 1 if any suite failed or the
# run could not complete.  `set -u` only — NO `set -e` on purpose: RCs
# are captured into variables and aggregated explicitly, set -e would
# abort at the first failure and mask the full summary.
#
# Usage:  s24_battery.sh [LOG_DIR]
# Env overrides (all optional): REPO, BASE, SCRATCH, LOG_DIR
#   REPO    clock repo to run in (default /home/z/my-project/repos/clock)
#   LOG_DIR where all logs land (default /home/z/my-project/download/
#           stress_s28/logs; $1 overrides env; battery_console.log +
#           one log per suite + histB24/ staged renderer inputs)
#   BASE    baseline manifests dir for byte-identity
#   SCRATCH scratch dir (default /tmp/histB24 — wiped by sandbox
#           recycles, which is why [12] copies out of it)
set -u

# s31: REPO default is now WORKTREE-RELATIVE (this script lives in
# <repo>/scripts/battery, so ../.. is the invoking checkout). The old
# default (/home/z/my-project/repos/clock) silently ran the MAIN
# checkout's suites from any worktree — the same bug class session-30
# caught in stress_s20/build.sh. $REPO still overrides.
REPO="${REPO:-$(cd "$(dirname "$0")/../.." && pwd)}"
LOG_DIR="${1:-${LOG_DIR:-/home/z/my-project/download/stress_s28/logs}}"
BASE="${BASE:-/home/z/my-project/download/gltf_openitems_s22/baseline_head}"
SCRATCH="${SCRATCH:-/tmp/histB24}"

mkdir -p "$LOG_DIR" "$SCRATCH" || { echo "FATAL: cannot mkdir $LOG_DIR / $SCRATCH" >&2; exit 2; }
cd "$REPO" || { echo "FATAL: cannot cd to REPO=$REPO" >&2; exit 2; }

# The RC crosses the tee pipeline via this file: variables set inside a
# pipeline element run in a subshell and do NOT survive it (the old
# script's F1/F2/.../G RCs all died there), so the aggregated verdict is
# written to RC_FILE inside the group and read back after tee.
RC_FILE="$SCRATCH/.battery_rc"
rm -f "$RC_FILE"

# ---- suite registry: every suite RC lands here (F3 fix) -------------------
SUITES=()
RCS=()
register() {                    # register <suite-name> <rc>
  local name="$1" rc="$2"
  SUITES+=("$name")
  RCS+=("$rc")
  if [ "$rc" -ne 0 ]; then
    echo ">>> SUITE FAILED: $name (rc=$rc)"
  fi
  return 0
}

{
echo "=== S24 BATTERY start $(date -u) HEAD=$(git rev-parse --short HEAD) dirty=$(git status --porcelain | wc -l) ==="
echo "repo=$REPO log_dir=$LOG_DIR base=$BASE scratch=$SCRATCH"

echo "--- [1] wp fuzz run1 ---"
make -C scripts/wp_render fuzz > "$LOG_DIR/fuzz52_run1.log" 2>&1
F1_RC=$?
cp scripts/wp_render/build/fuzz/findings.json "$SCRATCH/fuzz1_findings.json" 2>/dev/null
echo "FUZZ52_RUN1_RC=$F1_RC"
register wp_fuzz_run1 "$F1_RC"

echo "--- [2] wp fuzz run2 (determinism, same GLBs) ---"
( cd scripts/wp_render && python3 run_fuzz.py --out build/fuzz ) > "$LOG_DIR/fuzz52_run2.log" 2>&1
F2_RC=$?
cp scripts/wp_render/build/fuzz/findings.json "$SCRATCH/fuzz2_findings.json" 2>/dev/null
echo "FUZZ52_RUN2_RC=$F2_RC"
register wp_fuzz_run2 "$F2_RC"

echo "--- [3] determinism compare ---"
python3 - > "$LOG_DIR/determinism_check.txt" 2>&1 <<EOF
import json, os, sys
paths = ["$SCRATCH/fuzz1_findings.json", "$SCRATCH/fuzz2_findings.json"]
for p in paths:
    if not os.path.exists(p):
        print("determinism: MISSING findings file:", p)
        sys.exit(1)
r1 = json.load(open(paths[0]))
r2 = json.load(open(paths[1]))
def norm(d):
    return [(r.get("case"), r.get("expected"), r.get("verdict"), r.get("actual"))
            for r in d.get("rows", [])]
n1, n2 = norm(r1), norm(r2)
print("run1:", r1.get("summary"))
print("run2:", r2.get("summary"))
print("rows:", len(n1), len(n2))
print("normalized rows identical:", n1 == n2)
bad = sum(1 for r in n1 + n2 if r[2] != "PASS")
print("non-PASS rows across both runs:", bad)
if n1 != n2 or bad:
    print("DETERMINISM: FAIL")
    sys.exit(1)
print("DETERMINISM: OK")
EOF
DET_RC=$?
cat "$LOG_DIR/determinism_check.txt"
register determinism_compare "$DET_RC"

echo "--- [4] wp lifecycle stress (3 assets x 4 modes = 12) ---"
make -C scripts/wp_render stress > "$LOG_DIR/stress_run.log" 2>&1
STRESS_RC=$?
cp scripts/wp_render/build/fuzz/findings.json "$LOG_DIR/stress_findings.json" 2>/dev/null
echo "STRESS_RC=$STRESS_RC"; grep -E "^stress " "$LOG_DIR/stress_run.log"
register wp_stress "$STRESS_RC"

echo "--- [5] render regression room ---"
make -C scripts/wp_render render verify DOWNLOAD="$SCRATCH/reg_room" > "$LOG_DIR/regress_room.log" 2>&1
REG1_RC=$?
echo "REGRESS_room_RC=$REG1_RC"; grep -o "[0-9]*/[0-9]* verification checks passed" "$LOG_DIR/regress_room.log" | tail -1
register regress_room "$REG1_RC"

echo "--- [6] render regression su0303 ---"
make -C scripts/wp_render ASSET=su0303 render verify DOWNLOAD="$SCRATCH/reg_su0303" > "$LOG_DIR/regress_su0303.log" 2>&1
REG2_RC=$?
echo "REGRESS_su0303_RC=$REG2_RC"; grep -o "[0-9]*/[0-9]* verification checks passed" "$LOG_DIR/regress_su0303.log" | tail -1
register regress_su0303 "$REG2_RC"

echo "--- [7] render regression scfeff ---"
make -C scripts/wp_render ASSET=scfeff render verify DOWNLOAD="$SCRATCH/reg_scfeff" > "$LOG_DIR/regress_scfeff.log" 2>&1
REG3_RC=$?
echo "REGRESS_scfeff_RC=$REG3_RC"; grep -o "[0-9]*/[0-9]* verification checks passed" "$LOG_DIR/regress_scfeff.log" | tail -1
register regress_scfeff "$REG3_RC"

echo "--- [8-10] byte-identity vs HEAD baseline (3 manifests) ---"
for a in frames frames_su0303 frames_scfeff; do
  m="$BASE/${a}_sha256.txt"
  if [ ! -f "$m" ]; then
    echo "BYTE_${a}: manifest MISSING: $m"
    register "byte_identity_${a}" 9
    continue
  fi
  # F3 fix: capture sha256sum's OWN rc immediately — the old
  # `rc=$?` on the echo line captured grep's rc (grep found ": OK"
  # lines and printed rc=0 even when every hash had FAILED).
  ( cd "scripts/wp_render/build/$a" && sha256sum -c "$m" ) > "$LOG_DIR/${a}_bytecheck.txt" 2>&1
  BYTE_RC=$?
  OK_N=$(grep -c ': OK' "$LOG_DIR/${a}_bytecheck.txt")
  TOTAL_N=$(grep -c . "$m")
  echo "BYTE_${a}: ${OK_N}/${TOTAL_N} OK (rc=$BYTE_RC)"
  register "byte_identity_${a}" "$BYTE_RC"
done

echo "--- [11] host_harness golden gate ---"
make -C scripts/host_harness verify-snapshots > "$LOG_DIR/golden_gate.log" 2>&1
GOLDEN_RC=$?
echo "GOLDEN_RC=$GOLDEN_RC"; tail -5 "$LOG_DIR/golden_gate.log"
register golden_gate "$GOLDEN_RC"

# ---- [13]-[19] s31: the protocol/dataplane suites, previously in NO
# aggregate at all (session-30 verbatim-P1 audit: "none of the
# sas/net/ws/ota suites are in CI — host-test covers only the wp/UI
# chains"; the battery only ran the wp/UI chains too). Each runner is
# worktree-relative, runs plain + ASan/UBSan and exits non-zero on any
# failed check — see each run.sh header for what it proves.
echo "--- [13] bus frame round-trip (bus_proto.c) ---"
bash scripts/bus_roundtrip_run.sh > "$LOG_DIR/bus_roundtrip.log" 2>&1
BUS_RC=$?
echo "BUS_ROUNDTRIP_RC=$BUS_RC"; tail -1 "$LOG_DIR/bus_roundtrip.log"
register bus_roundtrip "$BUS_RC"

echo "--- [14] net ingest selftest (net_rows/crypto/row_json/clock_app) ---"
bash scripts/net_selftest/run.sh > "$LOG_DIR/net_selftest.log" 2>&1
NET_RC=$?
echo "NET_SELFTEST_RC=$NET_RC"; tail -1 "$LOG_DIR/net_selftest.log"
register net_selftest "$NET_RC"

echo "--- [15] ws selftest (engine + P4 hop) ---"
bash scripts/ws_selftest/run.sh > "$LOG_DIR/ws_selftest.log" 2>&1
WS_RC=$?
echo "WS_SELFTEST_RC=$WS_RC"; tail -1 "$LOG_DIR/ws_selftest.log"
register ws_selftest "$WS_RC"

echo "--- [16] sas §8.5 setup-channel selftest ---"
bash scripts/sas_s24_selftest/run.sh > "$LOG_DIR/sas_selftest.log" 2>&1
SAS_RC=$?
echo "SAS_SELFTEST_RC=$SAS_RC"; tail -1 "$LOG_DIR/sas_selftest.log"
register sas_selftest "$SAS_RC"

echo "--- [17] sensor-history store selftest ---"
bash scripts/history_selftest/run.sh > "$LOG_DIR/history_selftest.log" 2>&1
HIST_RC=$?
echo "HISTORY_SELFTEST_RC=$HIST_RC"; tail -1 "$LOG_DIR/history_selftest.log"
register history_selftest "$HIST_RC"

echo "--- [18] OTA Ed25519 host selftest ---"
bash scripts/ota_selftest.sh > "$LOG_DIR/ota_selftest.log" 2>&1
OTA_RC=$?
echo "OTA_SELFTEST_RC=$OTA_RC"; tail -1 "$LOG_DIR/ota_selftest.log"
register ota_selftest "$OTA_RC"

echo "--- [19] OTA stream/epoch host selftest ---"
bash scripts/ota_stream_selftest.sh > "$LOG_DIR/ota_stream_selftest.log" 2>&1
OTAS_RC=$?
echo "OTA_STREAM_SELFTEST_RC=$OTAS_RC"; tail -1 "$LOG_DIR/ota_stream_selftest.log"
register ota_stream_selftest "$OTAS_RC"


echo "--- [12] stage renderer inputs: scratch -> $LOG_DIR/histB24 ---"
STAGE="$LOG_DIR/histB24"
mkdir -p "$STAGE"
COPY_LIST="$SCRATCH/.renderer_inputs.list"
( cd "$SCRATCH" && find . -type f \( \( -path './run_*' -a -name '*.ppm' \) \
    -o -name 'run_*.log' -o -name 'stats.json' -o -name '*findings.json' \) \
    | sort > "$COPY_LIST" )
STAGE_N=$(wc -l < "$COPY_LIST")
COPY_RC=0
if [ "$STAGE_N" -gt 0 ]; then
  ( cd "$SCRATCH" && xargs -d '\n' -r cp --parents -t "$STAGE" < "$COPY_LIST" )
  COPY_RC=$?
fi
echo "staged $STAGE_N renderer-input file(s) -> $STAGE (rc=$COPY_RC)"
if [ "$STAGE_N" -eq 0 ]; then
  echo "WARNING: no renderer inputs found in scratch (history stress runs not present?)"
fi
register artifact_staging "$COPY_RC"

# ---- summary table + verdict (F3 fix: the old script's exit status was
# tee's rc — always 0 — and suite RCs were only echoed) --------------------
echo "=== S24 BATTERY SUMMARY ==="
FAIL_N=0
printf "%-28s %-5s %s\n" "SUITE" "RC" "VERDICT"
for i in "${!SUITES[@]}"; do
  rc="${RCS[$i]}"
  if [ "$rc" -eq 0 ]; then v="PASS"; else v="FAIL"; FAIL_N=$((FAIL_N + 1)); fi
  printf "%-28s %-5s %s\n" "${SUITES[$i]}" "$rc" "$v"
done
TOTAL_N=${#SUITES[@]}
PASS_N=$((TOTAL_N - FAIL_N))
echo "suites: $TOTAL_N total, $PASS_N pass, $FAIL_N fail"
if [ "$FAIL_N" -gt 0 ]; then
  BATTERY_RC=1
  BATTERY_VERDICT="FAIL"
else
  BATTERY_RC=0
  BATTERY_VERDICT="PASS"
fi
echo "BATTERY VERDICT: $BATTERY_VERDICT (exit $BATTERY_RC)"
echo "renderer inputs: $LOG_DIR/histB24"
echo "render with: python3 render_hist_s28.py --run $LOG_DIR/histB24"
echo "$BATTERY_RC" > "$RC_FILE"
echo "=== S24 BATTERY done $(date -u) ==="
} 2>&1 | tee "$LOG_DIR/battery_console.log"

# The pipeline's exit status is tee's (always 0) — the aggregated
# verdict escaped via RC_FILE instead.  A missing RC_FILE (crashed or
# interrupted group) fails loudly, never silently.
BATTERY_RC=1
if [ -f "$RC_FILE" ]; then
  BATTERY_RC=$(cat "$RC_FILE")
fi
rm -f "$RC_FILE"
exit "$BATTERY_RC"
