#!/usr/bin/env python3
"""render_hist_s28.py — sensor-history stress screenshot wave + README.

Session-28 F4 fix of render_hist_s24.py.  Converts the stress-harness PPM
captures (TRUE product renders: real LVGL, real glTF wallpaper, real
history page) into labeled PNG panels under --out and builds the caption
table in README.md.  Captions and assert details are parsed from the EVT
run logs.

Input contract (session-28):
  --run   dir holding run_*/<tag>_face.ppm + run_*.log + stats.json.
          Default: /home/z/my-project/download/stress_s28/logs/histB24
          (staged there by scripts/battery/s24_battery.sh step [12] —
          no /tmp default any more: /tmp is wiped by sandbox recycles).
  --out   output dir (default /home/z/my-project/download/stress_s28)
  --repo  clock repo: render_proof panel helpers + git HEAD for README.

Failure contract (F4 fixes):
  - missing / unreadable PPM input  -> hard error listing EVERY missing
    file, exit 1.  Zero panels is NEVER a success.
  - blank (all-white) input PPM or produced PNG -> hard error naming the
    file (PIL non-white ratio must exceed 0.001), exit 1.
  - missing run log                -> warning on stderr, that section
    degrades to '?' placeholders, all panels still render, exit 0.
  - README records the ACTUAL git HEAD (git rev-parse --short HEAD in
    --repo, fallback env CLOCK_GIT_HEAD); nothing is hardcoded.  If HEAD
    cannot be resolved the render FAILS rather than print a wrong hash.
"""
import argparse
import os
import re
import subprocess
import sys
from datetime import datetime, timezone
from PIL import Image

NON_WHITE_MIN = 0.001  # blank-panel threshold: fraction of pixels that
                      # are NOT pure white (255) in the grayscale image

DEFAULT_RUN = "/home/z/my-project/download/stress_s28/logs/histB24"
DEFAULT_OUT = "/home/z/my-project/download/stress_s28"
DEFAULT_REPO = "/home/z/my-project/repos/clock"

PANELS = [
    ("run_historyday", "hst_face", "01_face_wallpaper",
     "CLOCK FACE + glTF WALLPAPER — 19:30, ACTIVE, person home",
     "the real scfeff.glb render behind the real digits/chips"),
    ("run_historyday", "hst_00_co2_24h", "02_history_co2_24h",
     "HISTORY PAGE — CO2, 24 h window (end of the scripted day)",
     "polyline inside the plot, 10:00-13:00 offline window = visible gap"),
    ("run_historyday", "hst_01_lux_gap", "03_history_lux_gap",
     "HISTORY PAGE — LUX, 24 h window (VEML offline 12:00-14:00)",
     "daylight curve, evening lamps, sensor-offline gap break"),
    ("run_historyday", "hst_02_hr_48h", "04_history_hr_48h",
     "HISTORY PAGE — HR, 48 h window (one day of data)",
     "night + evening clusters; out-of-house hours stay empty"),
    ("run_historyday", "hst_03_settings", "05_settings",
     "SETTINGS PAGE (the clock as a whole: face/history/settings)",
     "real settings screen incl. the HISTORY row"),
    ("run_historyday", "hst_05_nostorage", "06_history_nostorage",
     "HISTORY PAGE — storage write failure (read-only backend)",
     "honest 'RAM window only (no SD)' state, graph survives on RAM"),
    ("run_historywarm", "hst_20_warm_co2", "07_history_warm",
     "HISTORY PAGE — warm start after reboot (backfill from CSV)",
     "rings restored from storage before any new sample"),
    ("run_historysparse", "hst_30_sparse_24h", "08_history_sparse_24h",
     "HISTORY PAGE — 6 h of data in a 24 h window",
     "graph scales to the data; left of the data stays empty"),
    ("run_historysparse", "hst_31_sparse_48h", "09_history_sparse_48h",
     "HISTORY PAGE — 6 h of data in a 48 h window + all-invalid gap",
     "90 minutes with every sensor invalid = a break, not a zero line"),
]

ASSERTS = ["hst_a_co2_count", "hst_a_hr_count", "hst_a_co2_gap",
           "hst_a_allinvalid_gaps", "hst_a_csv",
           "hst_u_co2_line", "hst_u_co2_gap", "hst_u_co2_readout",
           "hst_u_hr48_clusters", "hst_b_no_rewind",
           "hst_b_forward_records", "hst_c_degraded",
           "hst_c_ui_honest", "hst_w_deferred", "hst_w_no_1970_files",
           "hst_w_backfill_count", "hst_w_roundtrip",
           "hst_w_gap_preserved", "hst_s_count_values", "hst_s_24h",
           "hst_s_48h"]

WARNINGS = []       # (message) — missing logs etc., non-fatal
FATALS = []         # (message) — collected, printed, then exit 1


def read_log(run_dir, name):
    """Return log text, or None after a WARNING if it is missing."""
    p = os.path.join(run_dir, name)
    if not os.path.exists(p):
        WARNINGS.append(f"missing run log {name} — its sections degrade "
                        f"to '?' placeholders")
        print(f"WARNING: log missing, skipping its sections: {p}",
              file=sys.stderr)
        return None
    try:
        with open(p) as f:
            return f.read()
    except OSError as e:
        WARNINGS.append(f"unreadable run log {name}: {e}")
        print(f"WARNING: log unreadable ({e}): {p}", file=sys.stderr)
        return None


def nonwhite_ratio(img):
    h = img.convert("L").histogram()
    return 1.0 - h[255] / sum(h)


def verify_png_nonblank(path):
    """exists + size>0 + non-white ratio > NON_WHITE_MIN; returns error
    message or None."""
    if not os.path.exists(path):
        return f"produced PNG missing: {path}"
    if os.path.getsize(path) <= 0:
        return f"produced PNG empty (0 bytes): {path}"
    try:
        with Image.open(path) as im:
            ratio = nonwhite_ratio(im)
    except Exception as e:  # noqa: BLE001 — report, do not traceback
        return f"produced PNG unreadable ({e}): {path}"
    if ratio <= NON_WHITE_MIN:
        return (f"produced PNG is BLANK (non-white ratio {ratio:.5f} "
                f"<= {NON_WHITE_MIN}): {path}")
    return None


def git_head(repo):
    """Actual short HEAD via git, else CLOCK_GIT_HEAD env; None = fail."""
    try:
        r = subprocess.run(["git", "-C", repo, "rev-parse", "--short", "HEAD"],
                           capture_output=True, text=True, timeout=15)
        if r.returncode == 0 and r.stdout.strip():
            return r.stdout.strip()
        print(f"WARNING: git rev-parse failed in {repo}: "
              f"{r.stderr.strip()}", file=sys.stderr)
    except (OSError, subprocess.SubprocessError) as e:
        print(f"WARNING: git rev-parse not runnable ({e})", file=sys.stderr)
    env = os.environ.get("CLOCK_GIT_HEAD", "").strip()
    if env:
        print(f"NOTE: git HEAD from CLOCK_GIT_HEAD env var: {env}",
              file=sys.stderr)
        return env
    return None


def git_dirty(repo):
    try:
        r = subprocess.run(["git", "-C", repo, "status", "--porcelain"],
                           capture_output=True, text=True, timeout=30)
        if r.returncode == 0:
            return str(len(r.stdout.splitlines()))
    except (OSError, subprocess.SubprocessError):
        pass
    return "?"


def state_for(text, tag):
    """EVT STATE fields for a capture tag, {} when the log is missing."""
    if text is None:
        return {}
    for line in text.splitlines():
        if line.startswith("EVT STATE") and f"tag={tag} " in line:
            return dict(kv.split("=", 1) for kv in line.split()[3:]
                        if "=" in kv)
    return {}


def summary_of(text):
    if text is None:
        return "?", "?"
    m = re.search(r"^EVT SUMMARY asserts=(\d+) failed=(\d+)", text, re.M)
    return m.groups() if m else ("?", "?")


def assert_row(logs, name):
    """('PASS'|'**FAIL**', detail) — or ('n/a ...', '—') when unresolvable;
    never silently reports FAIL for a log that is simply absent."""
    any_log = any(t is not None for t in logs.values())
    for text in logs.values():
        if text is None:
            continue
        m = re.search(rf'^EVT ASSERT name={name} ok=(\d+) detail="(.*)"$',
                      text, re.M)
        if m:
            return ("PASS" if m.group(1) == "1" else "**FAIL**"), m.group(2)
    if not any_log:
        return "n/a (no logs)", "—"
    missing = sum(1 for t in logs.values() if t is None)
    if missing:
        return f"(not found; {missing} log(s) missing)", "—"
    return "(not found)", "—"


def main():
    ap = argparse.ArgumentParser(
        description="sensor-history stress screenshot wave + README")
    ap.add_argument("--run", default=DEFAULT_RUN,
                    help=f"input dir with run_*/ PPMs + run_*.log "
                         f"(default {DEFAULT_RUN})")
    ap.add_argument("--out", default=DEFAULT_OUT,
                    help=f"output dir (default {DEFAULT_OUT})")
    ap.add_argument("--repo", default=DEFAULT_REPO,
                    help=f"clock repo for render_proof + git HEAD "
                         f"(default {DEFAULT_REPO})")
    args = ap.parse_args()
    run, out, repo = args.run, args.out, args.repo

    sys.path.insert(0, os.path.join(repo, "scripts", "stress_s20"))
    try:
        import render_proof as rp  # panel() caption helper
    except Exception as e:  # noqa: BLE001
        print(f"ERROR: cannot import render_proof from "
              f"{repo}/scripts/stress_s20: {e}", file=sys.stderr)
        sys.exit(1)

    os.makedirs(out, exist_ok=True)

    # ---- F4(a): pre-scan EVERY PPM input; any missing/unreadable/blank
    # one is a hard error listing all of them.  Zero panels is never a
    # success (the old script printed "MISSING" and continued to a
    # 0-panel README with exit 0).
    missing, blanks = [], []
    images = {}
    for rundir, tag, _out, _t, _h in PANELS:
        ppm = os.path.join(run, rundir, f"{tag}_face.ppm")
        if not os.path.exists(ppm):
            missing.append(ppm)
            continue
        try:
            with Image.open(ppm) as im:
                im.load()
                ratio = nonwhite_ratio(im)
                images[(rundir, tag)] = im.copy()
        except Exception as e:  # noqa: BLE001
            missing.append(f"{ppm} (unreadable: {e})")
            continue
        if ratio <= NON_WHITE_MIN:
            blanks.append(f"{ppm} (non-white ratio {ratio:.5f} "
                          f"<= {NON_WHITE_MIN})")
    if missing:
        print(f"ERROR: {len(missing)} PPM input(s) missing — panels "
              f"NOT rendered:", file=sys.stderr)
        for p in missing:
            print(f"  MISSING: {p}", file=sys.stderr)
    if blanks:
        print(f"ERROR: {len(blanks)} PPM input(s) are BLANK (all-white) — "
              f"panels NOT rendered:", file=sys.stderr)
        for p in blanks:
            print(f"  BLANK: {p}", file=sys.stderr)
    if missing or blanks:
        print(f"render_hist_s28.py: FAIL — {len(missing)} missing, "
              f"{len(blanks)} blank of {len(PANELS)} required PPM inputs "
              f"in {run}", file=sys.stderr)
        sys.exit(1)

    # ---- F4(b): logs are loaded ONCE, guarded; a missing log warns and
    # degrades its section, never an unhandled traceback.
    logs = {name: read_log(run, name) for name in
            ("run_historyday.log", "run_historywarm.log",
             "run_historysparse.log")}

    # ---- render panels -------------------------------------------------
    rows = []
    for rundir, tag, out_name, title, hint in PANELS:
        st = state_for(logs.get(rundir + ".log"), tag)
        sub = (f"local={st.get('local', '?')}  mode={st.get('mode', '?')}  "
               f"screen={st.get('screen', '?')}  —  {hint}")
        # load from the --run path we verified above (the old script
        # called rp.load_face(), which reads render_proof's OWN
        # hardcoded /tmp/stress20 dir — a different directory than the
        # one whose existence it had just checked)
        img = rp.panel(images[(rundir, tag)], title, sub)
        png = os.path.join(out, f"{out_name}.png")
        img.save(png)
        rows.append((f"{out_name}.png", title, sub))
        print("panel", out_name)

    # ---- F4(e): verify EVERY produced PNG exists, is non-empty and
    # non-blank (all-white); fail loudly on any blank panel.
    png_errors = [verify_png_nonblank(os.path.join(out, f"{p[2]}.png"))
                  for p in PANELS]
    png_errors = [e for e in png_errors if e]
    produced = [f for f in os.listdir(out) if f.endswith(".png")]
    if len(produced) != len(PANELS):
        png_errors.append(f"expected {len(PANELS)} PNGs in {out}, "
                          f"found {len(produced)}")

    # ---- README with the caption table ---------------------------------
    d_a, d_f = summary_of(logs.get("run_historyday.log"))
    w_a, w_f = summary_of(logs.get("run_historywarm.log"))
    s_a, s_f = summary_of(logs.get("run_historysparse.log"))
    head = git_head(repo)
    if head is None:
        print("ERROR: cannot resolve git HEAD (git rev-parse failed and "
              "CLOCK_GIT_HEAD is unset) — refusing to hardcode a hash in "
              "the README", file=sys.stderr)
        sys.exit(1)
    dirty = git_dirty(repo)
    md = ["# S24/S28 — sensor-history stress case + screenshot wave",
          "",
          f"Repo: clock @ {head} (resolved via `git rev-parse --short "
          f"HEAD` at render time; dirty files: {dirty}). Harness: "
          "scripts/stress_s20 (real app sources + real LVGL 9.6.0 + "
          "real glTF wallpaper; NEW: main/sensor_history.c + "
          "main/ui_history.c linked in, case 13).",
          f"Rendered: {datetime.now(timezone.utc).isoformat(timespec='seconds')} "
          f"from inputs in `{run}` by scripts/battery/render_hist_s28.py.",
          "",
          "## Screenshot captions", "",
          "| # | PNG | what it shows | state at capture |", "|---|---|---|---|"]
    for i, (fn, title, sub) in enumerate(rows, 1):
        cap = sub.split("  —  ")[0]
        md.append(f"| {i} | `{fn}` | {title} | {cap} |")
    md += ["",
           "## Case 13 assert totals", "",
           f"- historyday (24 h day + store/UI/step-back/storage-fail): "
           f"{d_a} asserts, {d_f} failed",
           f"- historywarm (cold-boot guard + warm backfill): "
           f"{w_a} asserts, {w_f} failed",
           f"- historysparse (48 h/6 h + all-invalid gaps): "
           f"{s_a} asserts, {s_f} failed",
           "", "## Key assertions", "",
           "| assert | ok | detail |", "|---|---|---|"]
    for name in ASSERTS:
        ok, detail = assert_row(logs, name)
        md.append(f"| `{name}` | {ok} | {detail} |")
    if WARNINGS:
        md += ["", "## Notes", ""]
        md += [f"- WARNING: {w}" for w in WARNINGS]
    readme = os.path.join(out, "README.md")
    with open(readme, "w") as f:
        f.write("\n".join(md) + "\n")

    if png_errors:
        print(f"render_hist_s28.py: FAIL — {len(png_errors)} produced-PNG "
              f"verification error(s):", file=sys.stderr)
        for e in png_errors:
            print(f"  ERROR: {e}", file=sys.stderr)
        sys.exit(1)
    print(f"render_hist_s28.py: OK — {len(rows)} panels verified "
          f"non-blank + README -> {out} (warnings: {len(WARNINGS)})")


if __name__ == "__main__":
    main()
