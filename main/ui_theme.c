/*
 * ui_theme.c — Material Design 3 inspired theme (user requirement:
 * "minimal and inspired by material design: https://m3.material.io/").
 * Palette and type scale chosen from M3 dark/light tonal surfaces;
 * night modes switch to the orange-on-black variant per the plan.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include "ui_theme.h"
#include <lvgl.h>
#include "clock_app.h"
#include "power_modes.h"

static void apply_palette(lv_obj_t *scr, const ui_palette_t *p)
{
    lv_obj_set_style_bg_color(scr, p->bg, 0);
    lv_obj_set_style_text_color(scr, p->on_surface, 0);
}

const ui_palette_t *ui_theme_palette(void)
{
    /* M3 dark scheme tones: surface #131318, on-surface #E6E1E5,
     * primary #ACB3F2 (tonal 80), error #F2B8B5. Night standby:
     * pure black surface + orange #FFB56B text (per plan: black
     * wallpaper, orange text for the eyes). */
    static ui_palette_t dark, night;
    static bool init = false;
    if (!init) {
        init = true;
        dark = (ui_palette_t){
            .bg        = lv_color_hex(0x131318),
            .surface   = lv_color_hex(0x1D1B20),
            .on_surface = lv_color_hex(0xE6E1E5),
            .primary   = lv_color_hex(0xACB3F2),
            .secondary = lv_color_hex(0xCAC4D0),
            .error     = lv_color_hex(0xF2B8B5),
        };
        night = (ui_palette_t){
            .bg        = lv_color_hex(0x000000),
            .surface   = lv_color_hex(0x000000),
            .on_surface = lv_color_hex(0xFFB56B),
            .primary   = lv_color_hex(0xFFB56B),
            .secondary = lv_color_hex(0x7A5A44),
            .error     = lv_color_hex(0xFFB4AB),
        };
    }
    clock_mode_t m = power_modes_get();
    return (m == CLOCK_MODE_NIGHT_STANDBY || m == CLOCK_MODE_NIGHT_SLEEP)
        ? &night : &dark;
}

void ui_theme_apply(lv_obj_t *scr)
{
    const ui_palette_t *p = ui_theme_palette();
    apply_palette(scr, p);
}

/* M3 type scale used by the clock: display-large 57px for the time,
 * body-medium 14px for sensor chips, label-large 14px bold for
 * headers. Numbers rendered with Montserrat per LVGL defaults. */
void ui_style_time_label(lv_obj_t *label)
{
    lv_obj_set_style_text_font(label, &lv_font_montserrat_48, 0);
    const ui_palette_t *p = ui_theme_palette();
    lv_obj_set_style_text_color(label, p->on_surface, 0);
}

void ui_style_chip(lv_obj_t *obj)
{
    const ui_palette_t *p = ui_theme_palette();
    lv_obj_set_style_bg_color(obj, p->surface, 0);
    lv_obj_set_style_text_color(obj, p->on_surface, 0);
    lv_obj_set_style_radius(obj, 16, 0);           // M3 rounded shape
    lv_obj_set_style_pad_all(obj, 8, 0);
    /* No default-theme card border: lv_obj keeps LVGL's 2px #E0E0E0
     * border otherwise, which reads as a gray frame around every chip
     * and the ALARM banner — on the night surface (pure black) that
     * violates the orange-on-black spec. */
    lv_obj_set_style_border_width(obj, 0, 0);
}
