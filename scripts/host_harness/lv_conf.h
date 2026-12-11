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
