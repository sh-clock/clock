#!/bin/bash
# build.sh — S20 stress harness build (host gcc).
# Compiles the REAL app sources from the REPO working tree
# (/home/z/my-project/repos/clock/main) + REAL LVGL, with the
# stress_s20 fake IDF. (The S20 pin /tmp/stress20/wt=a6fbe81 existed to
# shield the run from in-flight session-20 edits; that session is
# committed as 4cc1387, and the defect-fix proof must compile the FIXED
# working tree.) Variant: ./build.sh [asan]
set -e
cd "$(dirname "$0")"            # scripts/stress_s20 (sources live here)
S="$PWD"
WT=/home/z/my-project/repos/clock
OUT=/tmp/stress20/build
mkdir -p "$OUT"

REPO=/home/z/my-project/repos/clock
LVGL=${LVGL_SRC:-$REPO/managed_components/lvgl__lvgl}
[ -d "$LVGL/src" ] || LVGL=$(ls -d /home/z/.cache/Espressif/ComponentManager/service_*/lvgl__lvgl_9.6.0* 2>/dev/null | head -1)

SAN=""
[ "$1" = "asan" ] && SAN="-fsanitize=address,undefined -fno-sanitize-recover=all -g"

# link the scfeff GLB exactly like the Makefile's ASSET mechanism
cp -f "$WT/main/assets/scfeff.glb" "$OUT/scfeff.glb"
(cd "$OUT" && ld -r -b binary scfeff.glb -o scfeff_glb.o)

# S24 (case 13): the sensor-history store + graph page are part of the
# product since 1e1c3d4 — ui_settings.c's HISTORY row references
# ui_history_show, so this harness MUST link both (at HEAD 6d8f1ee the
# previous file set fails at `ld: undefined reference to ui_history_show`).
# sensor_history.c builds its HOST backend here (plain files under
# $SENSOR_HISTORY_DIR, real fsync/rollover/prune code paths).

# alarm_engine.c (43252af) uses ring_date_of() at :186/:214 before its
# static definition at :353 — ESP-IDF treats that as a warning, host
# gcc 14 defaults make it an error. Harness-side flag only; the main
# source is deliberately NOT touched (reported as a finding).
EXTRA="-fpermissive"

gcc -std=gnu11 -O1 -Wall $EXTRA $SAN -o "$OUT/stress_s20" \
  -I "$S/fake_idf" -I "$S" \
  -include "$S/fake_idf/sdkconfig.h" \
  -I "$WT/main/include" \
  -I "$WT/main/private" \
  -I "$LVGL/src" \
  -I "$WT/main/third_party/cgltf" \
  -I "$WT/main/third_party/stb" \
  "$S/stress_driver.c" \
  "$S/stress_model_fake.c" \
  "$WT/main/ui_clock_face.c" \
  "$WT/main/ui_theme.c" \
  "$WT/main/ui_calendar.c" \
  "$WT/main/ui_settings.c" \
  "$WT/main/ui_history.c" \
  "$WT/main/sensor_history.c" \
  "$WT/main/status_display.c" \
  "$WT/main/status_font.c" \
  "$WT/main/power_modes.c" \
  "$WT/main/alarm_engine.c" \
  "$WT/main/audio_alarm.c" \
  "$WT/main/sim_hw.c" \
  "$WT/main/gltf_wallpaper.c" \
  "$WT/main/gltf_tex.c" \
  "$OUT/scfeff_glb.o" \
  $(find "$LVGL"/src -name "*.c" \
    | grep -vE "/(drivers|osal|3d|others|debugging|font/(freetype|font_manager|binfont_loader|imgfont)|draw/convert/(helium|neon)/)" \
    | grep -vP "/libs/(?!qrcode/)" ) \
  -lm "$S/lv_os_stub.c"
echo "built: $OUT/stress_s20 $([ -n "$SAN" ] && echo '(asan)')"
