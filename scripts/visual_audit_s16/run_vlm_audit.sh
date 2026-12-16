#!/bin/bash
# visual_audit_s16 step 2: VLM audit of every artifact category.
# Each call's JSON answer is saved to download/visual_audit_s16/vlm_raw/.
# Inputs are the prepared files in scripts/visual_audit_s16/vlm_in/
# (200x120 wallpaper frames upscaled 4x NEAREST — honest, no smoothing;
# UI snaps passed unmodified).
set -u
IN=/home/z/my-project/repos/clock/scripts/visual_audit_s16/vlm_in
RAW=/home/z/my-project/download/visual_audit_s16/vlm_raw
mkdir -p "$RAW"

run() { # run <out.json> <prompt> <img...>
  local out="$1"; shift
  local prompt="$1"; shift
  echo "=== $out ==="
  z-ai vision -p "$prompt" $(for i in "$@"; do echo -n " -i $i"; done) \
      -o "$RAW/$out" >/dev/null 2>&1
  if [ -s "$RAW/$out" ]; then echo "ok: $out"; else echo "FAILED: $out"; fi
}

ROOM_Q='This is one frame from a software-rasterized 3D scene ("room.glb": a low-poly room with walls, floor, table and objects) rendered at 200x120 and upscaled 4x nearest-neighbor for viewing. Describe exactly what you see. Is this recognizable as a 3D room (walls/floor/objects)? Name any objects you can identify. Are there holes (black gaps inside surfaces), floating slivers, z-fighting seams, or triangles missing? Be specific about regions (top/bottom/left/right/center). Under 150 words.'

ROOM_MULTI='These 4 images are frames of the SAME low-poly 3D room seen from different camera angles on a circular orbit (image 1 = 45 deg, image 2 = 90 deg, image 3 = 180 deg, image 4 = 270 deg around the room), rendered at 200x120 and upscaled 4x nearest-neighbor. For EACH image, in order: (1) describe exactly what you see; (2) is it recognizable as a 3D room — which walls/floor/objects?; (3) are there holes (black gaps inside surfaces), floating slivers, z-fighting seams, or missing triangles? Under 80 words per image.'

MOTION_Q='These 3 images are consecutive frames 0.5 s apart of a camera orbiting a 3D room (200x120, upscaled 4x nearest-neighbor). Describe what changes between image 1 -> 2 -> 3. Is the motion plausible for an orbiting camera (consistent parallax, scene shifting sideways, objects entering/leaving at the frame edges)? Under 130 words.'

MODES_Q='Image 1 is the clock wallpaper frame right after returning from NIGHT_STANDBY mode to ACTIVE; image 2 is the NIGHT_STANDBY-mode capture. For image 1: describe the scene and whether it looks like a mid-orbit frame. For image 2: is it completely black? Under 100 words total.'

SU_MULTI='These 5 images are frames of a 3D test asset ("SU0303", a low-poly house/silhouette model) rendered by a software rasterizer WITHOUT texture support, so expect flat grayscale shading. They are 200x120 frames upscaled 4x nearest-neighbor; the camera orbits the object. For EACH image, in order: (1) describe exactly what you see; (2) is it recognizable as a 3D structure — which parts (roof/walls/ground)?; (3) are there holes (black gaps inside surfaces), floating slivers, z-fighting seams, or missing triangles? Under 70 words per image.'

SU_MOTION_Q='These 3 images are consecutive frames 0.5 s apart of a camera orbiting a low-poly 3D house silhouette (flat grayscale, 200x120 upscaled 4x nearest-neighbor). Describe what changes between image 1 -> 2 -> 3. Is the motion plausible for an orbiting camera? Under 120 words.'

UI_ACTIVE='This is a screenshot of an 800x480 clock UI (dark Material-Design theme). Describe the layout: the clock digits (font, color, position), the sensor readout chips in the right-hand corner (labels like CO2, HR, TMP, HUM and their values), and any other elements. Is anything overlapping, clipped, or unreadable? What is the background behind the clock? Under 140 words.'

UI_ALARM='This is a screenshot of an 800x480 clock UI with an alarm ringing. Describe the layout: clock digits, the ALARM banner (title, hint text, buttons and their colors), the sensor chips in the right corner. Is anything overlapping, clipped, or unreadable? Under 140 words.'

UI_CAL='This is a screenshot of the calendar view of an 800x480 clock UI. Describe the layout: month/year header, weekday row, day-number grid, any highlighted day, and any other panels. Is anything overlapping, clipped, or unreadable? Under 140 words.'

UI_NIGHT='This is a screenshot of a night-standby clock UI. The spec says: pure black background + orange text. Describe exactly: background color, text color, which elements are visible (digits, chips, anything else) and their positions. Is anything overlapping, clipped, or unreadable? Under 130 words.'

UI_SETTINGS='This is a screenshot of the settings view of an 800x480 clock UI (dark theme). Describe the layout: header, list rows/items with their text, any QR code and where it sits. Is the QR code fully visible inside its panel? Is anything overlapping, clipped, or unreadable? Under 140 words.'

UI_QRZOOM='This is a close-up crop of a QR code shown on a clock settings screen. Does it look like a valid QR code pattern (three finder squares in corners, timing lines)? Is it clipped at the crop edges or complete? Under 80 words.'

UI_STATUSBAR='This is a screenshot of a small 512x128 status display (e.g. OLED side panel of a clock). Describe exactly what you see: icons, text, their arrangement. Is anything overlapping, clipped, or unreadable? Under 100 words.'

# --- room.glb (gltf_wallpaper/) ---
# (frame_0000 single already captured as room_frame_0000.json)
run room_frames_multi.json "$ROOM_MULTI" \
    "$IN/room_frame_0005_x4.png" "$IN/room_frame_0010_x4.png" \
    "$IN/room_frame_0020_x4.png" "$IN/room_frame_0030_x4.png"
run room_motion_triple.json "$MOTION_Q" \
    "$IN/room_frame_0000_x4.png" "$IN/room_frame_0001_x4.png" "$IN/room_frame_0002_x4.png"
run room_modes.json "$MODES_Q" \
    "$IN/room_active_return_x4.png" "$IN/room_night_standby_x4.png"

# --- su0303 (gltf_wallpaper_su0303/, flat-gray BEFORE state) ---
run su0303_frames_multi.json "$SU_MULTI" \
    "$IN/su0303_frame_0000_x4.png" "$IN/su0303_frame_0005_x4.png" \
    "$IN/su0303_frame_0010_x4.png" "$IN/su0303_frame_0020_x4.png" \
    "$IN/su0303_frame_0030_x4.png"
run su0303_motion_triple.json "$SU_MOTION_Q" \
    "$IN/su0303_frame_0000_x4.png" "$IN/su0303_frame_0001_x4.png" "$IN/su0303_frame_0002_x4.png"
run su0303_modes.json "$MODES_Q" \
    "$IN/su0303_active_return_x4.png" "$IN/su0303_night_standby_x4.png"

# --- UI snaps ---
run ui_snap_active.json "$UI_ACTIVE" "$IN/snap_active.png"
run ui_snap_alarm.json "$UI_ALARM" "$IN/snap_alarm.png"
run ui_snap_calendar.json "$UI_CAL" "$IN/snap_calendar.png"
run ui_snap_night.json "$UI_NIGHT" "$IN/snap_night.png"
run ui_snap_settings.json "$UI_SETTINGS" "$IN/snap_settings.png"
run ui_snap_settings_qr_zoom.json "$UI_QRZOOM" "$IN/snap_settings_qr_zoom.png"
run ui_snap_statusbar.json "$UI_STATUSBAR" "$IN/snap_statusbar.png"

echo "--- all done ---"
ls -la "$RAW"
