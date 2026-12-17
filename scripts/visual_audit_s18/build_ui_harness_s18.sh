#!/bin/bash
# build_ui_harness_s18.sh — build the host UI visual harness from the
# PINNED worktree /tmp/wt_s18 @ 515e2ea (same gcc line as the repo's
# scripts/host_harness/build_host_harness.sh and s17_build_ui_harness.sh):
#   - sources from the worktree only (main tree + parallel-agent edits
#     untouched)
#   - binary OUTSIDE the worktree (/tmp/snap18_work/ui_visual_harness)
#   - LVGL from the repo's managed_components copy (read-only source)
set -e
WT=/tmp/wt_s18
LVGL=${LVGL_SRC:-/home/z/my-project/repos/clock/managed_components/lvgl__lvgl}
OUT=/tmp/snap18_work/ui_visual_harness

gcc -std=gnu11 -O1 -D_DEFAULT_SOURCE -o "$OUT" \
  -I "$WT/scripts/host_harness" \
  -I "$WT/scripts/host_harness/fake_idf" \
  -include "$WT/scripts/host_harness/fake_idf/sdkconfig.h" \
  -I "$WT/main/include" \
  -I "$LVGL/src" \
  "$WT/scripts/host_harness/ui_visual_harness.c" \
  "$WT/scripts/host_harness/ui_model_fake.c" \
  "$WT/main/ui_clock_face.c" \
  "$WT/main/ui_theme.c" \
  "$WT/main/ui_calendar.c" \
  "$WT/main/ui_settings.c" \
  "$WT/main/status_display.c" \
  "$WT/main/status_font.c" \
  $(find "$LVGL"/src -name "*.c" \
    | grep -vE "/(drivers|osal|3d|others|debugging|font/(freetype|font_manager|binfont_loader|imgfont)|draw/convert/(helium|neon)/)" \
    | grep -vP "/libs/(?!qrcode/)" ) \
  -lm "$WT/scripts/host_harness/lv_os_stub.c"
echo "harness built: $OUT"
