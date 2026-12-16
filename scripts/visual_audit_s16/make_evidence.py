#!/usr/bin/env python3
"""visual_audit_s16 step 5: evidence images.

- statusbar_old_vs_new.png: stale download snap (red bg, ALARM:none)
  stacked above the current-code render (gray bg, ALARM:07:00).
- night_digits_old_vs_new.png: stale '00:00:00' vs current '02:15:00'.
- su0303_holemap_<frame>.png: enclosed black components (true holes
  inside geometry) outlined in red on the worst su0303 frame; plus the
  same analysis on a room frame for contrast (0 holes).
- fresh_current/: the current-code harness renders (from my fresh run)
  copied next to the audit for comparison with the stale download snaps.
"""
import os, shutil
import numpy as np
from PIL import Image, ImageDraw, ImageFont

DL = "/home/z/my-project/download"
FRESH = ("/home/z/my-project/repos/clock/scripts/visual_audit_s16/"
         "fresh_snaps")
OUT = "/home/z/my-project/download/visual_audit_s16"
CR = f"{OUT}/crops"

f13 = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 13)

def label_bar(w, text):
    im = Image.new("RGB", (w, 20), (40, 40, 44))
    d = ImageDraw.Draw(im)
    d.text((6, 3), text, fill=(230, 230, 230), font=f13)
    return im

# --- statusbar old vs new ---
old = Image.open(f"{DL}/snap_statusbar.png")
new = Image.open(f"{FRESH}/snap_statusbar.png")
W = max(old.width, new.width)
canvas = Image.new("RGB", (W, old.height + new.height + 40), (24, 24, 24))
canvas.paste(label_bar(W, "STALE download/snap_statusbar.png (red bg 235,0,0 + 'ALARM:none' — predates fixes)"), (0, 0))
canvas.paste(old, (0, 20))
canvas.paste(label_bar(W, "CURRENT code (fresh run): gray bg 235,235,235 + 'ALARM:07:00' countdown"), (0, 20 + old.height))
canvas.paste(new, (0, 40 + old.height))
canvas.save(f"{CR}/statusbar_old_vs_new.png")
print("saved crops/statusbar_old_vs_new.png", canvas.size)

# --- night digits old vs new ---
od = Image.open(f"{DL}/snap_night.png").crop((280, 170, 540, 230))
nd = Image.open(f"{FRESH}/snap_night.png").crop((280, 170, 540, 230))
canvas = Image.new("RGB", (260, 2 * 60 + 40), (24, 24, 24))
canvas.paste(label_bar(260, "STALE download snap_night: digits '00:00:00' + gray chip borders"), (0, 0))
canvas.paste(od, (0, 20))
canvas.paste(label_bar(260, "CURRENT code: '02:15:00', borders 0"), (0, 80))
canvas.paste(nd, (0, 100))
canvas.save(f"{CR}/night_digits_old_vs_new.png")
print("saved crops/night_digits_old_vs_new.png", canvas.size)

# --- su0303 enclosed-hole map on the worst frame + room frame for contrast
def hole_map(path, out_name, title):
    a = np.asarray(Image.open(path).convert("RGB"), dtype=np.int16)
    black = a.sum(axis=2) == 0
    h, w = black.shape
    seen = np.zeros_like(black, bool)
    holes = []
    for y in range(h):
        for x in range(w):
            if black[y, x] and not seen[y, x]:
                stack = [(y, x)]; seen[y, x] = True
                area = 0; edge = False; pts = []
                while stack:
                    cy, cx = stack.pop()
                    area += 1; pts.append((cy, cx))
                    if cy in (0, h-1) or cx in (0, w-1):
                        edge = True
                    for ny, nx in ((cy-1,cx),(cy+1,cx),(cy,cx-1),(cy,cx+1)):
                        if 0 <= ny < h and 0 <= nx < w and black[ny,nx] and not seen[ny,nx]:
                            seen[ny,nx] = True; stack.append((ny,nx))
                if not edge:
                    holes.append(pts)
    im = Image.open(path).convert("RGB").resize((800, 480), Image.NEAREST)
    d = ImageDraw.Draw(im)
    scale = 4
    for pts in holes:
        for (y, x) in pts:
            d.rectangle([x*scale, y*scale, x*scale+scale-1, y*scale+scale-1],
                        fill=(255, 0, 0))
    canvas = Image.new("RGB", (800, 500), (24, 24, 24))
    canvas.paste(im, (0, 0))
    d2 = ImageDraw.Draw(canvas)
    d2.text((6, 484), title, fill=(230, 230, 230), font=f13)
    canvas.save(f"{CR}/{out_name}")
    print(f"saved crops/{out_name}: {len(holes)} enclosed holes, "
          f"largest {max((len(p) for p in holes), default=0)} px "
          f"(of 24000)")
    return len(holes)

# find the su0303 frame with the largest enclosed holes
worst = (None, 0)
for i in range(40):
    p = f"{DL}/gltf_wallpaper_su0303/frame_{i:04d}.png"
    a = np.asarray(Image.open(p).convert("RGB"), dtype=np.int16)
    black = a.sum(axis=2) == 0
    h, w = black.shape
    seen = np.zeros_like(black, bool); mx = 0
    for y in range(h):
        for x in range(w):
            if black[y, x] and not seen[y, x]:
                stack=[(y,x)]; seen[y,x]=True; area=0; edge=False
                while stack:
                    cy,cx=stack.pop(); area+=1
                    if cy in (0,h-1) or cx in (0,w-1): edge=True
                    for ny,nx in ((cy-1,cx),(cy+1,cx),(cy,cx-1),(cy,cx+1)):
                        if 0<=ny<h and 0<=nx<w and black[ny,nx] and not seen[ny,nx]:
                            seen[ny,nx]=True; stack.append((ny,nx))
                if not edge: mx = max(mx, area)
    if mx > worst[1]:
        worst = (i, mx)
print(f"worst su0303 enclosed-hole frame: {worst[0]} (largest hole {worst[1]} px)")
hole_map(f"{DL}/gltf_wallpaper_su0303/frame_{worst[0]:04d}.png",
         f"su0303_holemap_frame_{worst[0]:04d}.png",
         f"su0303 frame {worst[0]:04d}: enclosed black components (true holes inside geometry) marked RED")
hole_map(f"{DL}/gltf_wallpaper/frame_0010.png", "room_holemap_frame_0010.png",
         "room.glb frame 0010: ZERO enclosed holes (all black regions touch the frame edge = open sides, by design)")

# --- fresh_current/ copies
fc = f"{OUT}/fresh_current"
os.makedirs(fc, exist_ok=True)
for f in ("snap_active.png", "snap_night.png", "snap_alarm.png",
          "snap_calendar.png", "snap_settings.png", "snap_settings_qr.png",
          "snap_statusbar.png"):
    shutil.copy(f"{FRESH}/{f}", fc)
print("copied current-code snaps to fresh_current/")
