/* lv_conf.h — host harness LVGL config (minimal, monserrat fonts on) */
#pragma once
#define LV_COLOR_DEPTH 24
#define LV_MEM_SIZE (256 * 1024U)
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_28 1
#define LV_FONT_MONTSERRAT_48 1
#define LV_USE_FONT_DEFAULT 1
#define LV_USE_LABEL 1
#define LV_USE_OBJ 1
#define LV_USE_BUILTIN_MALLOC lvgl_builtin_malloc
#define LV_TICK_CUSTOM 0
#define LV_USE_OS LV_OS_NONE
#define LV_USE_STDLIB_STRING 1
#define LV_USE_STDLIB_MALLOC 1
#define LV_USE_STDLIB_SPRINTF 1
/* QR code widget stays OFF in the harness: the widget source
 * (src/widgets/qrcode/lv_qrcode.c) IS built, but it hard-depends on
 * qrcodegen.c which lives under LVGL src/libs/ — and
 * build_host_harness.sh excludes src/libs from the compile, so
 * LV_USE_QRCODE 1 fails to link (undefined qrcodegen_* refs).
 * The settings panel renders the unpaired state without a QR
 * (status + password text) — that path is what the harness audits. */
#define LV_USE_QRCODE 0
