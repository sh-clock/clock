#!/bin/bash
# build_host_harness.sh — compile the host visual-audit harness:
# real ui_*.c/status_*.c + real LVGL (managed component) + fake IDF headers
# + the model fake. Produces scripts/host_harness/ui_visual_harness.
set -e
cd "$(dirname "$0")/../.."   # repo root

# LVGL source: the component cache copy (stable path across clean builds;
# falls back to managed_components when present).
LVGL=${LVGL_SRC:-$(ls -d /home/z/.cache/Espressif/ComponentManager/service_*/lvgl__lvgl_9.6.0* 2>/dev/null | head -1)}
if [ -z "$LVGL" ] || [ ! -d "$LVGL/src" ]; then LVGL=managed_components/lvgl__lvgl; fi
OUT=scripts/host_harness/ui_visual_harness

# libs/ stays excluded EXCEPT src/libs/qrcode/: lv_qrcode.c
# (src/widgets/qrcode, LV_USE_QRCODE) hard-depends on qrcodegen.c
# under src/libs/qrcode — pull in exactly that dir, not the whole
# libs/ tree (fatfs, thorvg, gif, ... would break the host build).
# (grep -P negative lookahead — GNU grep only, host tool.)

gcc -std=gnu11 -O1 -D_DEFAULT_SOURCE -o "$OUT" \
  -I scripts/host_harness \
  -I scripts/host_harness/fake_idf \
  -include scripts/host_harness/fake_idf/sdkconfig.h \
  -I main/include \
  -I "$LVGL/src" \
  scripts/host_harness/ui_visual_harness.c \
  scripts/host_harness/ui_model_fake.c \
  main/ui_clock_face.c \
  main/ui_theme.c \
  main/ui_calendar.c \
  main/ui_settings.c \
  main/status_display.c \
  main/status_font.c \
  $(find "$LVGL"/src -name "*.c" \
    | grep -vE "/(drivers|osal|3d|others|debugging|font/(freetype|font_manager|binfont_loader|imgfont)|draw/convert/(helium|neon)/)" \
    | grep -vP "/libs/(?!qrcode/)" ) \
  -lm scripts/host_harness/lv_os_stub.c
echo "harness built: $OUT"
