# scripts/battery — standing stress battery + screenshot renderer

- WHAT RUNS: `s24_battery.sh` runs the 11 standing suites (wp fuzz x2, determinism compare, wp stress, render regressions room/su0303/scfeff, byte-identity x3 vs HEAD baseline, host_harness golden gate) plus renderer-input staging; every suite RC is aggregated into a summary table and the script exits non-zero if ANY suite failed. The stress_s20 history runs (run_historyday/warm/sparse) stay separate; their PPMs/logs/stats.json are staged by the battery's step [12].
- WHERE LOGS GO: `download/stress_s28/logs/` by default (override: arg 1 or LOG_DIR env) — battery_console.log, one log per suite, and `histB24/` with the staged renderer inputs (PPMs, run_*.log, stats.json, findings.json); scratch stays in /tmp/histB24.
- INVOKE BATTERY: `bash scripts/battery/s24_battery.sh [LOG_DIR]` (env overrides: REPO, BASE, SCRATCH, LOG_DIR).
- INVOKE RENDERER: `python3 scripts/battery/render_hist_s28.py --run <LOG_DIR>/histB24 --out download/stress_s28` — hard-errors (exit 1) on missing/blank PPM inputs or a blank produced PNG; warns and degrades to '?' when run logs are missing; records the ACTUAL git HEAD in its README.
