#!/usr/bin/env python3
"""visual_audit_s16 step 3: programmatic pixel cross-checks of VLM claims.

Checks (all against the EXISTING artifacts in /home/z/my-project/download/):

Wallpaper frames (room + su0303):
  W1 recompute per-frame stats vs the README tables (non-black %, distinct
     colors, mean|d|, changed %)
  W2 black-region topology: connected components of black pixels split into
     edge-touching (open sides / above walls -- BY DESIGN, no ceiling and
     only 2 walls) vs ENCLOSED (a hole inside geometry -- a real defect)
  W3 motion: best global horizontal shift (SAD) between consecutive frames
  W4 active_return == frame_0026 byte identity; night_standby 100% black
  W5 emissive lamp present (warm bright pixels) in room frames
  W6 su0303 strictly grayscale (R==G==B)

UI snaps:
  U1 snap_active bg, digit ink bbox + horizontal centering, chip bboxes vs
     the layout spec (128x44 @ x=660..788, y=8+i*52), chip label ink
  U2 snap_alarm banner bbox + button colors
  U3 snap_night bg + text color histogram
  U4 snap_calendar unique colors + panel bbox
  U5 snap_settings panel bbox, QR bbox, finder squares, right-half ink
  U6 snap_statusbar bg color + ASCII decode of the 1bpp content
"""
import os, sys, json
import numpy as np
from PIL import Image

DL = "/home/z/my-project/download"
OUT = "/home/z/my-project/download/visual_audit_s16"
CROPS = os.path.join(OUT, "crops")
os.makedirs(CROPS, exist_ok=True)

def img(path):
    return np.asarray(Image.open(path).convert("RGB"), dtype=np.int16)

R = lambda name: os.path.join(DL, "gltf_wallpaper", name)
S = lambda name: os.path.join(DL, "gltf_wallpaper_su0303", name)

report = {}
def sec(name):
    report[name] = {}
    print(f"\n### {name}")

# ---------------- W1/W2/W3/W5/W6: wallpaper frames ----------------
def frame_stats(a):
    black = (a.sum(axis=2) == 0)
    nonblack = 100.0 * (1 - black.mean())
    colors = len(np.unique(a.reshape(-1, 3), axis=0))
    return nonblack, colors, black

def enclosed_black(black):
    """Connected components (4-conn) of black pixels; return list of
    (area, touches_edge) per component."""
    h, w = black.shape
    seen = np.zeros_like(black, dtype=bool)
    comps = []
    for y in range(h):
        for x in range(w):
            if black[y, x] and not seen[y, x]:
                stack = [(y, x)]
                seen[y, x] = True
                area = 0
                edge = False
                while stack:
                    cy, cx = stack.pop()
                    area += 1
                    if cy == 0 or cx == 0 or cy == h - 1 or cx == w - 1:
                        edge = True
                    for ny, nx in ((cy-1,cx),(cy+1,cx),(cy,cx-1),(cy,cx+1)):
                        if 0 <= ny < h and 0 <= nx < w and black[ny, nx] and not seen[ny, nx]:
                            seen[ny, nx] = True
                            stack.append((ny, nx))
                comps.append((area, edge))
    return comps

def best_shift(a, b, rng=24):
    """Global horizontal shift dx minimizing SAD of b vs a shifted."""
    best = (None, 1e18)
    for dx in range(-rng, rng + 1):
        if dx >= 0:
            aa, bb = a[:, dx:], b[:, : a.shape[1] - dx]
        else:
            aa, bb = a[:, : dx], b[:, -dx:]
        if aa.shape[1] == 0:
            continue
        d = float(np.abs(aa - bb).mean())
        if d < best[1]:
            best = (dx, d)
    return best

for tag, path_fn, readme_expect in (
        ("room", R, None), ("su0303", S, None)):
    sec(f"WALLPAPER {tag}")
    frames = [img(path_fn(f"frame_{i:04d}.png")) for i in range(40)]
    stats = []
    holes_total = []
    edge_black = []
    for i, a in enumerate(frames):
        nb, colors, black = frame_stats(a)
        comps = enclosed_black(black)
        enc = [(ar, e) for ar, e in comps if not e]
        holes_total.append(sum(ar for ar, _ in enc))
        edge_black.append(sum(ar for ar, e in comps if e))
        d = None
        if i > 0:
            dx, sad = best_shift(frames[i - 1], a)
            d = (dx, sad)
        stats.append((i, nb, colors, d, len(enc), max([ar for ar, _ in enc], default=0)))
    nbs = [s[1] for s in stats]
    print(f"non-black %: min {min(nbs):.1f} max {max(nbs):.1f} avg {np.mean(nbs):.1f}")
    print(f"distinct colors: min {min(s[2] for s in stats)} max {max(s[2] for s in stats)}")
    print(f"ENCLOSED black components (holes inside geometry): "
          f"total over 40 frames = {sum(s[4] for s in stats)}, "
          f"max single-hole area = {max(s[5] for s in stats)} px")
    print(f"edge-touching black (open sides/above walls, by design): "
          f"min {min(edge_black)} max {max(edge_black)} of 24000 px")
    dxs = [s[3][0] for s in stats if s[3]]
    sads = [s[3][1] for s in stats if s[3]]
    jdx = max(abs(dxs[i] - dxs[i+1]) for i in range(len(dxs)-1))
    print(f"best-shift dx per pair: {dxs}")
    print(f"  dx range {min(dxs)}..{max(dxs)}, max frame-to-frame jump {jdx}px, "
          f"SAD at best shift {min(sads):.2f}..{max(sads):.2f}")
    report[f"wall_{tag}"] = dict(
        nonblack_min=min(nbs), nonblack_max=max(nbs),
        holes_total=sum(s[4] for s in stats),
        max_hole_area=max(s[5] for s in stats),
        dx=dxs, max_dx_jump=jdx)
    # W6 grayscale for su0303 / colorfulness for room
    if tag == "su0303":
        ok = all((f[:, :, 0] == f[:, :, 1]).all() and (f[:, :, 1] == f[:, :, 2]).all()
                 for f in frames)
        print(f"strictly grayscale (R==G==B every pixel, all frames): {ok}")
        report["wall_su0303"]["grayscale"] = bool(ok)
    else:
        # W5 emissive lamp: warm bright pixels (R>G>B, R high)
        f0 = frames[0]
        warm = (f0[:, :, 0] > 140) & (f0[:, :, 0] > f0[:, :, 1] + 10) & \
               (f0[:, :, 1] > f0[:, :, 2] + 10)
        ys, xs = np.where(warm)
        if len(ys):
            print(f"warm emissive pixels in frame_0000: {len(ys)} px, "
                  f"bbox y {ys.min()}..{ys.max()} x {xs.min()}..{xs.max()} "
                  f"(lamp shade expected high in frame)")
        else:
            print("NO warm emissive pixels found in frame_0000!")

    # W4 modes
    ns = img(path_fn("night_standby.png"))
    allblack = (ns.sum(axis=2) == 0).all()
    ar = img(path_fn("active_return.png"))
    f26 = img(path_fn("frame_0026.png"))
    ident = (ar == f26).all()
    nb_ar, col_ar, _ = frame_stats(ar)
    print(f"night_standby 100% black: {allblack}")
    print(f"active_return == frame_0026 (byte-identical pixels): {ident} "
          f"(non-black {nb_ar:.1f}%)")
    report[f"wall_{tag}"].update(night_black=bool(allblack),
                                 active_return_is_f26=bool(ident))

# ---------------- U: UI snaps ----------------
sec("UI snap_active")
a = img(os.path.join(DL, "snap_active.png"))
print("corners px:", a[0,0].tolist(), a[-1,-1].tolist())
bg = np.unique(a.reshape(-1,3), axis=0, return_counts=True)
top = sorted(zip(bg[1], bg[0].tolist()), reverse=True)[:4]
print("top colors:", [(int(c), p) for c, p in top])
# digits: bright-ish text pixels in the central band (y 150..260, excluding chip x>640)
band = a[140:280, 0:640]
ink = band.sum(axis=2) > 200   # light text on dark bg
ys, xs = np.where(ink)
print(f"digits ink bbox y {ys.min()+140}..{ys.max()+140} "
      f"x {xs.min()}..{xs.max()} -> center x {(xs.min()+xs.max())/2:.0f} "
      f"(canvas center 400)")
# chips region
chips = a[0:230, 640:800]
cink = chips.sum(axis=2) > 180
cys, cxs = np.where(cink)
print(f"chips ink bbox y {cys.min()}..{cys.max()} x {cxs.min()+640}..{cxs.max()+640}")
# per-chip label region ink (label is at left of each chip: x 664..740)
for i in range(4):
    y0, y1 = 8 + i*52, 8 + i*52 + 44
    chip = a[y0:y1, 660:788]
    ink2 = chip.sum(axis=2) > 180
    print(f"chip{i} y{y0}..{y1}: ink px {int(ink2.sum())}, "
          f"ink cols x {np.where(ink2.any(axis=0))[0].min()+660}..{np.where(ink2.any(axis=0))[0].max()+660}"
          if ink2.any() else f"chip{i}: EMPTY")
report["ui_active"] = dict(digit_center=float((xs.min()+xs.max())/2))

sec("UI snap_alarm")
al = img(os.path.join(DL, "snap_alarm.png"))
band = al[140:280, 0:640]
ink = band.sum(axis=2) > 200
ys, xs = np.where(ink)
print(f"digits ink bbox y {ys.min()+140}..{ys.max()+140} center x {(xs.min()+xs.max())/2:.0f}")
# banner: bottom area, look for the error-colored title + buttons
err = (np.abs(al - np.array([242, 184, 181])).sum(axis=2) < 60)
pri = (np.abs(al - np.array([172, 179, 242])).sum(axis=2) < 60)
for nm, m in (("error-color (ALARM title/SILENCE)", err), ("primary-color (SNOOZE)", pri)):
    if m.any():
        ys, xs = np.where(m)
        print(f"{nm}: {len(ys)}px bbox y {ys.min()}..{ys.max()} x {xs.min()}..{xs.max()}")
    else:
        print(f"{nm}: NOT FOUND")
report["ui_alarm"] = {}

sec("UI snap_night")
n = img(os.path.join(DL, "snap_night.png"))
print("bg all pure black:", (n.sum(axis=2) == 0).all())
nonbl = n[n.sum(axis=2) > 0]
if len(nonbl):
    med = np.median(nonbl, axis=0).astype(int)
    print(f"non-black px: {len(nonbl)}, median color RGB {med.tolist()} "
          f"(spec orange #FFB56B = 255,181,107)")
report["ui_night"] = dict(median_color=med.tolist() if len(nonbl) else None)

sec("UI snap_calendar")
c = img(os.path.join(DL, "snap_calendar.png"))
u = np.unique(c.reshape(-1,3), axis=0, return_counts=True)
top = sorted(zip(u[1], u[0].tolist()), reverse=True)[:5]
print("top colors:", [(int(cnt), p) for cnt, p in top])
panel = (np.abs(c - np.array([29, 27, 32])).sum(axis=2) < 24)  # surface #1D1B20
if panel.any():
    ys, xs = np.where(panel)
    print(f"dark-panel bbox y {ys.min()}..{ys.max()} x {xs.min()}..{xs.max()} "
          f"-> {xs.max()-xs.min()+1}x{ys.max()-ys.min()+1}px")
# any primary-colored text (calendar dates use primary #ACB3F2)
ptext = (np.abs(c - np.array([172, 179, 242])).sum(axis=2) < 60)
print(f"primary-color text px: {int(ptext.sum())}")
report["ui_calendar"] = dict(top_colors=[[int(cnt), p] for cnt, p in top])

sec("UI snap_settings")
st = img(os.path.join(DL, "snap_settings.png"))
# panel = dark surface #1D1B20 area
pan = (np.abs(st - np.array([29, 27, 32])).sum(axis=2) < 24)
ys, xs = np.where(pan)
print(f"settings panel bbox y {ys.min()}..{ys.max()} x {xs.min()}..{xs.max()} "
      f"-> {xs.max()-xs.min()+1}x{ys.max()-ys.min()+1}px")
right = st[:, 500:]
print(f"ink px right of x=500 (panel gap check): "
      f"{int((np.abs(right - np.array([19,19,24])).sum(axis=2) > 60).sum())}")
# QR: black/white square region — find blocks of pure white
white = (st > 240).all(axis=2)
wy, wx = np.where(white)
if len(wy):
    print(f"white px bbox y {wy.min()}..{wy.max()} x {wx.min()}..{wx.max()}")
    # cluster columns to find the QR block (dense white columns)
    colw = white.sum(axis=0)
    dense = np.where(colw > 30)[0]
    print(f"dense-white (QR) column range: {dense.min()}..{dense.max()}" if len(dense) else "no dense white block")
report["ui_settings"] = {}

sec("UI snap_statusbar — decisive red-vs-gray check + ASCII decode")
sb = img(os.path.join(DL, "snap_statusbar.png"))
u = np.unique(sb.reshape(-1,3), axis=0, return_counts=True)
top = sorted(zip(u[1], u[0].tolist()), reverse=True)[:4]
print("top colors:", [(int(cnt), p) for cnt, p in top])
is_red_bg = (top[0][1][1] == 0 and top[0][1][2] == 0)
print(f"background is RED (235,0,0): {is_red_bg}" if is_red_bg else
      f"background light neutral: {top[0][1]}")
# decode the 1bpp content: downscale 4x -> 128x32 bitmap
small = sb[::4, ::4]
dark = small.sum(axis=2) < 128   # 'on' pixels are black
print("ASCII decode (128x32, # = lit/black-on pixel):")
for row in dark:
    print("".join("#" if v else "." for v in row))
report["ui_statusbar"] = dict(top_colors=[[int(cnt), p] for cnt, p in top])

# crops for VLM/my reading
def save_crop(src, box, scale, name):
    im = Image.open(src).crop(box)
    im = im.resize((im.width*scale, im.height*scale), Image.NEAREST)
    p = os.path.join(CROPS, name)
    im.save(p)
    print("saved crop", p, im.size)

sec("crops for VLM digit reading")
save_crop(os.path.join(DL, "snap_active.png"), (200, 140, 620, 280), 2, "active_digits_x2.png")
save_crop(os.path.join(DL, "snap_alarm.png"), (200, 140, 620, 280), 2, "alarm_digits_x2.png")
save_crop(os.path.join(DL, "snap_night.png"), (200, 140, 620, 280), 2, "night_digits_x2.png")
save_crop(os.path.join(DL, "snap_active.png"), (650, 0, 800, 220), 3, "active_chips_x3.png")
save_crop(os.path.join(DL, "snap_calendar.png"), (300, 380, 500, 480), 3, "calendar_bottom_x3.png")
save_crop(os.path.join(DL, "snap_settings.png"), (40, 200, 500, 470), 2, "settings_pairing_x2.png")

with open(os.path.join(OUT, "pixel_checks.json"), "w") as f:
    json.dump(report, f, indent=1, default=str)
print("\npixel_checks.json written")
