#!/usr/bin/env python3
"""pixel_checks_faults.py — honest-degraded-state pixel checks for the
sensor-fault scenario of the host UI visual harness (P1-3 / audit 2c
fix: "disconnected sensors render the honest disconnected state, no
fake data").

Runs against the directory produced by:
    ./ui_visual_harness <dir>/snap 800x480 faults
(make -C scripts/host_harness render-faults). The scenario ran the
REAL main/sensors_sim.c poll path with three injected faults (SCD30
DISCONNECTED + LD6003 TIMEOUT + GPS DISCONNECTED), asserted the honest
snapshot flags + "----" chips in C, and rendered:

    snap_faults_baseline.ppm      happy-path face (all sensors live)
    snap_faults_face.ppm          faulted face
    snap_faults_statusbar_ok.ppm  statusbar with the live snapshot
    snap_faults_statusbar.ppm      statusbar with the faulted snapshot

Checks (pixel level, this script):
  1. all four PPMs exist at 800x480 and are non-blank;
  2. NO FAKE DATA on the face: the classic-layout chip column
     (x 660..788, y 8..208 — the top-right sensor chips) DIFFERS
     between baseline and fault renders (the live "618ppm"-style
     values are replaced by "----"), every one of the four chip rows
     changed, and the fault render still contains ink in the box
     (the chips themselves did not disappear). NOTE: this compares
     the ACTUAL RGB pixels — an ink-mask (any-nonzero) diff is
     vacuous here because the chip cards' non-black background makes
     every pixel "ink" in both renders (the original F2 failure was
     the check, not the product);
  3. statusbar honesty, band-exact: line 1 (page 0 = the GPS line)
     CHANGES between the two statusbar renders (live "GPS:xx% +-ym"
     -> "GPS:---- (disconn)"), while lines 2 and 3 (C61/WIFI and the
     ALARM countdown — derived from st, not the faulted sensors) stay
     IDENTICAL: only the honest GPS degradation changed, nothing else
     fabricated;
  4. the harness log: every fault-assert PASS (zero FAIL lines), the
     "fault assertions: 0 failure(s)" summary, chip texts before the
     faults carry live values (no "----"), all four chips with the
     faults read "----", all four chips AFTER the faults clear read
     live values again (no latched "----"), no LAYOUT VIOLATION, and
     the run completed.

Usage: python3 pixel_checks_faults.py <render_dir> --log <render_log>
Exit 0 iff all checks pass.
"""
import argparse
import json
import os
import sys

import numpy as np

CANVAS_W, CANVAS_H = 800, 480
# classic (>=800x480) clock-face sensor chips: 128x44 at x 660..788,
# y = 8 + i*52, i = 0..3  ->  the whole top-right chip column
CHIP_BOX = (8, 660, 209, 789)      # (y0, x0, y1_excl, x1_excl)
SB_H = 128                         # statusbar PPM (512x128, 4x upscale)
PAGES = 4                          # 128x32 = 4 GDDRAM pages

checks = []


def check(ok, what, detail=""):
    checks.append({"pass": bool(ok), "what": what, "detail": detail})
    print(f"{'PASS' if ok else 'FAIL'}: {what}"
          + (f" [{detail}]" if detail else ""))
    return ok


def read_ppm(path):
    raw = open(path, "rb").read()
    parts = raw.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    assert parts[2] == b"255", path
    body = parts[3]
    assert len(body) == w * h * 3, (path, len(body), w * h * 3)
    return np.frombuffer(body, dtype=np.uint8).reshape(h, w, 3)


def ink(img):
    return img.sum(axis=2) > 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("render_dir")
    ap.add_argument("--log", default="build/render_faults.log")
    ap.add_argument("--out", default=None)
    args = ap.parse_args()
    d = args.render_dir

    pages = ["snap_faults_baseline.ppm", "snap_faults_face.ppm",
             "snap_faults_statusbar_ok.ppm", "snap_faults_statusbar.ppm"]
    missing = [n for n in pages if not os.path.isfile(os.path.join(d, n))]
    if missing:
        print("missing PPM(s): " + ", ".join(missing))
        return 1

    # (1) size + non-blank
    imgs = {n: read_ppm(os.path.join(d, n)) for n in pages[:2]}
    sb_ok = read_ppm(os.path.join(d, pages[2]))
    sb_bad = read_ppm(os.path.join(d, pages[3]))
    check(all(imgs[n].shape[:2] == (CANVAS_H, CANVAS_W) for n in imgs)
          and sb_ok.shape[:2] == (128, 512) and sb_bad.shape[:2] == (128, 512),
          "all four PPMs at the expected size (800x480 / 512x128)")
    check(all(int(ink(imgs[n]).sum()) >= 50 for n in imgs)
          and int(ink(sb_ok).sum()) >= 50 and int(ink(sb_bad).sum()) >= 50,
          "all four PPMs non-blank")

    # (2) no fake data on the face: the chip column changes baseline ->
    #     fault (values replaced by "----") but keeps rendering
    #     IMPORTANT: compare the ACTUAL RGB pixels, NOT ink() masks.
    #     The ink mask (any channel > 0) is degenerate in the chip box:
    #     the M3 chip cards are filled with the non-black surface
    #     color (ui_style_chip: bg = palette surface 0x1D1B20), so
    #     every pixel of the box is "ink" in BOTH renders and an
    #     ink-mask diff is identically 0 no matter what the chips say
    #     (the F2 audit failure: the product rendered "----" fine —
    #     the check itself was vacuous). A true RGB comparison is the
    #     honest test and catches the text change.
    y0, x0, y1, x1 = CHIP_BOX
    chip_ok = imgs["snap_faults_baseline.ppm"][y0:y1, x0:x1]
    chip_bad = imgs["snap_faults_face.ppm"][y0:y1, x0:x1]
    ndiff = int((chip_ok != chip_bad).any(axis=2).sum())
    per_row = [int((chip_ok[i * 52:i * 52 + 44] != chip_bad[i * 52:i * 52 + 44])
                   .any(axis=2).sum()) for i in range(4)]
    check(ndiff >= 200,
          "chip column differs baseline vs fault (live values -> '----')",
          f"{ndiff} differing px in the chip box (per chip row: {per_row})")
    check(all(r > 0 for r in per_row),
          "EVERY chip row changed (all four live values -> '----')",
          f"per chip row: {per_row}")
    check(int(ink(imgs["snap_faults_face.ppm"][y0:y1, x0:x1]).sum()) >= 200,
          "chips still render with faults (ink present, not blanked)",
          f"{int(ink(imgs['snap_faults_face.ppm'][y0:y1, x0:x1]).sum())} ink px")

    # (3) statusbar honesty, band-exact: page 0 (GPS) changes; pages
    #     1-2 (C61/WIFI, ALARM countdown) identical
    okm, badm = ink(sb_ok), ink(sb_bad)
    band_rows = SB_H // PAGES          # 32 PPM rows per GDDRAM page
    diffs = [int((okm[p * band_rows:(p + 1) * band_rows]
                  != badm[p * band_rows:(p + 1) * band_rows]).sum())
             for p in range(PAGES)]
    check(diffs[0] >= 20,
          "statusbar GPS line changes to the honest disconnected state",
          f"page-0 diff px = {diffs[0]}")
    check(diffs[1] == 0 and diffs[2] == 0,
          "statusbar C61/WIFI + ALARM lines IDENTICAL "
          "(nothing else fabricated)",
          f"page diffs = {diffs} (page 3 empty by design)")

    # (4) harness log: the C-side fault asserts all passed, chip texts
    #     honest before/with faults, layout gate clean, run complete
    log = open(args.log, errors="replace").read()
    check("fault-assert: FAIL" not in log,
          "log has no failed fault assertion")
    check("fault assertions: 0 failure(s)" in log,
          "C-side fault assertion summary: 0 failures")
    before = [ln for ln in log.splitlines()
              if ln.startswith("chips before faults:")]
    after = [ln for ln in log.splitlines()
             if ln.startswith("chips with faults:")]
    check(len(before) == 4 and all("----" not in ln for ln in before),
          "chips BEFORE faults: 4 live values, no '----' placeholder",
          "; ".join(ln.split('"')[1] if '"' in ln else ln for ln in before))
    check(len(after) == 4 and all("----" in ln for ln in after),
          "chips WITH faults: all four honest '----'",
          "; ".join(ln.split('"')[1] if '"' in ln else ln for ln in after))
    recovered = [ln for ln in log.splitlines()
                 if ln.startswith("chips after recovery:")]
    check(len(recovered) == 4 and all("----" not in ln for ln in recovered),
          "chips AFTER faults cleared: live values again (no latched '----')",
          "; ".join(ln.split('"')[1] if '"' in ln else ln for ln in recovered))
    check("harness canvas: 800x480 (fault scenario)" in log,
          "log says canvas 800x480 fault scenario")
    check("LAYOUT VIOLATION" not in log
          and "0 violation(s)" in log
          and "VISUAL HARNESS COMPLETE" in log,
          "layout gate clean + run complete")

    n_pass = sum(1 for c in checks if c["pass"])
    print(f"\n{n_pass}/{len(checks)} checks passed (fault scenario)")
    if args.out:
        json.dump(checks, open(args.out, "w"), indent=1)
    return 0 if n_pass == len(checks) else 1


if __name__ == "__main__":
    sys.exit(main())
