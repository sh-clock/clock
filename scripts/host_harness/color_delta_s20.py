#!/usr/bin/env python3
"""color_delta_s20.py — quantify the 24-bit -> 16-bit (RGB565) harness
color delta and build the before/after side-by-side proof pair.

Inputs: two harness render dirs:
  BEFORE: 24-bit renders (LV_COLOR_DEPTH 24, the pre-S20 harness)
  AFTER:  16-bit renders (LV_COLOR_DEPTH 16 = target sdkconfig mirror;
          flush_cb bit-replicates RGB565 -> RGB888 for the PPM)

For each page PPM present in both: max per-channel |diff|, mean |diff|,
% pixels affected (any channel differs), % pixels differing by MORE
than the RGB565 quantization bound (r/b +-4, g +-3 -> per-channel;
i.e. a pixel that 565 round-trip alone cannot explain — a real render
difference from blending at 16-bit precision).

Outputs:
  --pair-active / --pair-settings: side-by-side PNG (800+800+gap x 480
  + caption band) into --out (download/harness_fidelity_s20/).
  --json: full per-page table as JSON into --out.

Usage:
  python3 color_delta_s20.py --before <dir> --after <dir> --out <dir>
"""
import argparse
import json
import os

import numpy as np
from PIL import Image, ImageDraw, ImageFont

PAGES = [
    "snap_active", "snap_night", "snap_calendar", "snap_settings",
    "snap_settings_p2", "snap_settings_p3", "snap_settings_almpick",
    "snap_settings_almcustom", "snap_settings_qr", "snap_alarm",
    "snap_statusbar", "snap_settings_nav", "snap_settings_display",
]

# RGB565 quantization bounds on the 8-bit expand: LVGL truncates
# (x>>3 / x>>2) and the harness expands with bit replication, so a pure
# quantization shifts a channel by at most 7 (r/b) / 3 (g).
QBOUND = np.array([7, 3, 7], dtype=np.int32)


def read_ppm(path):
    raw = open(path, "rb").read()
    parts = raw.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    assert parts[2] == b"255"
    body = parts[3]
    assert len(body) == w * h * 3, (path, len(body), w * h * 3)
    return np.frombuffer(body, dtype=np.uint8).reshape(h, w, 3)


def page_stats(before, after):
    d = np.abs(after.astype(np.int32) - before.astype(np.int32))
    aff = d.sum(axis=2) > 0
    # Classify affected pixels by CAUSE (how LVGL 9.6 renders at 16-bit):
    # (i) pure quantization — after == expand565(before) exactly. LVGL
    #     truncates (x>>3 / x>>2) and the harness flush_cb expands with
    #     bit replication, so this class needs no blend change.
    # (ii) blend-shifted — 565-domain blending (AA glyph edges, opacity
    #      fills): operands quantized BEFORE blending + result truncated,
    #      compound error up to ~2x the quantization step.
    r5 = (before[:, :, 0].astype(np.uint32) >> 3)
    g6 = (before[:, :, 1].astype(np.uint32) >> 2)
    b5 = (before[:, :, 2].astype(np.uint32) >> 3)
    rt = np.stack([(r5 << 3) | (r5 >> 2), (g6 << 2) | (g6 >> 4),
                   (b5 << 3) | (b5 >> 2)], axis=2).astype(np.int32)
    exact_rt = np.all(after == rt, axis=2)
    blend = aff & ~exact_rt
    return {
        "max_channel_diff": int(d.max()),
        "max_pixel_sum_diff": int(d.sum(axis=2).max()),
        "mean_abs_diff": round(float(d.mean()), 4),
        "affected_pct": round(100.0 * aff.mean(), 3),
        "quantized_pct": round(100.0 * (aff & exact_rt).mean(), 3),
        "blend_shifted_pct": round(100.0 * blend.mean(), 3),
        "blend_shifted_px": int(blend.sum()),
        "blend_max_channel_diff": int(d[blend].max()) if blend.any() else 0,
    }


def font(sz, bold=False):
    p = ("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf" if bold
         else "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf")
    return ImageFont.truetype(p, sz)


def side_by_side(before, after, name, stats, out_dir):
    """800x480 each side, caption band; 1:1 pixels (no resize)."""
    GAP, CAP = 24, 64
    W = 800 * 2 + GAP
    H = 480 + CAP
    im = Image.new("RGB", (W, H), (16, 15, 20))
    im.paste(Image.fromarray(before), (0, CAP))
    im.paste(Image.fromarray(after), (800 + GAP, CAP))
    d = ImageDraw.Draw(im)
    f14, f12 = font(14, True), font(12)
    d.text((8, 8), f"BEFORE — host harness LV_COLOR_DEPTH 24 (pre-S20: unquantized)",
           font=f14, fill=(150, 146, 158))
    d.text((800 + GAP + 8, 8), "AFTER — LV_COLOR_DEPTH 16 (RGB565, sdkconfig-mirrored)",
           font=f14, fill=(96, 200, 120))
    d.text((8, 30),
           f"{name}: max ch |d|={stats['max_channel_diff']}  mean |d|="
           f"{stats['mean_abs_diff']}  affected={stats['affected_pct']}%  "
           f"(quantized {stats['quantized_pct']}% + 565-blend "
           f"{stats['blend_shifted_pct']}%, blend max |d|="
           f"{stats['blend_max_channel_diff']})",
           font=f12, fill=(232, 230, 227))
    path = os.path.join(out_dir, f"delta_pair_{name}.png")
    im.save(path)
    return path


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--before", required=True)
    ap.add_argument("--after", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--pair-active", default="snap_active")
    ap.add_argument("--pair-settings", default="snap_settings_p2")
    args = ap.parse_args()

    os.makedirs(args.out, exist_ok=True)
    table = {}
    for n in PAGES:
        b = os.path.join(args.before, n + ".ppm")
        a = os.path.join(args.after, n + ".ppm")
        if not (os.path.isfile(b) and os.path.isfile(a)):
            print(f"skip {n} (missing)")
            continue
        table[n] = page_stats(read_ppm(b), read_ppm(a))

    pairs = []
    for n in (args.pair_active, args.pair_settings):
        if n in table:
            p = side_by_side(read_ppm(os.path.join(args.before, n + ".ppm")),
                             read_ppm(os.path.join(args.after, n + ".ppm")),
                             n, table[n], args.out)
            pairs.append(p)

    with open(os.path.join(args.out, "color_delta_16bit.json"), "w") as f:
        json.dump(table, f, indent=1)

    hdr = (f"{'page':28s} {'maxch':>5s} {'maxsum':>6s} {'mean|d|':>8s} "
           f"{'affect%':>8s} {'quant%':>7s} {'blend%':>7s} {'blmax':>5s}")
    print(hdr)
    print("-" * len(hdr))
    for n, s in table.items():
        print(f"{n:28s} {s['max_channel_diff']:5d} "
              f"{s['max_pixel_sum_diff']:6d} {s['mean_abs_diff']:8.4f} "
              f"{s['affected_pct']:8.2f} {s['quantized_pct']:7.2f} "
              f"{s['blend_shifted_pct']:7.2f} "
              f"{s['blend_max_channel_diff']:5d}")
    print(f"\npairs written: {pairs}")
    print(f"json -> {os.path.join(args.out, 'color_delta_16bit.json')}")


if __name__ == "__main__":
    main()
