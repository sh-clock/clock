/*
 * ui_settings.c — local settings UI (Material Design 3 style list):
 * night/day schedule, lux threshold, alarm volume/ramp, absence
 * timeout, alarm schedule-override. Two-way sync: edits persist to NVS
 * and are reflected on the phone at next sync (phone owns rows; local
 * settings are device-side only per the plan's "The user has the
 * option to set ALL options ... local ui to set alarms and events").
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <lvgl.h>
#include <esp_log.h>

#include "ui_settings.h"
#include "ui_theme.h"
#include "ui_clock_face.h"
#include "clock_app.h"

static lv_obj_t *scr;
static lv_obj_t *panel;

static void slider_cb(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    int v = (int)lv_slider_get_value(slider);
    clock_settings_t s;
    clock_settings_load(&s);
    switch ((intptr_t)lv_event_get_user_data(e)) {
    case 0: s.night_lux_threshold = (uint16_t)v; break;
    case 1: s.alarm_volume_max = (uint8_t)v; break;
    case 2: s.absence_timeout_min = (uint16_t)v; break;
    }
    clock_settings_store(&s);
}

static void switch_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    clock_settings_t s;
    clock_settings_load(&s);
    s.alarm_override_schedule = lv_obj_has_state(sw, LV_STATE_CHECKED);
    clock_settings_store(&s);
}

static lv_obj_t *row_slider(lv_obj_t *parent, const char *label,
                            int min, int max, int val, intptr_t tag)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(row, 8, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);

    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, label);
    lv_obj_set_flex_grow(l, 1);

    lv_obj_t *slider = lv_slider_create(row);
    lv_slider_set_range(slider, min, max);
    lv_slider_set_value(slider, val, LV_ANIM_OFF);
    lv_obj_set_width(slider, 220);
    lv_obj_add_event_cb(slider, slider_cb, LV_EVENT_VALUE_CHANGED, (void *)tag);
    return row;
}

void ui_settings_show(void)
{
    if (scr) {
        lv_scr_load(scr);
    }
}

void ui_settings_init(void)
{
    clock_settings_t s;
    clock_settings_load(&s);

    /* Own screen: hidden until ui_settings_show(). */
    scr = lv_obj_create(NULL);
    panel = lv_obj_create(scr);
    lv_obj_set_size(panel, 460, 400);
    lv_obj_align(panel, LV_ALIGN_BOTTOM_LEFT, 10, -10);
    lv_obj_set_style_bg_color(panel, ui_theme_palette()->surface, 0);
    lv_obj_set_style_radius(panel, 24, 0);
    lv_obj_set_style_border_width(panel, 0, 0);

    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text(title, "Settings");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);

    row_slider(panel, "Night lux threshold (lx)", 0, 100,
               s.night_lux_threshold, 0);
    row_slider(panel, "Alarm volume (%)", 0, 100, s.alarm_volume_max, 1);
    row_slider(panel, "Absence timeout (min)", 1, 240, s.absence_timeout_min, 2);

    lv_obj_t *row = lv_obj_create(panel);
    lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(row, 8, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, "Alarm may cross night/day boundary");
    lv_obj_set_flex_grow(l, 1);
    lv_obj_t *sw = lv_switch_create(row);
    if (s.alarm_override_schedule) {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(sw, switch_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* Swipe anywhere on the view cycles to the next one. */
    ui_view_attach_gesture(scr);
}
