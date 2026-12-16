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
/* QR code widget ON: build_host_harness.sh now compiles exactly
 * src/libs/qrcode/qrcodegen.c (the only file lv_qrcode.c —
 * src/widgets/qrcode — needs from src/libs); the rest of libs/ stays
 * excluded. This makes the settings panel's pairing QR render in the
 * harness, so "settings shows the pairing QR when unpaired" is
 * visually auditable on host. Canvas (lv_qrcode subclasses
 * lv_canvas_class) defaults to LV_USE_CANVAS 1 with no Kconfig. */
#define LV_USE_QRCODE 1
