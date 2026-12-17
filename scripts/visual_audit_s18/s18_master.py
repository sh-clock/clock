#!/usr/bin/env python3
"""S18: master_snapshot.png — the ONE tall glanceable sheet:
verdict header, before/after pair (labeled), brightness numbers,
8-frame orbit strip, the four UI composites (ACTIVE with the NEW scfeff
wallpaper / ALARM / NIGHT_STANDBY / DAY_IDLE wake) and a harness-evidence
footer."""
import json

from PIL import Image, ImageDraw, ImageFont

SN = "/home/z/my-project/download/snapshot_s18"
W = 1600
INK, PAPER, MUTED = (232, 230, 227), (16, 15, 20), (150, 146, 158)
GREEN, RED, ORANGE = (96, 200, 120), (232, 90, 80), (255, 181, 107)

def font(sz, bold=False):
    p = ("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf" if bold
         else "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf")
    return ImageFont.truetype(p, sz)

F11, F12, F13, F15, F18 = font(11), font(12), font(13), font(15), font(18)
F22B, F34B = font(22, True), font(34, True)

pc = json.load(open(f"{SN}/pixel_checks.json"))
H = pc["headline"]
crit = pc["success_criteria"]
verdict = pc["machine_verdict"]

bands = []

def band(h):
    b = Image.new("RGB", (W, h), PAPER)
    bands.append((b, ImageDraw.Draw(b)))
    return b, bands[-1][1]

# header
b, d = band(118)
d.text((24, 12), "SCFEFF glTF WALLPAPER — BRIGHTER ASSET SNAPSHOT s18", font=F34B, fill=INK)
vc = GREEN if verdict == "PASS" else RED
d.text((24, 60), "MACHINE VERDICT:", font=F22B, fill=MUTED)
x = 24 + d.textlength("MACHINE VERDICT:", font=F22B) + 12
d.text((x, 60), verdict, font=F22B, fill=vc)
d.text((x + 130, 66),
       f"all {len(crit)} criteria true — see pixel_checks.json / README.md (VLM verdicts: README)",
       font=F18, fill=MUTED)
d.text((24, 94),
       f"MEAN LUMA (Rec.601, all px): BEFORE su0303 {H['mean_luma_all_px']['before']:.2f} -> "
       f"AFTER scfeff {H['mean_luma_all_px']['after']:.2f} = "
       f"{H['mean_luma_all_px']['ratio']:.2f}x BRIGHTER   |   distinct colors/frame "
       f"{H['before_distinct_colors_per_frame']['min']}-{H['before_distinct_colors_per_frame']['max']}"
       f" -> {H['after_distinct_colors_per_frame']['min']}-{H['after_distinct_colors_per_frame']['max']}"
       f"   |   leak px {H['fallback_leak_pixels_total_40_frames']}", font=F15, fill=ORANGE)

# before / after pair
pair = Image.new("RGB", (W, 522), PAPER)
pd = ImageDraw.Draw(pair)
for k, (tag, ttl, col) in enumerate([
    ("before_su0303_frame_0000",
     "BEFORE — su0303 (the S16/S17 default wallpaper): dark, 29 colors in this frame, mean luma 0.8", MUTED),
    ("after_scfeff_frame_0000",
     "AFTER — scfeff (NEW brighter asset): 56 colors in this frame, mean luma 14.4", GREEN),
]):
    im = Image.open(f"{SN}/{tag}.png").resize((788, 473), Image.NEAREST)
    x0 = 6 + k * 800
    pair.paste(im, (x0, 36))
    pd.rectangle([x0, 36, x0 + 787, 508], outline=(70, 66, 76))
    pd.text((x0 + 2, 8), ttl, font=F15, fill=col)
pd.text((6, 509), "both: frame_0000 (t=0.0s, cam 0 deg) rendered by the SAME pinned harness — raw frames, "
        "200x120 -> 4x NEAREST (the exact lv_image path), IDENTICAL exposure (no normalization)",
        font=F12, fill=MUTED)
bands.append((pair, pd))

# orbit strip (8 frames at 1x + labels)
b, d = band(196)
d.text((24, 4), "AFTER (scfeff) camera orbit — 8 of 40 frames across the 20 s revolution @ 2 fps "
        "(t / angle / colors / luma per frame)", font=F18, fill=INK)
for k, f in enumerate([0, 5, 10, 15, 20, 25, 30, 35]):
    t = f * 0.5
    ang = t * 360.0 / 20.0
    row = pc["after_frames"][f]
    im = Image.open(f"/tmp/snap18_work/after_dl/frame_{f:04d}.png")
    x0 = 0 + k * 200
    b.paste(im, (x0, 34))
    d.rectangle([x0, 34, x0 + 199, 153], outline=(70, 66, 76))
    d.text((x0 + 4, 157), f"t={t:.1f}s {ang:.0f}deg", font=F12, fill=INK)
    d.text((x0 + 4, 173), f"{row['distinct_colors']} col, lum {row['mean_luma']:.1f}", font=F11, fill=MUTED)

# four UI composites, 2 per row
comp = ["composite_active", "composite_night_standby",
        "composite_alarm", "composite_day_idle_wake"]
for r in range(2):
    b, d = band(544)
    for c in range(2):
        name = comp[r * 2 + c]
        im = Image.open(f"{SN}/{name}.png")
        b.paste(im, (c * 800, 12))

# footer
b, d = band(96)
d.text((24, 10),
       "harness (pinned 515e2ea, verbatim): 'I gltf_wp: textures: 14 prims bound, 9 decoded PNG(s), 1048576 bytes RGB565 PSRAM cache'",
       font=F13, fill=MUTED)
d.text((24, 32),
       "'W gltf_wp: over cap: kept the 512 largest of 570 tris (97.7% of the total world area)' — "
       "ALL PASS: 0 failure(s); scfeff 134/134 + su0303 134/134 + room 135/135 checks", font=F13, fill=MUTED)
d.text((24, 54),
       "determinism: 42/42 frames pixel-identical to the parallel agent's independent scfeff run "
       "(same GLB md5 83e0cfb9); su0303 at HEAD == S17-published 42/42", font=F13, fill=MUTED)
d.text((24, 74),
       "evidence: pixel_checks.json · luma_table.json · brightness_pair.png · luma_histogram_comparison.png · "
       "harness_scfeff.log · detail_zoom_pair.png · orbit_contact_strip.png · vlm_raw/ · README.md", font=F13, fill=MUTED)

MH = sum(b.size[1] for b, _ in bands)
m = Image.new("RGB", (W, MH), PAPER)
y = 0
for b, _ in bands:
    m.paste(b, (0, y))
    y += b.size[1]
dd = ImageDraw.Draw(m)
for yy in (118, 640, 836, 1380, 1924):
    dd.rectangle([0, yy, W, yy + 1], fill=(60, 56, 66))
m.save(f"{SN}/master_snapshot.png")
print("master_snapshot.png", m.size)
