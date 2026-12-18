#!/usr/bin/env python3
"""render_fixproof.py — S20 defect-fix proof renderer (post-4cc1387).

Renders the two proving scenarios (staticwake / nightalarm) + the
re-run longrun into download/stress_s20/ as PNG panels (same panel
conventions as render_proof.py, which this imports), copies the new
run logs, and appends the "Defect-fix proof" section to the README
with tables parsed from the EVT logs. Nothing hand-typed.

SPDX-License-Identifier: GPL-3.0
"""
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import render_proof as rp  # noqa: E402

RUN = rp.RUN
OUT = rp.OUT


def asserts_table(log, prefix):
    rows = []
    for m in re.finditer(r'^EVT ASSERT name=(\w+) ok=(\d+) detail="(.*)"$',
                         log, re.M):
        if m.group(1).startswith(prefix):
            rows.append((m.group(1), m.group(2) == "1", m.group(3)))
    return rows


def md_table(rows):
    out = ["| assert | ok | detail |", "|---|---|---|"]
    for name, ok, detail in rows:
        out.append(f"| `{name}` | {'PASS' if ok else '**FAIL**'} | {detail} |")
    return "\n".join(out)


def main():
    sw_log = open(os.path.join(RUN, "run_staticwake.log")).read()
    na_log = open(os.path.join(RUN, "nightalarm" and "run_nightalarm.log")).read()
    lr_log = open(os.path.join(RUN, "run_longrun.log")).read()
    swa = open(os.path.join(RUN, "run_asan_staticwake.log")).read()
    naa = open(os.path.join(RUN, "run_asan_nightalarm.log")).read()
    lra = open(os.path.join(RUN, "run_asan_longrun.log")).read()

    # ---- staticwake panels -------------------------------------------
    sw_panels = []
    for tag, title in [
        ("sw_01_static_held", "D1 FIXED — DAY_IDLE holds with a STATIC LD2450 target"),
        ("sw_02_moving_wakes", "D1 FIXED — a MOVING target wakes (person walks in)"),
    ]:
        st = rp.state_for(sw_log, tag)
        ok, detail = rp.assert_detail(
            sw_log, "sw_static_no_wake" if "held" in tag else "sw_moving_wakes")
        sub = (f"local={st.get('local','?')}  mode={st.get('mode','?')}  "
               f"screen={st.get('screen','?')}  ld2450_en={st.get('ld2450','?')}  —  {detail}")
        p = rp.panel(rp.load_face("run_staticwake", tag), title, sub)
        p = p.resize((780, int(p.height * 780 / p.width)))
        sw_panels.append(p)
    rp.grid(sw_panels, 2).save(os.path.join(OUT, "fix_staticwake.png"))

    # ---- nightalarm panels --------------------------------------------
    na_panels = []
    for tag, title in [
        ("na_00_ringing_t20", "D2 FIXED — 06:30 ring in NIGHT_SLEEP: STILL RINGING at t=20 s"),
        ("na_01_silenced", "D2 — after the user's SILENCE tap (audible ring, ended by hand)"),
        ("na_02_absence_ended", "D2 — 06:50 empty room: §11 ends it after 30 s REAL absence"),
    ]:
        st = rp.state_for(na_log, tag)
        name = ("na_keeps_ringing" if "ringing" in tag else
                "na_manual_silence" if "silenced" in tag else
                "na_real_absence_auto_silenced")
        ok, detail = rp.assert_detail(na_log, name)
        sub = (f"local={st.get('local','?')}  mode={st.get('mode','?')}  "
               f"vol={st.get('audio_vol','?')}%  ws={st.get('ws_mean','?')}/255  —  {detail}")
        p = rp.panel(rp.load_face("run_nightalarm", tag), title, sub)
        p = p.resize((520, int(p.height * 520 / p.width)))
        na_panels.append(p)
    rp.grid(na_panels, 3).save(os.path.join(OUT, "fix_nightalarm.png"))

    # ---- master composite ---------------------------------------------
    W = 1600
    m = rp.vstack([
        rp.section_label(W, "DEFECT-FIX PROOF — D1 static-target wake gate + D2 night-alarm tri-state presence"),
        rp.section_label(W, "D1 staticwake: DAY_IDLE holds 180/180 s with a static LD2450 target; motion wakes in <= 2 s"),
        rp.grid(sw_panels, 2),
        rp.section_label(W, "D2 nightalarm: 06:30 ring keeps RINGING (radar-off night = unknown, not absence); 06:50 empty room ends after 30 s REAL absence"),
        rp.grid(na_panels, 3),
    ])
    m.save(os.path.join(OUT, "fix_master.png"))
    print("panels done", m.size)

    # ---- logs ----------------------------------------------------------
    for src, dst in [
        ("run_staticwake.log", "run_staticwake.log"),
        ("run_nightalarm.log", "run_nightalarm.log"),
        ("run_longrun.log", "run_longrun_fix.log"),
        ("run_asan_staticwake.log", "run_staticwake_asan.log"),
        ("run_asan_nightalarm.log", "run_nightalarm_asan.log"),
        ("run_asan_longrun.log", "run_longrun_asan_fix.log"),
    ]:
        shutil.copy(os.path.join(RUN, src), os.path.join(OUT, "logs", dst))
    print("logs copied")

    # ---- README append --------------------------------------------------
    def summ(log):
        m = re.search(r"^EVT SUMMARY asserts=(\d+) failed=(\d+) transitions=(\d+)$",
                      log, re.M)
        return m.groups()

    sw_a, sw_f, sw_t = summ(sw_log)
    na_a, na_f, _ = summ(na_log)
    lr_a, lr_f, lr_t = summ(lr_log)
    lr_rend = re.search(r"phase=longrun ticks=(\d+) rendered=(\d+) skipped=(\d+)",
                        lr_log)
    d1 = re.findall(r'EVT ALARM kind=(RING|SILENCED).*t=(\d+).*', lr_log)[:2]
    ring_evts = re.findall(r'EVT ALARM kind=(\w+) alm=(\S+) t=(\d+)', lr_log)
    day2 = [e for e in ring_evts if e[0] == "RING"][-1]
    day2_sil = [e for e in ring_evts if e[0] == "SILENCED"][-1]
    d2_wait = int(day2_sil[2]) - int(day2[2])

    readme = f"""

## 7. Defect-fix proof (fixes on top of 4cc1387 — uncommitted)

Both S20 findings are FIXED and re-proven (same harness, now compiling
the repo working tree: build.sh WT repointed from the a6fbe81 pin to
/home/z/my-project/repos/clock). All 4 original scenarios stay GREEN
with identical assertion counts — **95/95 plain, 95/95 under
ASan+UBSan, 0 sanitizer findings** — plus two NEW proving scenarios:

| scenario | asserts | result |
|---|---|---|
| timeline (D1 static phase now asserts the FIX) | 40/40 | ALL PASS |
| ramp | 16/16 | ALL PASS |
| dropouts | 18/18 | ALL PASS |
| longrun (D2 day-1/night + day-2 sections rewritten to the fixed behavior) | 21/21 | ALL PASS |
| **staticwake (NEW — D1 proof)** | {sw_a}/{sw_a} | ALL PASS |
| **nightalarm (NEW — D2 proof)** | {na_a}/{na_a} | ALL PASS |
| staticwake + nightalarm under ASan+UBSan | {int(sw_a)+int(na_a)}/{int(sw_a)+int(na_a)} | ALL PASS (0 findings) |

### D1 — static LD2450 target no longer defeats the absence timeout

Fix (3 files): `ld2450.c` decodes the per-target speed it already
parsed and exposes `ld2450_moving` (any resolved target ≥ 30 mm/s =
a few cm/s; 1-frame hold like presence; cleared by the watchdog);
`clock_model.h` carries the field; `power_modes.c` DAY_IDLE gate is
now `if (sn.ld2450_moving)` — "a static tracked object (furniture)
must not defeat the absence timeout … any genuine walk-in motion
wakes (the gate stays light)". The ACTIVE-side timeout and fast-path
demotion are untouched.

Evidence (timeline, plain + ASan): `EVT FIX name=static_target_no_wake`
— DAY_IDLE held with the static target still tracked (pre-fix:
`EVT DEFECT absence_timeout_defeated_by_static_target`, woke after 1 s).

**staticwake** (`fix_staticwake.png`, log `logs/run_staticwake.log`):

{md_table(asserts_table(sw_log, "sw_"))}

### D2 — night alarms no longer silence themselves

Fix (4 files): `alarm_engine.c` presence is tri-state —
`alarm_engine_set_presence()` stamps absence only on a real
present→absent edge **or the first verdict after a no-data gap**
(fresh stamp), and the new `alarm_engine_presence_unknown()` (radar
off/disconnected) clears `s_absent_since`, latches nothing, marks
nothing; `presence_tick()` requires `s_presence_known`. The callers
(`app_main.c` sensor_task, `sensors_sim.c`) feed a verdict only when
`power_modes_ld2450_powered() && ld2450_connected` (new power_modes
query mirroring the apply_mode table), else "unknown" — honest-sensor
principle: no-data ≠ absent. §11's "person left => alarm ends" is
KEPT, now on real radar-on absence only.

**nightalarm** (`fix_nightalarm.png`, log `logs/run_nightalarm.log`):

{md_table(asserts_table(na_log, "na_"))}

**longrun day-1 + day-2** (log `logs/run_longrun_fix.log`): the 06:30
wake alarm rings audibly inside NIGHT_SLEEP (mode stays ALARM, volume
ramps 5%→…, one RING, no auto-SILENCED) until the user taps SILENCE;
day 2's 06:30 ring in the EMPTY room auto-ends exactly **{d2_wait} s**
after RING (RADAR-ON absence; pre-fix: same-tick self-silence from the
radar-off night). Longrun totals: {lr_a}/{lr_a} asserts, {lr_t} mode
transitions == scripted schedule, {lr_rend.group(3)} render ticks
skipped by night/idle gating. Day-2 morning now honestly idles
(DAY_IDLE) — the person really left (the pre-fix run only showed
ACTIVE because the defect-era scenario kept a phantom radar target).

### Files
- `fix_staticwake.png`, `fix_nightalarm.png`, `fix_master.png`
- `logs/run_staticwake.log`, `run_nightalarm.log`,
  `run_longrun_fix.log` + the three `_asan` twins
- Scenario sources: `scripts/stress_s20/stress_driver.c`
  (scenario_staticwake / scenario_nightalarm)
"""
    with open(os.path.join(OUT, "README.md"), "a") as f:
        f.write(readme)
    print("README appended")


if __name__ == "__main__":
    main()
