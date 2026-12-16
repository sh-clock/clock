#pragma once
/*
 * ui_theme.h — MD3-inspired theme helpers.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    lv_color_t bg;
    lv_color_t surface;
    lv_color_t on_surface;
    lv_color_t primary;
    lv_color_t secondary;
    lv_color_t error;
} ui_palette_t;

const ui_palette_t *ui_theme_palette(void);
void ui_theme_apply(lv_obj_t *scr);
void ui_style_time_label(lv_obj_t *label);
void ui_style_chip(lv_obj_t *obj);

#ifdef __cplusplus
}
#endif
