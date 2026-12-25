#!/bin/bash
# build_host_harness.sh — compile the host visual-audit harness:
# real ui_*.c/status_*.c + real LVGL (managed component) + fake IDF headers
# + the model fake + the REAL sensors_sim.c (its fault-injection knobs are
# the harness's fault-scenario source) with sim_hw_host_stub.c standing in
# for the sim_hw emulator API sensors_sim.c references.
# Produces scripts/host_harness/ui_visual_harness.
set -e
cd "$(dirname "$0")/../.."   # repo root

# LVGL source, in priority order:
#  1. $LVGL_SRC (explicit override: pinned builds, experiments)
#  2. the Espressif ComponentManager cache copy (dev sandbox)
#  3. managed_components/lvgl__lvgl (present after any idf.py build)
#  4. pinned upstream LVGL v9.6.0 tarball, sha256-verified, extracted
#     into scripts/host_harness/build/ (a fresh CI checkout has
#     neither the cache nor the untracked managed_components — the
#     build used to break there; this closes the "source glob depends
#     on an untracked component cache" defect)
# Verified S20: a build from (4) renders PPMs byte-identical to (3):
# the trees differ only in src/draw/espressif/ppa/lv_draw_ppa_buf.c
# (IDF version guards, dead code on host), so golden snapshots hold
# for either source path.
LVGL=${LVGL_SRC:-$(ls -d /home/z/.cache/Espressif/ComponentManager/service_*/lvgl__lvgl_9.6.0* 2>/dev/null | head -1)}
if [ -z "$LVGL" ] || [ ! -d "$LVGL/src" ]; then LVGL=managed_components/lvgl__lvgl; fi
if [ ! -d "$LVGL/src" ]; then
    LVGL_URL=https://github.com/lvgl/lvgl/archive/refs/tags/v9.6.0.tar.gz
    LVGL_SHA256=b20ee3acc1bba13c62d854f9ebd62e4c51e0b443b1e0225892e86442defa84df
    LVGL=scripts/host_harness/build/lvgl-9.6.0
    if [ ! -d "$LVGL/src" ]; then
        echo "no LVGL source (no cache, no managed_components) — fetching pinned v9.6.0 tarball"
        mkdir -p scripts/host_harness/build
        curl -sSL -o scripts/host_harness/build/lvgl-9.6.0.tar.gz "$LVGL_URL" || exit 1
        echo "$LVGL_SHA256  scripts/host_harness/build/lvgl-9.6.0.tar.gz" | sha256sum -c - || exit 1
        tar xzf scripts/host_harness/build/lvgl-9.6.0.tar.gz -C scripts/host_harness/build \
            --wildcards "lvgl-9.6.0/src/*" "lvgl-9.6.0/include/*" "lvgl-9.6.0/lvgl.h" "lvgl-9.6.0/lv_version.h" || exit 1
    fi
fi
OUT=scripts/host_harness/ui_visual_harness

# Opt-in ASan build (crash triage): ASAN=1 ./build_host_harness.sh
# builds ui_visual_harness_asan with -fsanitize=address -g (same sources,
# same flags otherwise). The default binary and its PPMs stay identical.
EXTRA_CFLAGS="-fsanitize=address -fno-omit-frame-pointer -g"
if [ -n "$ASAN" ] && [ "$ASAN" != "0" ]; then
    OUT=scripts/host_harness/ui_visual_harness_asan
    EXTRA_CFLAGS="-fsanitize=address -fno-omit-frame-pointer -g"
fi

# libs/ stays excluded EXCEPT src/libs/qrcode/: lv_qrcode.c
# (src/widgets/qrcode, LV_USE_QRCODE) hard-depends on qrcodegen.c
# under src/libs/qrcode — pull in exactly that dir, not the whole
# libs/ tree (fatfs, thorvg, gif, ... would break the host build).
# (grep -P negative lookahead — GNU grep only, host tool.)

gcc -std=gnu11 -O1 -D_DEFAULT_SOURCE -o "$OUT" $EXTRA_CFLAGS \
  -I scripts/host_harness \
  -I scripts/host_harness/fake_idf \
  -include scripts/host_harness/fake_idf/sdkconfig.h \
  -I main/include \
  -I "$LVGL/src" \
  scripts/host_harness/ui_visual_harness.c \
  scripts/host_harness/ui_model_fake.c \
  scripts/host_harness/sim_hw_host_stub.c \
  main/sensors_sim.c \
  main/ld6003_frame.c \
  main/wake_word.c \
  main/ui_clock_face.c \
  main/ui_theme.c \
  main/ui_calendar.c \
  main/ui_settings.c \
  main/ui_history.c \
  main/status_display.c \
  main/status_font.c \
  $(find "$LVGL"/src -name "*.c" \
    | grep -vE "/(drivers|osal|3d|others|debugging|font/(freetype|font_manager|binfont_loader|imgfont)|draw/convert/(helium|neon)/)" \
    | grep -vP "/libs/(?!qrcode/)" ) \
  -lm scripts/host_harness/lv_os_stub.c
echo "harness built: $OUT"
