#!/bin/bash
# build.sh — S20 stress harness build (host gcc).
# Compiles the REAL app sources from the INVOKING checkout's working
# tree (the script lives in <repo>/scripts/stress_s20, so ../.. is that
# repo — the same idiom as history_selftest/run.sh) + REAL LVGL, with
# the stress_s20 fake IDF. (The S20 pin /tmp/stress20/wt=a6fbe81
# existed to shield the run from in-flight session-20 edits; that
# session is committed as 4cc1387, and the defect-fix proof must
# compile the FIXED working tree.) Variant: ./build.sh [asan]
set -e
cd "$(dirname "$0")"            # scripts/stress_s20 (sources live here)
S="$PWD"
# Worktree-relative: the previous hardcode
# (/home/z/my-project/repos/clock) silently compiled whatever the MAIN
# checkout had checked out — a DIFFERENT branch's sources whenever the
# suite runs from a git worktree (session-30 caught it about to build
# s24-wip while auditing s30-hist at 58881df).
WT="$(cd "$S/../.." && pwd)"
OUT=/tmp/stress20/build
mkdir -p "$OUT"

REPO="$WT"
LVGL=${LVGL_SRC:-$REPO/managed_components/lvgl__lvgl}
[ -d "$LVGL/src" ] || LVGL=$(ls -d /home/z/.cache/Espressif/ComponentManager/service_*/lvgl__lvgl_9.6.0* 2>/dev/null | head -1)

# s31: pinned-tarball fallback, the same 4th step build_host_harness.sh
# has — a fresh CI checkout (or a clean worktree like this one) has
# neither the dev sandbox ComponentManager cache nor managed_components,
# so without this the stress build simply failed there. Same pinned
# upstream v9.6.0 URL + sha256 as the host harness (goldens byte-ident
# between tarball and managed-component source was verified S20).
if [ ! -d "$LVGL/src" ]; then
    LVGL_URL=https://github.com/lvgl/lvgl/archive/refs/tags/v9.6.0.tar.gz
    LVGL_SHA256=b20ee3acc1bba13c62d854f9ebd62e4c51e0b443b1e0225892e86442defa84df
    LVGL="$OUT/lvgl-9.6.0"
    if [ ! -d "$LVGL/src" ]; then
        echo "no LVGL source (no cache, no managed_components) — fetching pinned v9.6.0 tarball"
        curl -sSL -o "$OUT/lvgl-9.6.0.tar.gz" "$LVGL_URL" || exit 1
        echo "$LVGL_SHA256  $OUT/lvgl-9.6.0.tar.gz" | sha256sum -c - || exit 1
        tar xzf "$OUT/lvgl-9.6.0.tar.gz" -C "$OUT" \
            --wildcards "lvgl-9.6.0/src/*" "lvgl-9.6.0/include/*" \
            "lvgl-9.6.0/lvgl.h" "lvgl-9.6.0/lv_version.h" || exit 1
    fi
fi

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
EXTRA="-fpermissive -DCLOCK_HOST_BUILD"

# -I "$LVGL" (the component ROOT, after -I "$LVGL/src" so lvgl.h still
# resolves to src/lvgl.h first): mirrors the product build, where the
# ESP-IDF component system puts the LVGL component root on the include
# path. gltf_wallpaper.c's WP_PRESCALE gate is
# __has_include("src/draw/lv_draw_image_private.h") — that header is
# only reachable from the component root, and this harness compiles
# with CONFIG_CLOCK_GLT_WALLPAPER=1, so WITHOUT the root on the path
# the pre-scale compiles out while ui_clock_face.c still calls
# gltf_wallpaper_attach_scaled() -> undefined reference at link
# (exactly the break session-30's committed tree had: its 9/9 run used
# an include tweak that never got committed).
gcc -std=gnu11 -O1 -Wall $EXTRA $SAN -o "$OUT/stress_s20" \
  -I "$S/fake_idf" -I "$S" \
  -include "$S/fake_idf/sdkconfig.h" \
  -I "$WT/main/include" \
  -I "$WT/main/private" \
  -I "$LVGL/src" \
  -I "$LVGL" \
  -I "$WT/main/third_party/cgltf" \
  -I "$WT/main/third_party/stb" \
  "$S/stress_driver.c" \
  "$S/stress_model_fake.c" \
  "$S/fake_idf/driver/i2s_std_host.c" \
  "$WT/main/ui_clock_face.c" \
  "$WT/main/ui_theme.c" \
  "$WT/main/ui_calendar.c" \
  "$WT/main/ui_settings.c" \
  "$WT/main/ui_history.c" \
  "$WT/main/sensor_history.c" \
  "$WT/main/status_display.c" \
  "$WT/main/status_font.c" \
  "$WT/main/power_modes.c" \
  "$WT/main/wake_word.c" \
  "$WT/main/inmp441.c" \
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
