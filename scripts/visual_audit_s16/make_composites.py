#!/usr/bin/env python3
"""visual_audit_s16 step 4: composite product views (wallpaper + clock face).

Geometry comes from the REAL code (main/ui_clock_face.c build_face()):
  - wallpaper lv_image: 200x120 -> full 800x480, NEAREST (4x) scale
  - time label: montserrat_48, LV_ALIGN_CENTER + (0,-40)  -> digits band
    measured ink bbox y 183..216 x 300..500 on the real snaps
  - sensor chips: 128x44 at LV_ALIGN_TOP_RIGHT (-12, 8 + i*52)
    -> x 660..787, y 8+i*52 .. 51+i*52 (i=0..3)
  - ALARM banner: 84% (672px) wide, LV_ALIGN_BOTTOM_MID (0,-16), hidden
    unless ringing -> measured on the real alarm snap

Elements are REAL renders: wallpaper frames from download/gltf_wallpaper/
(the actual harness output), face elements from a fresh run of the real
UI harness at repo HEAD (scripts/visual_audit_s16/fresh_snaps/). The
PIL alpha blend for the digits reproduces LVGL's text-over-background
blending (text rendered on black -> coverage alpha); chips/banner are
opaque objects and are pasted at their exact widget rects.

Every image gets a 40px caption strip below the 800x480 product view.
"""
import numpy as np
from PIL import Image, ImageDraw, ImageFont

DL = "/home/z/my-project/download"
FRESH = ("/home/z/my-project/repos/clock/scripts/visual_audit_s16/"
         "fresh_snaps")
OUT = "/home/z/my-project/download/visual_audit_s16"

active = np.asarray(Image.open(f"{FRESH}/snap_active.png").convert("RGB"), dtype=float)
alarm = np.asarray(Image.open(f"{FRESH}/snap_alarm.png").convert("RGB"), dtype=float)
night = np.asarray(Image.open(f"{FRESH}/snap_night.png").convert("RGB"), dtype=float)

def wp_frame(name):
    im = Image.open(f"{DL}/gltf_wallpaper/{name}.png")
    assert im.size == (200, 120)
    return np.asarray(im.resize((800, 480), Image.NEAREST).convert("RGB"), dtype=float)

# --- digits: coverage alpha from the render-on-black snap -------------
# text color on active face = #E6E1E5 (230,225,229); px = color * alpha
DIG_BOX = (170, 280, 230, 540)   # y0, x0, y1, x1 (contains y183..216 x300..500)

def digits_with_alpha(snap, base_rgb):
    y0, x0, y1, x1 = DIG_BOX
    reg = snap[y0:y1, x0:x1]
    a = np.clip(reg / np.array(base_rgb, float), 0, 1).max(axis=2)
    return reg, a

CHIPS = [(660, 8), (660, 60), (660, 112), (660, 164)]  # x, y of 128x44 chips

def banner_rect_from_alarm(snap):
    """Exact surface-colored (#1D1B20) banner bbox in the bottom area."""
    m = (np.abs(snap - np.array([29, 27, 32])).sum(axis=2) < 12)
    m[:330, :] = False
    ys, xs = np.where(m)
    return ys.min(), xs.min(), ys.max() + 1, xs.max() + 1  # y0,x0,y1,x1 excl

def add_caption(out_arr, lines):
    im = Image.new("RGB", (800, 520), (24, 24, 24))
    im.paste(Image.fromarray(out_arr.astype(np.uint8)), (0, 0))
    d = ImageDraw.Draw(im)
    try:
        f = ImageFont.truetype(
            "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 13)
    except OSError:
        f = ImageFont.load_default()
    y = 486
    for ln in lines:
        d.text((8, y), ln, fill=(220, 220, 220), font=f)
        y += 16
    return im

def compose(name, wallpaper, snap, caption, extra=None):
    y0, x0, y1, x1 = DIG_BOX
    reg, a = digits_with_alpha(snap, (230, 225, 229))
    out = wallpaper.copy()
    # alpha-blend digits (LVGL text blending equivalent)
    box = out[y0:y1, x0:x1]
    out[y0:y1, x0:x1] = box * (1 - a[..., None]) + reg
    # opaque chips pasted at their exact widget rects
    for cx, cy in CHIPS:
        out[cy:cy + 44, cx:cx + 128] = snap[cy:cy + 44, cx:cx + 128]
    if extra == "banner":
        by0, bx0, by1, bx1 = banner_rect_from_alarm(snap)
        print(f"  ALARM banner rect from snap: y {by0}..{by1-1} x {bx0}..{bx1-1} "
              f"({bx1-bx0}x{by1-by0}px)")
        out[by0:by1, bx0:bx1] = snap[by0:by1, bx0:bx1]
    im = add_caption(out, caption)
    im.save(f"{OUT}/{name}.png")
    print(f"saved {name}.png  [{' / '.join(caption)}]")

compose("composite_active",
        wp_frame("frame_0000"), active,
        ["ACTIVE — layout mockup composed from REAL renders at documented positions:",
         "room.glb t=0.0s (200x120 -> 4x NEAREST, the lv_image path) + fresh-harness",
         "digits 07:30:00 + 4 sensor chips. PIL alpha blend ~= LVGL text blend."])

compose("composite_alarm",
        wp_frame("frame_0005"), alarm,
        ["ALARM ringing — layout mockup composed from REAL renders: room.glb t=2.5s",
         "(45deg orbit) + digits 07:30:00 + chips + real ALARM banner crop",
         "(SILENCE/SNOOZE) pasted at its measured widget rect (672x134 @ x64,y330)."],
        extra="banner")

compose("composite_day_idle_wake",
        wp_frame("active_return"), active,
        ["Wake from DAY_IDLE (screen back on) — layout mockup composed from REAL",
         "renders: room.glb ACTIVE-return frame t=13.0s (the harness's actual",
         "return-from-standby capture: orbit phase CONTINUES) + digits + chips."])

# NIGHT_STANDBY: no wallpaper by design (pure black + orange text spec).
# The fresh snap IS the real render of that state — no composition needed.
im = add_caption(night,
                 ["NIGHT_STANDBY — NOT a mockup: actual current-code harness render",
                  "(pure black bg + orange #FFB56B digits 02:15:00 + orange chip text;",
                  "no wallpaper by design)."])
im.save(f"{OUT}/composite_night_standby.png")
print("saved composite_night_standby.png  [actual render]")
