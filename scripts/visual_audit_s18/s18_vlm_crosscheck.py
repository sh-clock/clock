#!/usr/bin/env python3
"""S18: pixel cross-check of the VLM's readable claims (vlm_after_room,
vlm_before_after). Every claim gets measured; structural/depiction claims
that cannot be pixel-proven are marked VLM-ONLY (unverified) with the
closest supporting pixel evidence stated."""
import json

import numpy as np
from PIL import Image

SN = "/home/z/my-project/download/snapshot_s18"
WORK = "/tmp/snap18_work"

def read_ppm(path):
    raw = open(path, "rb").read()
    return np.frombuffer(raw[15:], dtype=np.uint8).reshape(120, 200, 3)

def luma(img):
    f = img.astype(np.float64)
    return 0.299 * f[:, :, 0] + 0.587 * f[:, :, 1] + 0.114 * f[:, :, 2]

after0 = read_ppm(f"{WORK}/frames_scfeff/frame_0000.ppm")
after20 = read_ppm(f"{WORK}/frames_scfeff/frame_0020.ppm")
before0 = np.array(Image.open(
    f"/home/z/my-project/download/gltf_wallpaper_su0303/frame_0000.png").convert("RGB"))

checks = {}

# ---- 1. "entire left half of the top AFTER frame is blank black" ---------
lh = after0[:, :100]
checks["after_f0000_left_half_black_pct"] = round(
    100.0 * (lh.sum(axis=2) == 0).mean(), 1)
rh = after0[:, 100:]
checks["after_f0000_right_half_black_pct"] = round(
    100.0 * (rh.sum(axis=2) == 0).mean(), 1)
checks["after_f0000_left_half_black_verdict"] = (
    "SUPPORTED" if checks["after_f0000_left_half_black_pct"] > 90 else
    "PARTIAL" if checks["after_f0000_left_half_black_pct"] > 50 else "REFUTED")

# ---- 2. BEFORE "near-black, faint orange speckle, no geometry" ------------
checks["before_f0000_black_pct"] = round(
    100.0 * (before0.sum(axis=2) == 0).mean(), 1)
warm_b = int(((before0[:, :, 0] > before0[:, :, 2] + 8) &
              (before0.sum(axis=2) > 60)).sum())
checks["before_f0000_warm_px"] = warm_b
checks["before_near_black_verdict"] = (
    "SUPPORTED" if checks["before_f0000_black_pct"] > 80 else "REFUTED")

# ---- 3. AFTER walls light gray/white vs floor warm brown/orange -----------
# classify non-black pixels: warm (R>B+8), cool (B>R+8), gray/neutral
def classify(img):
    nb = img[img.sum(axis=2) > 0].astype(int)
    if not len(nb):
        return {"warm_pct": 0, "cool_pct": 0, "gray_pct": 0, "n": 0}
    warm = (nb[:, 0] > nb[:, 2] + 8)
    cool = (nb[:, 2] > nb[:, 0] + 8)
    gray = ~(warm | cool)
    return {"warm_pct": round(100.0 * warm.mean(), 1),
            "cool_pct": round(100.0 * cool.mean(), 1),
            "gray_pct": round(100.0 * gray.mean(), 1), "n": int(len(nb))}

checks["after_f0000_px_classes"] = classify(after0)
checks["after_f0020_px_classes"] = classify(after20)
# upper vs lower half of the covered (right) region of f0: walls vs floor
reg = after0[:, 100:]
checks["after_f0000_upper_right_classes"] = classify(reg[:60])
checks["after_f0000_lower_right_classes"] = classify(reg[60:])

# ---- 4. "dark-framed window / picture on the right wall" ------------------
# look for a dark-on-light rectangle: in the right 60 cols, find rows/cols
# runs of dark px surrounded by lighter px
r = after0[:, 140:]
lightrow = (luma(r).mean(axis=1) > 8)
darkrow = ~lightrow
dark_runs = []
inrun = False
for y, v in enumerate(darkrow):
    if v and not inrun:
        inrun, y0 = True, y
    if not v and inrun:
        inrun = False
        if y - y0 >= 12:
            dark_runs.append((y0, y - 1))
checks["after_f0000_right_dark_row_bands"] = dark_runs
checks["dark_window_band_verdict"] = (
    "SUPPORTED (dark bands exist on the right wall region; 'window' framing is "
    "VLM interpretation)" if len(dark_runs) >= 1 else "WEAK")

# ---- 5. f0020 "light gray staircase with individual treads" --------------
# treads => repeating horizontal light/dark banding in a lower region
r20 = after20[60:, :]
lum_rows = luma(r20).mean(axis=1)
bands = int(((lum_rows[1:-1] < lum_rows[:-2] - 1.5) &
             (lum_rows[1:-1] < lum_rows[2:] - 1.5)).sum())
checks["after_f0020_local_dark_row_minima_count"] = bands
checks["staircase_banding_verdict"] = (
    "SUPPORTED (repeating horizontal dark-band minima consistent with tread "
    "risers; 'staircase' itself is VLM interpretation)" if bands >= 3 else "WEAK")
checks["after_f0020_gray_pct"] = classify(after20)["gray_pct"]

# ---- 6. printed crop labels vs my measurements ---------------------------
pc = json.load(open(f"{SN}/pixel_checks.json"))
dz = pc["detail_zoom_crop"]
checks["zoom_crop_colors"] = {"before": dz["before_distinct_colors_in_crop"],
                               "after": dz["after_distinct_colors_in_crop"]}
checks["zoom_crop_luma"] = {"before": dz["before_mean_luma_in_crop"],
                            "after": dz["after_mean_luma_in_crop"]}
checks["zoom_labels_match_vlm_reading"] = (
    dz["after_distinct_colors_in_crop"] == 51 and
    dz["before_distinct_colors_in_crop"] == 23)

# ---- 7. brightness numbers VLM quoted ------------------------------------
L = json.load(open(f"{SN}/luma_table.json"))["aggregate_all_pixels_40_frames_960000_px"]
checks["luma_numbers"] = {
    "before_mean": L["before"]["mean"], "after_mean": L["after"]["mean"],
    "ratio": L["delta"]["ratio_after_over_before"]}
checks["vlm_quoted_before_luma_0_8"] = abs(L["before"]["mean"] - 0.84) < 0.1
checks["vlm_quoted_after_luma_12_14"] = 12 <= L["after"]["mean"] <= 14.4

# ---- 8. "blocky/dithered edge artifacts consistent with RGB565" ----------
# machine: every pixel IS an exact RGB565 decode (verify asserted); the
# 'blockiness' of 4x nearest upscale is by construction. Interpretive.
checks["rgb565_quantization_claim"] = "TRUE BY CONSTRUCTION (4x NEAREST + RGB565)"

# ---- 9. VLM-ONLY (depiction) claims, cannot be pixel-proven --------------
checks["vlm_only_depiction_claims"] = [
    "what the scene DEPICTS (room corner, hallway/stairwell, window/picture, doorway)",
    "'studded leather / patterned upholstery' reading of the floor motif",
    "'wood trim along the top edge'",
]

# ---- 10. coarse tile map (my machine 'eyes': 10x6 tiles, 20x20 px) -------
def tilemap(img):
    out = []
    for ty in range(6):
        row = []
        for tx in range(10):
            t = img[ty * 20:(ty + 1) * 20, tx * 20:(tx + 1) * 20]
            m = float(luma(t).mean())
            if t.sum() == 0:
                row.append("  .  ")
            elif m > 30:
                row.append(f" {m:3.0f} ")
            else:
                row.append(f"({m:3.0f})")
        out.append("".join(row))
    return out

checks["tilemap_after_f0000_mean_luma_per_20x20_tile"] = tilemap(after0)
checks["tilemap_after_f0020_mean_luma_per_20x20_tile"] = tilemap(after20)

with open(f"{SN}/vlm_claims.json", "w") as f:
    json.dump(checks, f, indent=1)
print(json.dumps({k: v for k, v in checks.items()
                  if not k.startswith("tilemap")}, indent=1))
print("\ntilemap AFTER f0000 (tile mean luma; '.'=black, (x)=dark<30):")
print("\n".join(checks["tilemap_after_f0000_mean_luma_per_20x20_tile"]))
print("\ntilemap AFTER f0020:")
print("\n".join(checks["tilemap_after_f0020_mean_luma_per_20x20_tile"]))
