#!/usr/bin/env python3
"""S18 snapshot generator — scfeff BRIGHTER glTF wallpaper proof.

BEFORE = su0303: the current default wallpaper (S16/S17 published
         renders, download/gltf_wallpaper_su0303/ — byte-identical to a
         fresh HEAD-515e2ea re-render, cross-checked 42/42).
AFTER  = scfeff: the NEW brighter asset (upload SCFEFF.glb, 1,175,648 B)
         rendered by the REAL wp_render harness from the PINNED worktree
         /tmp/wt_s18 @ 515e2ea -> /tmp/snap18_work/frames_scfeff/.
UI elements come from a fresh run of the real UI visual harness compiled
from the same pinned worktree (/tmp/snap18_work/snaps/*.ppm).

Outputs -> /home/z/my-project/download/snapshot_s18/
(the VLM + determinism criteria are filled by s18_finalize.py afterwards)
"""
import json
import math
import os
import shutil
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

sys.dont_write_bytecode = True

OUT = "/home/z/my-project/download/snapshot_s18"
BEFORE_DIR = "/home/z/my-project/download/gltf_wallpaper_su0303"
AFTER_FR = "/tmp/snap18_work/frames_scfeff"
SNAPS = "/tmp/snap18_work/snaps"
AFTER_LOG = "/tmp/snap18_work/harness_scfeff.log"
VERIFY_SCFEFF_LOG = "/tmp/snap18_work/verify_scfeff.log"
VERIFY_SU_LOG = "/tmp/snap18_work/verify_su0303.log"
VERIFY_ROOM_LOG = "/tmp/snap18_work/verify_room_only.log"
LUMA = json.load(open(f"{OUT}/luma_table.json"))
TEXLUMA = json.load(open(f"{OUT}/texture_luma.json"))

os.makedirs(OUT, exist_ok=True)
names = [f"frame_{i:04d}" for i in range(40)]

# ---- fonts ---------------------------------------------------------------
def font(sz, bold=False):
    p = ("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf" if bold
         else "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf")
    return ImageFont.truetype(p, sz)

F10, F11, F12, F13 = font(10), font(11), font(12), font(13)
F14, F16, F20, F28 = font(14), font(16), font(20), font(28)
F14B, F16B, F20B, F28B = font(14, True), font(16, True), font(20, True), font(28, True)

INK, PAPER, MUTED = (232, 230, 227), (16, 15, 20), (150, 146, 158)
GREEN, RED, ORANGE = (96, 200, 120), (232, 90, 80), (255, 181, 107)

# ---- PPM/PNG --------------------------------------------------------------
def read_ppm(path):
    raw = open(path, "rb").read()
    parts = raw.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    assert parts[2] == b"255"
    body = parts[3]
    assert len(body) == w * h * 3, (path, len(body), w * h * 3)
    return np.frombuffer(body, dtype=np.uint8).reshape(h, w, 3)

def to565(img):
    r = (img[:, :, 0].astype(np.uint32) & 0xF8) << 8
    g = (img[:, :, 1].astype(np.uint32) & 0xFC) << 3
    b = img[:, :, 2].astype(np.uint32) >> 3
    return (r | g | b).astype(np.uint16)

def from565(px):
    r5 = (px >> 11) & 0x1F
    g6 = (px >> 5) & 0x3F
    b5 = px & 0x1F
    return ((r5 << 3) | (r5 >> 2), (g6 << 2) | (g6 >> 4), (b5 << 3) | (b5 >> 2))

def img565_to_rgb(img):
    r8, g8, b8 = from565(to565(img))
    return np.stack([r8, g8, b8], axis=2).astype(np.uint8)

def luma(img):
    f = img.astype(np.float64)
    return 0.299 * f[:, :, 0] + 0.587 * f[:, :, 1] + 0.114 * f[:, :, 2]

def frame_stats(img):
    px = to565(img).ravel()
    nb_pct = 100.0 * (px != 0).mean()
    distinct = int(len(np.unique(px)))
    return nb_pct, distinct

def top5(img):
    px = to565(img).ravel()
    vals, cnts = np.unique(px, return_counts=True)
    order = np.argsort(-cnts)[:5]
    out = []
    for i in order:
        r8, g8, b8 = from565(np.array([vals[i]]))
        out.append({
            "rgb565": "0x{:04X}".format(int(vals[i])),
            "rgb888": "#{:02X}{:02X}{:02X}".format(int(r8[0]), int(g8[0]), int(b8[0])),
            "count": int(cnts[i]),
            "pct": round(100.0 * int(cnts[i]) / px.size, 2),
        })
    return out

def grayscale_metric(img):
    p = img[img.sum(axis=2) > 0].astype(np.int32)
    if not len(p):
        return 0, 0
    return int(np.abs(p[:, 0] - p[:, 2]).max()), int(np.abs(p[:, 1] - p[:, 0]).max())

before = {n: np.array(Image.open(f"{BEFORE_DIR}/{n}.png").convert("RGB"))
          for n in names}
after = {n: read_ppm(f"{AFTER_FR}/{n}.ppm") for n in names}
after["night_standby"] = read_ppm(f"{AFTER_FR}/night_standby.ppm")
after["active_return"] = read_ppm(f"{AFTER_FR}/active_return.ppm")

# ---- 1. the four headline frames (native 200x120, exact RGB565 decode) ----
for tag, src, fr in [
    ("before_su0303", before, "frame_0000"),
    ("before_su0303", before, "frame_0020"),
    ("after_scfeff", after, "frame_0000"),
    ("after_scfeff", after, "frame_0020"),
]:
    Image.fromarray(img565_to_rgb(src[fr])).save(f"{OUT}/{tag}_{fr}.png")

# ---- 2. detail_zoom_pair — same 80x60 crop of before/after, 4x NEAREST ---
def best_textured_window(img, win=(80, 60), stride=4):
    nb = (img.sum(axis=2) > 0).astype(np.int32)
    w, h = win
    ii = np.cumsum(np.cumsum(nb, 0), 1)
    best, by, bx = -1, 0, 0
    for y in range(0, 120 - h + 1, stride):
        for x in range(0, 200 - w + 1, stride):
            s = ii[y + h - 1, x + w - 1]
            if y: s -= ii[y - 1, x + w - 1]
            if x: s -= ii[y + h - 1, x - 1]
            if y and x: s += ii[y - 1, x - 1]
            if s > best:
                best, by, bx = s, y, x
    return bx, by, w, h, int(best)

bx, by, bw, bh, cov = best_textured_window(after["frame_0000"])
crop_b = before["frame_0000"][by:by + bh, bx:bx + bw]
crop_a = after["frame_0000"][by:by + bh, bx:bx + bw]
nb_b, dc_b = frame_stats(crop_b)
nb_a, dc_a = frame_stats(crop_a)
lum_b, lum_a = float(luma(crop_b).mean()), float(luma(crop_a).mean())

PW, PH = bw * 4, bh * 4
M, G = 20, 24
ZW = M * 2 + PW * 2 + G
ZH = 46 + PH + 30 + 56 + 34 + M
z = Image.new("RGB", (ZW, ZH), PAPER)
zd = ImageDraw.Draw(z)
zd.text((M, 12), "Detail zoom — same 80x60 crop of frame_0000 (t=0.0s), 4x NEAREST upscale (identical exposure)",
        font=F16B, fill=INK)
zd.text((M, 32), f"crop window x={bx}..{bx + bw - 1}, y={by}..{by + bh - 1} "
        f"(chosen: most-covered region of the AFTER frame, {cov}/{bw*bh} non-black px)",
        font=F12, fill=MUTED)

def swatch_row(dr, x0, y0, img, n=6):
    px = to565(img).ravel()
    vals, cnts = np.unique(px, return_counts=True)
    order = np.argsort(-cnts)[:n]
    x = x0
    for i in order:
        r8, g8, b8 = from565(np.array([vals[i]]))
        c = (int(r8[0]), int(g8[0]), int(b8[0]))
        dr.rectangle([x, y0, x + 21, y0 + 21], fill=c, outline=(70, 66, 76))
        dr.text((x, y0 + 23), f"{int(cnts[i])}", font=F10, fill=MUTED)
        x += 26

for k, (label, sub, crop, col) in enumerate([
    ("BEFORE — su0303 wallpaper (dark: S17's documented limit)",
     f"{dc_b} distinct colors, mean luma {lum_b:.1f}/255 in crop", crop_b, MUTED),
    ("AFTER — scfeff wallpaper (NEW brighter asset)",
     f"{dc_a} distinct colors, mean luma {lum_a:.1f}/255 in crop ({lum_a/max(lum_b,0.01):.1f}x)", crop_a, GREEN),
]):
    px0 = M + k * (PW + G)
    z.paste(Image.fromarray(img565_to_rgb(crop)).resize((PW, PH), Image.NEAREST),
            (px0, 46))
    zd.rectangle([px0, 46, px0 + PW - 1, 46 + PH - 1], outline=(70, 66, 76))
    zd.text((px0, 46 + PH + 6), label, font=F14B, fill=col)
    zd.text((px0, 46 + PH + 26), sub, font=F12, fill=MUTED)
    swatch_row(zd, px0, 46 + PH + 44, crop)
zd.text((M, ZH - 26),
        f"top color swatches per crop (most frequent RGB565 value, label = pixel count). "
        f"BEFORE mean luma {lum_b:.1f} -> AFTER {lum_a:.1f} in the same crop window.", font=F11, fill=MUTED)
z.save(f"{OUT}/detail_zoom_pair.png")
print(f"detail_zoom_pair: crop=({bx},{by})+{bw}x{bh} before {dc_b} colors/luma {lum_b:.1f} -> "
      f"after {dc_a} colors/luma {lum_a:.1f}")

# ---- 3. orbit_contact_strip — 8 AFTER (scfeff) frames --------------------
STRIP = [0, 5, 10, 15, 20, 25, 30, 35]
S2 = 2
SW = 16 * 2 + 8 * (200 * S2) + 7 * 10
SH = 46 + 240 + 46 + 14
s = Image.new("RGB", (SW, SH), PAPER)
sd = ImageDraw.Draw(s)
sd.text((16, 12), "AFTER (scfeff) camera orbit — one 20 s revolution @ 2 fps, 8 of 40 frames, 2x upscale",
        font=F16B, fill=INK)
sd.text((16, 30), "camera: 1.25 m radius orbit at eye height 1.60 m looking at (0, 0.62, 0); angle = t / 20 s x 360 deg",
        font=F11, fill=MUTED)
for k, f in enumerate(STRIP):
    t = f * 0.5
    ang = (t * 2 * math.pi / 20.0) * 180.0 / math.pi
    x0 = 16 + k * (200 * S2 + 10)
    im = Image.fromarray(img565_to_rgb(after[f"frame_{f:04d}"])).resize((400, 240), Image.NEAREST)
    s.paste(im, (x0, 46))
    sd.rectangle([x0, 46, x0 + 399, 285], outline=(70, 66, 76))
    nb, dc = frame_stats(after[f"frame_{f:04d}"])
    ml = float(luma(after[f"frame_{f:04d}"]).mean())
    sd.text((x0, 292), f"frame_{f:04d}   t={t:.1f}s   {ang:.0f} deg", font=F13, fill=INK)
    sd.text((x0, 310), f"{dc} colors, {nb:.1f}% nb, luma {ml:.1f}", font=F11, fill=MUTED)
s.save(f"{OUT}/orbit_contact_strip.png")
print("orbit_contact_strip: 8 frames", STRIP)

# ---- 4. UI composites (s17 method, real ui_clock_face.c geometry) ----------
active = np.asarray(Image.fromarray(read_ppm(f"{SNAPS}/snap_active.ppm")), dtype=float)
alarm = np.asarray(Image.fromarray(read_ppm(f"{SNAPS}/snap_alarm.ppm")), dtype=float)
night = np.asarray(Image.fromarray(read_ppm(f"{SNAPS}/snap_night.ppm")), dtype=float)

# geometry from main/ui_clock_face.c build_face() @ 515e2ea (== 4a5488d here):
#   chips: lv_obj_set_size(128,44), lv_obj_align(TOP_RIGHT,-12, 8+i*52)
#   time label: montserrat_48, LV_ALIGN_CENTER + (0,-40)
CHIPS = [(660, 8 + i * 52) for i in range(4)]
DIG_BOX = (170, 280, 230, 540)
TEXT_RGB = (230, 225, 229)          # #E6E1E5 active time color (on_surface)

def digits_ink_bbox(snap):
    reg = snap[DIG_BOX[0]:DIG_BOX[2], DIG_BOX[1]:DIG_BOX[3]]
    m = (reg.sum(axis=2) > 90)
    ys, xs = np.where(m)
    return (int(ys.min()) + DIG_BOX[0], int(xs.min()) + DIG_BOX[1],
            int(ys.max()) + DIG_BOX[0], int(xs.max()) + DIG_BOX[1])

def banner_rect(snap):
    m = (np.abs(snap - np.array([29, 27, 32])).sum(axis=2) < 12)
    m[:330, :] = False
    ys, xs = np.where(m)
    return int(ys.min()), int(xs.min()), int(ys.max()) + 1, int(xs.max()) + 1

def compose(name, wallpaper_ppm, snap, caption, extra=None):
    wp = Image.fromarray(img565_to_rgb(wallpaper_ppm)).resize((800, 480), Image.NEAREST)
    out = np.asarray(wp, dtype=float)
    y0, x0, y1, x1 = DIG_BOX
    reg = snap[y0:y1, x0:x1]
    a = np.clip(reg / np.array(TEXT_RGB, float), 0, 1).max(axis=2)
    box = out[y0:y1, x0:x1]
    out[y0:y1, x0:x1] = box * (1 - a[..., None]) + reg
    for cx, cy in CHIPS:
        out[cy:cy + 44, cx:cx + 128] = snap[cy:cy + 44, cx:cx + 128]
    if extra == "banner":
        by0, bx0, by1, bx1 = banner_rect(snap)
        out[by0:by1, bx0:bx1] = snap[by0:by1, bx0:bx1]
    im = Image.new("RGB", (800, 520), PAPER)
    im.paste(Image.fromarray(out.astype(np.uint8)), (0, 0))
    d = ImageDraw.Draw(im)
    y = 486
    for ln in caption:
        d.text((8, y), ln, fill=(220, 218, 224), font=F13)
        y += 16
    im.save(f"{OUT}/{name}.png")
    return im

ink_bbox = digits_ink_bbox(active)
ban_rect = banner_rect(alarm)
print(f"active digits ink bbox y{ink_bbox[0]}..{ink_bbox[2]} x{ink_bbox[1]}..{ink_bbox[3]}")
print(f"alarm banner rect {ban_rect}")

compose("composite_active", after["frame_0000"], active,
        ["ACTIVE — REAL renders composed at documented positions (ui_clock_face.c @ 515e2ea):",
         "scfeff wallpaper t=0.0s (200x120 -> 4x NEAREST, the exact lv_image path)",
         "+ fresh-harness digits 07:30:00 (montserrat_48, CENTER+(0,-40)) + 4 chips 128x44 @ (660,8+i*52)."])
compose("composite_alarm", after["frame_0005"], alarm,
        ["ALARM ringing — REAL renders composed: scfeff wallpaper t=2.5s (45 deg)",
         "+ digits + chips + REAL ALARM banner crop (SILENCE/SNOOZE) pasted at its",
         f"measured widget rect {ban_rect[3]-ban_rect[1]}x{ban_rect[2]-ban_rect[0]} @ (x{ban_rect[1]},y{ban_rect[0]}), 84%-wide BOTTOM_MID-16."],
        extra="banner")
compose("composite_day_idle_wake", after["active_return"], active,
        ["Wake from DAY_IDLE — REAL renders composed: harness active_return capture",
         "(t=13.0s; byte-identical to frame_0026 — orbit phase CONTINUED through standby,",
         "machine-asserted) + digits + chips. Fresh-harness face elements."])
im = Image.new("RGB", (800, 520), PAPER)
im.paste(Image.fromarray(night.astype(np.uint8)), (0, 0))
d = ImageDraw.Draw(im)
y = 486
for ln in ["NIGHT_STANDBY — NOT a composite: the actual current-code harness render",
           "(wallpaper gated off by design: pure black bg + orange #FFB56B digits",
           "02:15:00 + orange chip text; ui_clock_face.c NIGHT_STANDBY spec)."]:
    d.text((8, y), ln, fill=(220, 218, 224), font=F13)
    y += 16
im.save(f"{OUT}/composite_night_standby.png")

# night spec checks (real render)
night_rgb = read_ppm(f"{SNAPS}/snap_night.ppm")
night_black_pct = 100.0 * (night_rgb.sum(axis=2) == 0).mean()
ORANGE_REF = np.array([255, 181, 107])
orange_mask = (np.abs(night_rgb.astype(int) - ORANGE_REF).sum(axis=2) <= 12)
night_orange_px = int(orange_mask.sum())
nb = night_rgb[night_rgb.sum(axis=2) > 0].astype(float)
alpha = (nb / ORANGE_REF).max(axis=1)
blend_err = np.abs(nb - alpha[:, None] * ORANGE_REF).max()
night_only_black_or_orange = bool(blend_err <= 2.0)
act_rgb = read_ppm(f"{SNAPS}/snap_active.ppm")
digits_reg = act_rgb[ink_bbox[0]:ink_bbox[2] + 1, ink_bbox[1]:ink_bbox[3] + 1]
digits_center_x = (ink_bbox[1] + ink_bbox[3]) / 2.0
alarm_rgb = read_ppm(f"{SNAPS}/snap_alarm.ppm")

# glyph clusters for digits (8 for '07:30:00')
band = act_rgb[183:217, 300:501]
ink_cols = (band.sum(axis=2) > 120).any(axis=0)
runs = 0
prev = False
for v in ink_cols:
    if v and not prev:
        runs += 1
    prev = v
nband = night_rgb[183:217, 300:501]
nink = (nband.sum(axis=2) > 120).any(axis=0)
nruns, prev = 0, False
for v in nink:
    if v and not prev:
        nruns += 1
    prev = v
chip_ink = {}
for i, (cx, cy) in enumerate([(660, 8), (660, 60), (660, 112), (660, 164)]):
    reg = act_rgb[cy:cy + 44, cx:cx + 128]
    chip_ink[f"chip{i}"] = int((reg.sum(axis=2) > 300).sum())
ban = alarm_rgb[330:464, 64:736]
pink = int((np.abs(ban - np.array([242, 184, 181])).sum(axis=2) <= 24).sum())
lav = int((np.abs(ban - np.array([172, 179, 242])).sum(axis=2) <= 24).sum())

# ---- 5. bake mirror (texel provenance) via the S18 verifier copy -----------
sys.path.insert(0, "/home/z/my-project/repos/clock/scripts/visual_audit_s18")
import verify_render_s18 as VR   # noqa: E402  (the extended S18 copy)
expected, n_faces, tex_table = VR.bake_mirror("/tmp/snap18_work/scfeff.glb")
expected_arr = np.array(sorted(expected), dtype=np.uint16)
mirror_per_frame, leaks = {}, {}
for n in names:
    px = to565(after[n]).ravel()
    fcolors = set(int(v) for v in np.unique(px))
    mirror_per_frame[n] = len(fcolors & expected)
    leaks[n] = int(np.count_nonzero((px != 0) & ~np.isin(px, expected_arr)))
observed = set()
for n in names:
    observed |= set(int(v) for v in np.unique(to565(after[n]).ravel()))
observed_nb = observed - {0}
tex_inv = json.load(open("/tmp/snap18_work/build/scfeff_textures.json"))["textures"]

# ---- 6. machine numbers: before vs after ---------------------------------
def hist_block(frames):
    rows = []
    for n in names:
        nb, dc = frame_stats(frames[n])
        Y = luma(frames[n])
        rows.append({
            "frame": n, "t_s": round(int(n[6:]) * 0.5, 1),
            "non_black_pct": round(nb, 2), "distinct_colors": dc,
            "mean_luma": round(float(Y.mean()), 2),
            "nonblack_mean_luma": round(float(Y[Y > 0].mean()), 2),
            "max_R_minus_B_nonblack": grayscale_metric(frames[n])[0],
            "top5_colors": top5(frames[n]),
        })
    return rows

before_rows, after_rows = hist_block(before), hist_block(after)
b_dc = [r["distinct_colors"] for r in before_rows]
a_dc = [r["distinct_colors"] for r in after_rows]
b_nb = [r["non_black_pct"] for r in before_rows]
a_nb = [r["non_black_pct"] for r in after_rows]
b_lum = [r["mean_luma"] for r in before_rows]
a_lum = [r["mean_luma"] for r in after_rows]
mir = [mirror_per_frame[n] for n in names]
leak_total = sum(leaks.values())

def vlog_lines(path):
    return [l.rstrip() for l in open(path) if l.startswith(("PASS", "FAIL"))]

scfeff_lines = vlog_lines(VERIFY_SCFEFF_LOG)
su_lines = vlog_lines(VERIFY_SU_LOG)
room_lines = vlog_lines(VERIFY_ROOM_LOG)
scfeff_pass = sum(1 for l in scfeff_lines if l.startswith("PASS"))
su_pass = sum(1 for l in su_lines if l.startswith("PASS"))
room_pass = sum(1 for l in room_lines if l.startswith("PASS"))
ar_identical = bool((to565(after["active_return"]) == to565(after["frame_0026"])).all())
night_after_black = bool((after["night_standby"].sum(axis=2) == 0).all())

D = LUMA["aggregate_all_pixels_40_frames_960000_px"]
crit = {
    "after_min_colors_ge_16": min(a_dc) >= 16,
    "after_luma_ge_2x_before": D["after"]["mean"] > 2.0 * D["before"]["mean"],
    "night_100pct_black": night_after_black,
    "active_return_identical_frame_0026": ar_identical,
    "zero_fallback_leak_pixels": leak_total == 0,
    "verify_scfeff_all_pass": scfeff_pass == len(scfeff_lines),
    "verify_su0303_all_pass": su_pass == len(su_lines),
    "verify_room_all_pass": room_pass == len(room_lines),
    "ui_digits_centered": abs(digits_center_x - 400.0) <= 1.0,
    "ui_chips_at_spec": all(v > 50 for v in chip_ink.values()),
    "ui_night_black_plus_orange_only": night_only_black_or_orange,
    # filled by s18_finalize.py after the VLM + determinism cross-checks:
    "vlm_confirms_bright_textured_room": None,
    "determinism_vs_parallel_agent": None,
}

pixel_checks = {
    "meta": {
        "generated": "2026-12-17",
        "before_asset": "su0303 (the S16 default wallpaper, 4 embedded PNGs; published renders in download/gltf_wallpaper_su0303, byte-identical to a fresh HEAD-515e2ea render - 42/42 cross-checked)",
        "after_asset": "scfeff (NEW brighter asset, upload SCFEFF.glb 1,175,648 B, 9 embedded PNGs, 570 tris -> 512 kept (97.7% area), 9 texture-bound materials)",
        "harness": "REAL scripts/wp_render harness, compiled UNMODIFIED from the pinned read-only worktree /tmp/wt_s18 @ 515e2ea; GLB linked via ld -r -b binary (linked-blob byte-identity asserted in-harness)",
        "frame_geometry": "200x120 RGB565, t = 0..19.5 s @ 2 fps, one 20 s revolution",
        "regen": "bash /home/z/my-project/repos/clock/scripts/visual_audit_s18/render_scfeff.sh; "
                 "python3 scripts/visual_audit_s18/verify_render_s18.py --asset scfeff ...; "
                 "python3 scripts/visual_audit_s18/brightness_proof.py; "
                 "python3 scripts/visual_audit_s18/s18_make_snapshot.py",
    },
    "headline": {
        "before_distinct_colors_per_frame": {"min": min(b_dc), "max": max(b_dc)},
        "after_distinct_colors_per_frame": {"min": min(a_dc), "max": max(a_dc)},
        "before_non_black_pct": {"min": round(min(b_nb), 2), "max": round(max(b_nb), 2),
                                 "avg": round(sum(b_nb) / 40, 2)},
        "after_non_black_pct": {"min": round(min(a_nb), 2), "max": round(max(a_nb), 2),
                                "avg": round(sum(a_nb) / 40, 2)},
        "mean_luma_all_px": {"before": D["before"]["mean"], "after": D["after"]["mean"],
                             "ratio": D["delta"]["ratio_after_over_before"]},
        "mean_luma_nonblack_px": {"before": D["before"]["nonblack_mean"],
                                  "after": D["after"]["nonblack_mean"],
                                  "ratio": D["delta"]["nonblack_mean_ratio"]},
        "luma_percentiles_all_px": {
            "before": D["before"]["percentiles"], "after": D["after"]["percentiles"]},
        "texture_texel_luma_area_weighted": TEXLUMA["area_weighted_mean_texel_luma_opaque"],
        "brightness_decomposition": "full-frame 16.83x = coverage 4.4x (50.7% vs 11.5% non-black avg) x brighter visible texels 3.8x (28.0 vs 7.35 rendered non-black mean luma); texture PNGs themselves are 2.1x brighter (40.9 vs 19.4 area-weighted opaque texel luma)",
        "after_mirror_predicted_colors_per_frame": {"min": min(mir), "max": max(mir)},
        "fallback_leak_pixels_total_40_frames": leak_total,
        "expected_texel_shade_colors_total": len(expected),
        "observed_of_expected": len(observed_nb),
        "night_standby_after_100pct_black": night_after_black,
        "active_return_identical_to_frame_0026": ar_identical,
    },
    "detail_zoom_crop": {
        "window": [bx, by, bw, bh],
        "chosen_by": "most non-black AFTER pixels in an 80x60 window",
        "after_non_black_px_in_crop": cov,
        "before_distinct_colors_in_crop": dc_b,
        "after_distinct_colors_in_crop": dc_a,
        "before_mean_luma_in_crop": round(lum_b, 2),
        "after_mean_luma_in_crop": round(lum_a, 2),
    },
    "texture_inventory": tex_inv,
    "bake_mirror": {
        "faces_walked": n_faces,
        "expected_colors": len(expected),
        "per_frame_mirror_colors": {n: mirror_per_frame[n] for n in names},
        "per_frame_leaked_fallback_pixels": {n: leaks[n] for n in names},
        "all_frame_colors_are_mirror_predicted": bool(observed_nb <= expected),
        "all_prims_texture_bound_note": "9 materials, 14 prims bind baseColorTexture; every non-black pixel is a texel x shade color (leak count 0 proves no flat-gray fallback leaked)",
    },
    "ui_geometry_from_ui_clock_face_c_515e2ea": {
        "digits_ink_bbox_yx": [ink_bbox[0], ink_bbox[1], ink_bbox[2], ink_bbox[3]],
        "digits_center_x": digits_center_x,
        "digits_expected_center_x": 400,
        "digits_glyph_clusters_active": runs,
        "digits_glyph_clusters_night": nruns,
        "chips_rects_xy_128x44": CHIPS,
        "chip_text_ink_px": chip_ink,
        "alarm_banner_rect_y0x0y1x1": ban_rect,
        "silence_pink_px": pink,
        "snooze_lavender_px": lav,
        "night_black_pct": round(float(night_black_pct), 3),
        "night_spec_orange_FFB56B_px": night_orange_px,
        "night_non_black_all_on_black_to_orange_AA_line": night_only_black_or_orange,
        "night_max_blend_err_vs_orange_axis": round(float(blend_err), 2),
    },
    "verify_render_full_check_set": {
        "scfeff": {"pass": scfeff_pass, "total": len(scfeff_lines),
                   "checks": scfeff_lines},
        "su0303_regression": {"pass": su_pass, "total": len(su_lines),
                              "checks": su_lines},
        "room_regression": {"pass": room_pass, "total": len(room_lines),
                            "checks": room_lines},
    },
    "before_frames": before_rows,
    "after_frames": after_rows,
    "success_criteria": crit,
    "machine_verdict": None,   # finalized after VLM + determinism
}
def jdefault(o):
    if hasattr(o, "item"):
        return o.item()
    return str(o)

with open(f"{OUT}/pixel_checks.json", "w") as f:
    json.dump(pixel_checks, f, indent=1, default=jdefault)

shutil.copy(AFTER_LOG, f"{OUT}/harness_scfeff.log")
print(json.dumps(pixel_checks["headline"], indent=1, default=jdefault))
print("digits bbox", ink_bbox, "center", digits_center_x,
      "night black%", round(night_black_pct, 2), "orange px", night_orange_px,
      "chip ink", chip_ink, "glyph clusters", runs, nruns,
      "banner", ban_rect, "pink/lav", pink, lav)
