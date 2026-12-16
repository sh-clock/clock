#!/usr/bin/env python3
"""visual_audit_s16 step 1: prepare VLM inputs.

- Upscale selected 200x120 wallpaper frames 4x with NEAREST neighbor
  (honest upscale: no new pixel values, no smoothing) so the vision
  model can resolve structure at 800x480.
- UI snaps are already 800x480 (statusbar 512x128, qr_zoom 324x318);
  copied unmodified.
"""
import os
from PIL import Image

DL = "/home/z/my-project/download"
OUT = "/home/z/my-project/repos/clock/scripts/visual_audit_s16/vlm_in"
os.makedirs(OUT, exist_ok=True)

ROOM = os.path.join(DL, "gltf_wallpaper")
SU = os.path.join(DL, "gltf_wallpaper_su0303")

# Representative orbit phases: 0deg,45deg,90deg,180deg,270deg (f0000,
# f0005, f0010, f0020, f0030) + motion triple (0000,0001,0002) +
# active_return + night_standby.
ROOM_SEL = ["frame_0000", "frame_0001", "frame_0002", "frame_0005",
            "frame_0010", "frame_0020", "frame_0030", "active_return",
            "night_standby"]
SU_SEL = ["frame_0000", "frame_0001", "frame_0002", "frame_0005",
          "frame_0010", "frame_0020", "frame_0030", "active_return",
          "night_standby"]

def up4(src, dst):
    im = Image.open(src)
    assert im.size == (200, 120), (src, im.size)
    im.resize((800, 480), Image.NEAREST).save(dst)
    return dst

made = []
for d, sel, tag in ((ROOM, ROOM_SEL, "room"), (SU, SU_SEL, "su0303")):
    for name in sel:
        src = os.path.join(d, name + ".png")
        dst = os.path.join(OUT, f"{tag}_{name}_x4.png")
        up4(src, dst)
        made.append(dst)

# UI snaps unmodified
for f in ["snap_active.png", "snap_alarm.png", "snap_calendar.png",
          "snap_night.png", "snap_settings.png", "snap_settings_qr.png",
          "snap_settings_qr_zoom.png", "snap_statusbar.png"]:
    src = os.path.join(DL, f)
    dst = os.path.join(OUT, f)
    Image.open(src).save(dst)  # re-save copy
    made.append(dst)

print(f"prepared {len(made)} VLM inputs in {OUT}")
for m in made:
    print(" ", os.path.basename(m))
