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
#include <string.h>
#include <lvgl.h>
#include <esp_log.h>

#include "ui_settings.h"
#include "ui_theme.h"
#include "ui_clock_face.h"
#include "clock_app.h"

static lv_obj_t *scr;
static lv_obj_t *panel;

#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
/* v5.2 setup channel widgets (created in ui_settings_init). */
static lv_obj_t *s_setup_status;
static lv_obj_t *s_setup_pass;
static lv_obj_t *s_setup_qr;
#endif

#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
/* Called from the bus rx task via setup_channel.c WITH display_lock
 * held (same pattern as ui_calendar_refresh). state: 1 = QR active
 * (unpaired), 2 = paired; qr/pass are NULL until an announce lands. */
void ui_settings_setup_update(int state, const char *qr, const char *pass)
{
    if (!scr) {
        return;   /* UI not initialized (degraded boot) */
    }
    if (s_setup_status) {
        lv_label_set_text(s_setup_status,
                          state == 2 ? "Paired — sync active"
                                     : "Scan to pair this clock");
    }
    if (s_setup_pass && pass) {
        lv_label_set_text(s_setup_pass, pass);
    }
#if LV_USE_QRCODE
    if (s_setup_qr) {
        if (state == 2) {
            /* Paired: the QR served its out-of-channel purpose. */
            lv_obj_add_flag(s_setup_qr, LV_OBJ_FLAG_HIDDEN);
        } else if (qr && lv_qrcode_update(s_setup_qr, qr, strlen(qr))
                            == LV_RESULT_OK) {
            lv_obj_clear_flag(s_setup_qr, LV_OBJ_FLAG_HIDDEN);
        }
    }
#else
    (void)qr;
#endif
}
#endif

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
    /* Same borderless transparent-row idiom as ui_calendar's add_day():
     * keeps the default theme's white card bg + 2px gray border off the
     * dark surface; text color set so labels don't inherit the theme's
     * dark card text. */
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(row, 8, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(row, ui_theme_palette()->on_surface, 0);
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
    /* Themed screen bg: without this the LVGL default theme paints its
     * light #F5F5F5 screen color around the dark panel. */
    ui_theme_apply(scr);
    panel = lv_obj_create(scr);
    lv_obj_set_size(panel, 460, 400);
    lv_obj_align(panel, LV_ALIGN_BOTTOM_LEFT, 10, -10);
    lv_obj_set_style_bg_color(panel, ui_theme_palette()->surface, 0);
    lv_obj_set_style_radius(panel, 24, 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    /* Column layout (same pattern as ui_calendar's panel): without it
     * every row defaults to the top-left corner and they stack, leaving
     * the lower ~80% of the panel blank. M3 list: top-aligned, rows
     * separated by a small gap. */
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_all(panel, 8, 0);
    lv_obj_set_style_pad_row(panel, 4, 0);

    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text(title, "Settings");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    /* Primary header color, matching the calendar title (the default
     * theme's card text color would be illegible on the dark surface). */
    lv_obj_set_style_text_color(title, ui_theme_palette()->primary, 0);

    row_slider(panel, "Night lux threshold (lx)", 0, 100,
               s.night_lux_threshold, 0);
    row_slider(panel, "Alarm volume (%)", 0, 100, s.alarm_volume_max, 1);
    row_slider(panel, "Absence timeout (min)", 1, 240, s.absence_timeout_min, 2);

    lv_obj_t *row = lv_obj_create(panel);
    lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(row, 8, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(row, ui_theme_palette()->on_surface, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, "Alarm may cross night/day boundary");
    lv_obj_set_flex_grow(l, 1);
    lv_obj_t *sw = lv_switch_create(row);
    if (s.alarm_override_schedule) {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(sw, switch_cb, LV_EVENT_VALUE_CHANGED, NULL);

#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
    /* v5.2 setup channel: pairing panel — QR of the C61's X25519 pub +
 * password (out-of-channel artifact, NOT encrypted; format per
 * bus_proto.h). Real QR via lv_qrcode (LVGL 9.2+/9.6 libs/qrcode,
 * CONFIG_LV_USE_QRCODE); payload fallback as text if the lib is off. */
    {
        lv_obj_t *row2 = lv_obj_create(panel);
        lv_obj_set_size(row2, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_style_pad_all(row2, 8, 0);
        lv_obj_set_style_border_width(row2, 0, 0);
        lv_obj_set_style_bg_opa(row2, LV_OPA_TRANSP, 0);
        lv_obj_set_style_text_color(row2, ui_theme_palette()->on_surface, 0);
        lv_obj_set_flex_flow(row2, LV_FLEX_FLOW_ROW);

        lv_obj_t *col = lv_obj_create(row2);
        lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_all(col, 0, 0);
        lv_obj_set_style_border_width(col, 0, 0);
        lv_obj_set_style_bg_opa(col, LV_OPA_TRANSP, 0);
        lv_obj_set_style_text_color(col, ui_theme_palette()->on_surface, 0);
        lv_obj_t *t2 = lv_label_create(col);
        lv_label_set_text(t2, "Device pairing");
        lv_obj_set_style_text_font(t2, &lv_font_montserrat_20, 0);
        s_setup_status = lv_label_create(col);
        lv_label_set_text(s_setup_status, "Waiting for engine...");
        s_setup_pass = lv_label_create(col);
        lv_label_set_text(s_setup_pass, "");
        /* Real announce pass is a 32-char base32 string: at montserrat_20
         * it measures ~446 px, which overflows the 428 px inner panel and
         * pushes the QR past the panel edge where LVGL clips it (the QR
         * must be visible unscrolled — it is the out-of-channel pairing
         * artifact). Wrap at 300 px so it stays beside the 100 px QR. */
        lv_label_set_long_mode(s_setup_pass, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(s_setup_pass, 300);
#if LV_USE_QRCODE
        s_setup_qr = lv_qrcode_create(row2);
        lv_qrcode_set_size(s_setup_qr, 100);
        lv_qrcode_set_dark_color(s_setup_qr, lv_color_hex(0x000000));
        lv_qrcode_set_light_color(s_setup_qr, lv_color_hex(0xFFFFFF));
        lv_obj_add_flag(s_setup_qr, LV_OBJ_FLAG_HIDDEN);
#else
        s_setup_qr = NULL;
#endif
    }
#endif

    /* Swipe anywhere on the view cycles to the next one. */
    ui_view_attach_gesture(scr);
}
