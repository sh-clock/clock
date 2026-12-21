#!/usr/bin/env python3
"""pixel_checks_480x320.py — S3-tester-canvas pixel checks for the host
UI visual harness (P1-2 / audit 2b fix: "close the s3hw geometry blind
spot").

Runs against a render directory produced by:
    ./ui_visual_harness <dir>/snap 480x320
(make -C scripts/host_harness render-s3hw). The full standard page set
is rendered at the S3 tester's ILI9488 ROTATION_90 LOGICAL canvas
(480x320) instead of the P4's 800x480, and every snapshot page was
layout-gated IN the harness (every VISIBLE root object of the active
screen must lie fully inside the canvas — a violation makes the
harness exit non-zero before this script even runs).

Checks (pixel level, this script):
  1. every rendered page is 480x320 (the canvas really took effect)
     and non-blank;
  2. the clock digits are FULLY INSIDE the canvas and not clipped:
     - the night face's digit band is located by ink-row band detection
       and picked as the band nearest the canvas vertical center (the
       time label is the CENTER-aligned widget; the chip grid's solid
       backgrounds out-ink it, so "most ink" would pick the wrong band);
     - its glyph-cluster count must be 8 ("07:30:00" — one cluster per
       glyph, colons included);
     - the digit bbox must clear every canvas edge by >= 8 px (a label
       wider than the canvas would bleed into the border);
  3. the ACTIVE face's whole ink bbox (chips included) clears every
     canvas edge by >= 4 px — nothing is cut at a screen edge;
  4. the statusbar is VISIBLE: the 128x32 module renders 3 text lines
     (GPS / C61+WIFI / ALARM), so each of the three 32-row bands of the
     4x-upscaled PPM must contain ink;
  5. the harness log confirms: the canvas line, zero LAYOUT VIOLATION
     lines, the layout-gate summary (one gated page per PPM except the
     statusbar), and VISUAL HARNESS COMPLETE.

Usage: python3 pixel_checks_480x320.py <render_dir> --log <render_log>
Exit 0 iff all checks pass.
"""
import argparse
import glob
import json
import os
import sys

import numpy as np

CANVAS_W, CANVAS_H = 480, 320
DIGIT_MARGIN = 8      # px the digit bbox must clear each canvas edge
INK_MARGIN = 4        # px the active-face full-ink bbox must clear
BAND_GAP = 8          # blank rows that separate two ink bands
N_TEXT_BANDS = 3      # statusbar text lines (page 4 is empty by design)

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


def ink_bands(mask, gap=BAND_GAP):
    """Maximal runs of ink rows; blank gaps < `gap` rows are merged.
    Returns [(y0, y1_inclusive, n_ink_pixels), ...]."""
    rows = np.where(mask.any(axis=1))[0]
    if len(rows) == 0:
        return []
    bands = []
    start = prev = int(rows[0])
    for r in rows[1:]:
        r = int(r)
        if r - prev > gap:
            bands.append((start, prev))
            start = r
        prev = r
    bands.append((start, prev))
    return [(y0, y1, int(mask[y0:y1 + 1].sum())) for y0, y1 in bands]


def cluster_count(cols_mask):
    """Glyph clusters: runs of consecutive ink columns."""
    c = cols_mask.astype(np.int64)
    return int(np.sum(np.diff(np.concatenate(([0], c, [0]))) == 1))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("render_dir")
    ap.add_argument("--log", default="build/render_480x320.log")
    ap.add_argument("--out", default=None)
    args = ap.parse_args()

    d = args.render_dir
    ppms = sorted(glob.glob(os.path.join(d, "*.ppm")))
    if not ppms:
        print(f"no PPMs in {d}")
        return 1
    names = [os.path.basename(p) for p in ppms]

    # (1) canvas size + non-blank on every page (statusbar is 512x128:
    #     PPM shape is (height, width) = (128, 512) — the axis order of
    #     the original `(512, 128)` want was flipped, so the statusbar
    #     page could never pass; never caught because render-s3hw
    #     segfaulted (F1) from the day this script landed)
    size_ok = True
    nonblank_ok = True
    for n in names:
        img = read_ppm(os.path.join(d, n))
        want = (128, 512) if n == "snap_statusbar.ppm" else (CANVAS_H, CANVAS_W)
        if img.shape[:2] != want:
            size_ok = False
        if int(ink(img).sum()) < 50:
            nonblank_ok = False
    check(size_ok, "every page rendered at the right size "
          "(480x320 canvas / 512x128 statusbar)",
          f"{len(names)} pages: {', '.join(names)}")
    check(nonblank_ok, "every page non-blank (>= 50 ink px)")

    # (2) digits fully inside the canvas, not clipped (night face:
    #     ink bands; the digit band = the one nearest the canvas
    #     vertical center, where the CENTER-aligned time label sits)
    night = read_ppm(os.path.join(d, "snap_night.ppm"))
    nm = ink(night)
    bands = ink_bands(nm)
    check(bool(bands), "night face has ink bands",
          f"{len(bands)} band(s): "
          + ", ".join(f"y{y0}..{y1}({n}px)" for y0, y1, n in bands))
    if bands:
        cy = CANVAS_H / 2.0
        y0, y1, _ = min(bands, key=lambda b: abs((b[0] + b[1]) / 2.0 - cy))
        band = nm[y0:y1 + 1, :]
        cols = band.any(axis=0)
        xs = np.where(cols)[0]
        bx0, bx1 = int(xs.min()), int(xs.max())
        runs = cluster_count(cols)
        check(runs == 8, "digit band glyph clusters == 8 ('07:30:00')",
              f"got {runs}")
        inside = (bx0 >= DIGIT_MARGIN
                  and bx1 <= CANVAS_W - 1 - DIGIT_MARGIN
                  and y0 >= DIGIT_MARGIN
                  and y1 <= CANVAS_H - 1 - DIGIT_MARGIN)
        check(inside,
              "clock digits fully inside the canvas, no clipping "
              f"(>= {DIGIT_MARGIN}px clear of every edge)",
              f"digit bbox x {bx0}..{bx1} (w={bx1 - bx0 + 1}), "
              f"y {y0}..{y1} (h={y1 - y0 + 1}) of {CANVAS_W}x{CANVAS_H}")

    # (3) ACTIVE face: whole-ink bbox (chips included) clears the edges
    #     — nothing is cut at a screen edge. "Ink" here must be
    #     BRIGHT ink (text/buttons), not the raw any-nonzero mask: the
    #     themed screen surface (#131318, sums to 56) legitimately
    #     shows through at the wallpaper object's rounded corners —
    #     a look pinned by the 800x480 goldens themselves (golden
    #     snap_active corners are exactly that surface color), so it
    #     is design, not clipping. A clipping bug would cut the TIME
    #     text, chip text or buttons — all bright (>= 100 channel
    #     sum); the near-black corner surface stays background.
    act = read_ppm(os.path.join(d, "snap_active.ppm"))
    am = act.sum(axis=2) > 100
    ys, xs = np.where(am)
    ok = bool(xs.size) and (int(xs.min()) >= INK_MARGIN
                            and int(xs.max()) <= CANVAS_W - 1 - INK_MARGIN
                            and int(ys.min()) >= INK_MARGIN
                            and int(ys.max()) <= CANVAS_H - 1 - INK_MARGIN)
    check(ok, "active face: no ink touches a canvas edge "
          f"(>= {INK_MARGIN}px clear — nothing cut off)",
          f"bright-ink bbox x {int(xs.min())}..{int(xs.max())}, "
          f"y {int(ys.min())}..{int(ys.max())} of {CANVAS_W}x{CANVAS_H} "
          f"({int(am.sum())} bright px; near-black theme corners excluded)")

    # (4) statusbar visible: 3 text lines -> ink in each of 3 bands
    sb = read_ppm(os.path.join(d, "snap_statusbar.ppm"))
    sbm = ink(sb)
    band_ink = [int(sbm[i * 32:(i + 1) * 32].sum()) for i in range(4)]
    check(all(v >= 40 for v in band_ink[:N_TEXT_BANDS]),
          "statusbar visible: ink in each of the 3 text-line bands",
          f"band ink px = {band_ink}")

    # (5) the harness log: canvas line, no layout violation, gate
    #     summary covers every page, run completed
    log = open(args.log, errors="replace").read()
    check("harness canvas: 480x320" in log, "log says canvas 480x320")
    check("LAYOUT VIOLATION" not in log,
          "log has no LAYOUT VIOLATION line (root objects fit)")
    gated = log.count("layout gate [")
    want_gated = len([n for n in names if n != "snap_statusbar.ppm"])
    check(gated == want_gated,
          "layout gate ran on every rendered page",
          f"{gated} gated, {want_gated} expected (statusbar is not an "
          "LVGL screen)")
    check("0 violation(s)" in log and "VISUAL HARNESS COMPLETE" in log,
          "harness completed with zero layout violations")

    n_pass = sum(1 for c in checks if c["pass"])
    print(f"\n{n_pass}/{len(checks)} checks passed (480x320 canvas)")
    if args.out:
        json.dump(checks, open(args.out, "w"), indent=1)
    return 0 if n_pass == len(checks) else 1


if __name__ == "__main__":
    sys.exit(main())
