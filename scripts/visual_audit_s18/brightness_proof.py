#!/usr/bin/env python3
"""S18 brightness proof — su0303 (BEFORE) vs scfeff (AFTER) mean luma.

Luma definition: Rec.601 on the exact 8-bit RGB the panel shows (the
RGB565 decode): Y = 0.299 R + 0.587 G + 0.114 B, computed per pixel as
float on the 200x120 frames.

BEFORE = the published su0303 render PNGs in
          /home/z/my-project/download/gltf_wallpaper_su0303/ (S16/S17
          renders; byte-identical to a fresh HEAD-515e2ea re-render,
          cross-checked 42/42 before this script ran).
AFTER  = the scfeff render PPMs in /tmp/snap18_work/frames_scfeff/
          (S18 harness render of upload SCFEFF.glb).

NO normalization anywhere: brightness_pair.png pastes the raw frames
upscaled 4x NEAREST (asserted pixel-exact against the source frames),
so both panels are shown at identical exposure.
"""
import json
import os

import numpy as np
from PIL import Image, ImageDraw, ImageFont

OUT = "/home/z/my-project/download/snapshot_s18"
BEFORE_DIR = "/home/z/my-project/download/gltf_wallpaper_su0303"
AFTER_FR = "/tmp/snap18_work/frames_scfeff"
os.makedirs(OUT, exist_ok=True)

W, H = 200, 120
NAMES = [f"frame_{i:04d}" for i in range(40)]

# ---- fonts ---------------------------------------------------------------
def font(sz, bold=False):
    p = ("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf" if bold
         else "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf")
    return ImageFont.truetype(p, sz)

F12, F14, F16B, F20B = font(12), font(14), font(16, True), font(20, True)
INK, PAPER, MUTED = (232, 230, 227), (16, 15, 20), (150, 146, 158)
GREEN, ORANGE = (96, 200, 120), (255, 181, 107)

def read_ppm(path):
    raw = open(path, "rb").read()
    assert raw[:15] == b"P6\n200 120\n255\n"
    return np.frombuffer(raw[15:], dtype=np.uint8).reshape(H, W, 3)

def luma(img):
    """Rec.601 luma on the exact 8-bit decode the panel shows."""
    f = img.astype(np.float64)
    return 0.299 * f[:, :, 0] + 0.587 * f[:, :, 1] + 0.114 * f[:, :, 2]

before = {n: np.array(Image.open(f"{BEFORE_DIR}/{n}.png").convert("RGB"))
          for n in NAMES}
after = {n: read_ppm(f"{AFTER_FR}/{n}.ppm") for n in NAMES}
for n in NAMES:
    assert before[n].shape == (H, W, 3) and after[n].shape == (H, W, 3)

# ---- 1. the numbers -------------------------------------------------------
def pct(vals, q):
    return float(np.percentile(np.asarray(vals), q))

def frame_block(frames):
    rows, allY, nbY = [], [], []
    for n in NAMES:
        Y = luma(frames[n]).ravel()
        m = float(Y.mean())
        nb = Y[Y > 0.0]
        rows.append({"frame": n, "t_s": round(int(n[6:]) * 0.5, 1),
                     "mean_luma": round(m, 2),
                     "nonblack_mean_luma": round(float(nb.mean()), 2),
                     "p50_luma": round(float(np.median(Y)), 1),
                     "p95_luma": round(pct(Y, 95), 1)})
        allY.append(Y)
        nbY.append(nb)
    A = np.concatenate(allY)
    NB = np.concatenate(nbY)
    return rows, A, NB

b_rows, b_all, b_nb = frame_block(before)
a_rows, a_all, a_nb = frame_block(after)

PCTS = [1, 5, 10, 25, 50, 75, 90, 95, 99]
b_mean = float(np.concatenate([luma(before[n]).ravel() for n in NAMES]).mean())
a_mean = float(np.concatenate([luma(after[n]).ravel() for n in NAMES]).mean())
ratio = a_mean / b_mean

b_nbm, a_nbm = float(b_nb.mean()), float(a_nb.mean())
table = {
    "definition": "Y = 0.299R + 0.587G + 0.114B on the exact 8-bit RGB565 decode (the values the 200x120 panel layer shows)",
    "before_asset": "su0303 (S16/S17 published renders, download/gltf_wallpaper_su0303; byte-identical to fresh HEAD-515e2ea render)",
    "after_asset": "scfeff (S18 harness render of upload SCFEFF.glb, /tmp/snap18_work/frames_scfeff)",
    "per_frame_mean_luma": {
        "before": [r["mean_luma"] for r in b_rows],
        "after": [r["mean_luma"] for r in a_rows],
    },
    "aggregate_all_pixels_40_frames_960000_px": {
        "before": {"mean": round(b_mean, 2),
                   "percentiles": {f"p{q}": round(pct(b_all, q), 1) for q in PCTS},
                   "nonblack_mean": round(b_nbm, 2),
                   "nonblack_percentiles": {f"p{q}": round(pct(b_nb, q), 1) for q in PCTS}},
        "after": {"mean": round(a_mean, 2),
                  "percentiles": {f"p{q}": round(pct(a_all, q), 1) for q in PCTS},
                  "nonblack_mean": round(a_nbm, 2),
                  "nonblack_percentiles": {f"p{q}": round(pct(a_nb, q), 1) for q in PCTS}},
        "delta": {
            "mean_luma_before": round(b_mean, 2),
            "mean_luma_after": round(a_mean, 2),
            "ratio_after_over_before": round(ratio, 2),
            "abs_gain": round(a_mean - b_mean, 2),
            "nonblack_mean_ratio": round(a_nbm / b_nbm, 2),
        },
    },
    "per_frame_before": b_rows,
    "per_frame_after": a_rows,
}
with open(f"{OUT}/luma_table.json", "w") as f:
    json.dump(table, f, indent=1)

print(f"BEFORE su0303 mean luma (all px, 40 frames): {b_mean:.2f}")
print(f"AFTER  scfeff mean luma (all px, 40 frames): {a_mean:.2f}")
print(f"ratio: {ratio:.2f}x  ({b_mean:.1f} -> {a_mean:.1f}, +{a_mean-b_mean:.1f})")
print(f"non-black mean luma: {b_nbm:.2f} -> {a_nbm:.2f} ({a_nbm/b_nbm:.2f}x)")
for q in PCTS:
    print(f"  p{q:02d}: {pct(b_all, q):6.1f} -> {pct(a_all, q):6.1f}")

# ---- 2. brightness_pair.png — raw frames, 4x NEAREST, identical exposure --
Z = 4
PW, PH = W * Z, H * Z          # 800x480 panels
GAP, M = 24, 20
HDR, ROWG = 30, 14
cols = [("BEFORE — su0303 wallpaper (S16/S17 published render)", MUTED, before),
        ("AFTER — scfeff wallpaper (S18 harness render)", GREEN, after)]
show = ["frame_0000", "frame_0020"]
ZW = M * 2 + PW * 2 + GAP
ZH = 40 + 2 * (HDR + PH + 26) + ROWG + M + 24
img = Image.new("RGB", (ZW, ZH), PAPER)
d = ImageDraw.Draw(img)
d.text((M, 12), "BRIGHTNESS PROOF — same clock wallpaper pipeline, raw frames at IDENTICAL exposure (no normalization: 4x NEAREST upscale only)",
       font=F16B, fill=INK)
d.text((M, 30), f"mean luma per frame (Rec.601, all 24000 px): su0303 {b_mean:.1f} -> scfeff {a_mean:.1f} = {ratio:.2f}x brighter", font=F14, fill=ORANGE)
y0 = 46
for r, fr in enumerate(show):
    t = int(fr[6:]) * 0.5
    for c, (title, col, src) in enumerate(cols):
        x0 = M + c * (PW + GAP)
        yy = y0 + r * (HDR + PH + 26 + ROWG)
        Y = luma(src[fr])
        panel = Image.fromarray(src[fr]).resize((PW, PH), Image.NEAREST)
        # assertion: the panel is EXACTLY the raw frame 4x-nearest — no touch-up
        assert np.array_equal(
            np.asarray(panel),
            np.kron(np.asarray(src[fr]), np.ones((Z, Z, 1), dtype=np.uint8))), fr
        img.paste(panel, (x0, yy + HDR))
        d.rectangle([x0, yy + HDR, x0 + PW - 1, yy + HDR + PH - 1], outline=(70, 66, 76))
        d.text((x0, yy), f"{title}   {fr} (t={t:.1f}s)", font=F14, fill=col)
        d.text((x0, yy + HDR + PH + 4),
               f"mean luma {Y.mean():.1f} / 255   non-black {100.0*(src[fr].sum(axis=2)>0).mean():.1f}%",
               font=F12, fill=MUTED)
img.save(f"{OUT}/brightness_pair.png")
print("brightness_pair.png saved", img.size)

# ---- 3. luma_histogram_comparison.png (matplotlib) ------------------------
import matplotlib
matplotlib.use("Agg")
import matplotlib.font_manager as fm
fm.fontManager.addfont("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf")
fm.fontManager.addfont("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf")
import matplotlib.pyplot as plt
plt.rcParams["font.sans-serif"] = ["DejaVu Sans"]
plt.rcParams["axes.unicode_minus"] = False

fig, axes = plt.subplots(2, 2, figsize=(11.5, 7.4), constrained_layout=True,
                         gridspec_kw={"height_ratios": [1.15, 1.0]})
fig.suptitle("S18 luma comparison — su0303 (BEFORE) vs scfeff (AFTER), "
             "all 960,000 px of the 40-frame orbit", fontsize=13,
             fontweight="bold", color="#E8E6E3")

ax = axes[0, 0]
ax.set_facecolor("#100F14")
for name, arr, col in [("su0303 (BEFORE)", b_all, "#96929E"),
                       ("scfeff (AFTER)", a_all, "#60C878")]:
    ax.hist(arr, bins=64, range=(0, 255), histtype="step", lw=2.0,
            color=col, label=f"{name}: mean {arr.mean():.1f}")
ax.set_title("luma histogram, ALL pixels (40 frames pooled)", fontsize=10)
ax.set_xlabel("Rec.601 luma (0..255, exact RGB565 decode)")
ax.set_ylabel("pixels")
ax.legend(fontsize=9)
ax.set_yscale("log")

ax = axes[0, 1]
ax.set_facecolor("#100F14")
for name, arr, col in [("su0303 (BEFORE)", b_nb, "#96929E"),
                       ("scfeff (AFTER)", a_nb, "#60C878")]:
    ax.hist(arr, bins=64, range=(0, 255), histtype="step", lw=2.0,
            color=col, label=f"{name}: mean {arr.mean():.1f}")
ax.set_title("luma histogram, NON-BLACK pixels only", fontsize=10)
ax.set_xlabel("Rec.601 luma (0..255)")
ax.set_ylabel("pixels")
ax.legend(fontsize=9)

ax = axes[1, 0]
ax.set_facecolor("#100F14")
ax.plot([r["t_s"] for r in b_rows], [r["mean_luma"] for r in b_rows],
        "-o", ms=3.5, color="#96929E", label=f"su0303 (BEFORE), avg {b_mean:.1f}")
ax.plot([r["t_s"] for r in a_rows], [r["mean_luma"] for r in a_rows],
        "-o", ms=3.5, color="#60C878", label=f"scfeff (AFTER), avg {a_mean:.1f}")
ax.set_title("per-frame mean luma across the 20 s orbit", fontsize=10)
ax.set_xlabel("t (s)   [one 20 s camera revolution, 40 frames @ 2 fps]")
ax.set_ylabel("mean luma / 255")
ax.set_ylim(0, 100)
ax.legend(fontsize=9)

ax = axes[1, 1]
ax.set_facecolor("#100F14")
ax.axis("off")
rows = [("percentile", "su0303", "scfeff", "ratio")]
for q in [1, 5, 25, 50, 75, 95, 99]:
    bv, av = pct(b_all, q), pct(a_all, q)
    rows.append((f"p{q}", f"{bv:.1f}", f"{av:.1f}",
                 f"{av / bv:.2f}x" if bv > 0 else "-"))
rows.append(("mean", f"{b_mean:.1f}", f"{a_mean:.1f}", f"{ratio:.2f}x"))
rows.append(("non-black mean", f"{b_nbm:.1f}", f"{a_nbm:.1f}",
             f"{a_nbm / b_nbm:.2f}x"))
tab = ax.table(cellText=rows[1:], colLabels=rows[0], loc="center",
               cellLoc="center")
tab.auto_set_font_size(False)
tab.set_fontsize(9)
for (i, j), cell in tab.get_celld().items():
    cell.set_facecolor("#1A1920" if i else "#26242E")
    cell.set_edgecolor("#33303A")
    if i == 0:
        cell.set_text_props(color="#E8E6E3", fontweight="bold")
    elif j == 3:
        cell.set_text_props(color="#60C878")
ax.set_title("luma percentiles (all pixels, 40 frames pooled)", fontsize=10)
fig.savefig(f"{OUT}/luma_histogram_comparison.png", dpi=110,
            facecolor="#100F14")
print("luma_histogram_comparison.png saved")
