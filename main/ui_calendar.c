/*
 * ui_calendar.c — calendar view (KashCal-inspired list of today + next
 * 7 days rendered from the cached cal buckets; events with priority
 * ordering). Read-only on the clock (phone forks own the rows).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <lvgl.h>

#include "ui_calendar.h"
#include "clock_app.h"
#include "ui_theme.h"
#include "ui_clock_face.h"

static lv_obj_t *scr;
static lv_obj_t *panel;

/* Home-TZ day arithmetic source (§12 "renders today + next 7 days"):
 * the same epoch+tz the clock face renders from. */
static time_t calendar_local_now(void)
{
    extern time_t clock_time_epoch(void);
    extern int32_t clock_time_tz_offset(void);
    return clock_time_epoch() + clock_time_tz_offset();
}

static void add_day(lv_obj_t *parent, const char *date, const char *text)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(row, 6, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);

    lv_obj_t *d = lv_label_create(row);
    lv_label_set_text(d, date);
    lv_obj_set_style_text_font(d, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(d, ui_theme_palette()->primary, 0);

    lv_obj_t *t = lv_label_create(row);
    lv_label_set_text(t, text);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_14, 0);
    /* Explicit on-surface color: the transparent row would otherwise
     * pass the default theme's dark card text color through to this
     * label (illegible on the dark panel, same class as the title). */
    lv_obj_set_style_text_color(t, ui_theme_palette()->on_surface, 0);
    lv_obj_align(t, LV_ALIGN_TOP_RIGHT, 0, 0);
}

void ui_calendar_init(void)
{
    /* Own screen: hidden until ui_calendar_show() (the clock-face screen
     * is deleted+rebuilt on mode changes — panels parented to it would be
     * deleted too, leaving this pointer dangling). */
    scr = lv_obj_create(NULL);
    /* Themed screen bg: without this the LVGL default theme paints its
     * light #F5F5F5 screen color around the dark panel. */
    ui_theme_apply(scr);
    panel = lv_obj_create(scr);
    /* Real card size: an unsized panel falls back to LVGL's 130x130
     * default box (2.3% of the 800x480 canvas). M3 card pinned to the
     * bottom with the same 16px margin the ALARM banner uses.
     * Canvas-aware (audit 2b / s3hw layout gate): the classic 720x420
     * card is kept byte-identically at >=800x480 (the golden gate pins
     * it); a smaller canvas (the S3 tester's 480x320 ILI9488, the
     * QEMU sim panel) derives the card from the live display
     * resolution — the hardcoded 720 px clipped 240 px off each side
     * there. */
    {
        int32_t pw = 720, ph = 420;
        lv_display_t *d = lv_display_get_default();
        if (d) {
            int32_t w = lv_display_get_horizontal_resolution(d);
            int32_t h = lv_display_get_vertical_resolution(d);
            if (w < 800 || h < 480) {
                pw = w - 32;
                ph = h - 32;
                if (pw > 720) { pw = 720; }
                if (ph > 420) { ph = 420; }
            }
        }
        lv_obj_set_size(panel, pw, ph);
    }
    lv_obj_align(panel, LV_ALIGN_BOTTOM_MID, 0, -16);
    lv_obj_set_style_bg_color(panel, ui_theme_palette()->surface, 0);
    lv_obj_set_style_radius(panel, 24, 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_pad_all(panel, 8, 0);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);

    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text(title, "Calendar");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    /* Same primary color the date labels get — without it the title
     * inherits the default theme's card text color (#212121-ish) and
     * is illegible on the dark surface. */
    lv_obj_set_style_text_color(title, ui_theme_palette()->primary, 0);

    /* Swipe anywhere on the view cycles to the next one. */
    ui_view_attach_gesture(scr);
}

/* Refresh from the row cache; called after a ROWS_BATCH lands. */
void ui_calendar_show(void)
{
    if (scr) {
        lv_scr_load(scr);
    }
}

void ui_calendar_refresh(void)
{
    if (!panel) {
        return;
    }
    /* Clear existing children except the title (index 0). */
    while (lv_obj_get_child_count(panel) > 1) {
        lv_obj_t *c = lv_obj_get_child(panel, lv_obj_get_child_count(panel) - 1);
        lv_obj_del(c);
    }

    /* §12 reader rule: render TODAY + the next 7 days from the cache
     * (the sliding window is [today-1 .. today+21]; events outside the
     * 8-day view stay cached but are not rendered).
     *
     * Stack discipline: this runs on the bus rx task (4 KB) and the
     * LVGL pump task — no whole-cache snapshot (23 buckets ~40 KB) and
     * no 8-day event matrix. One day at a time: the model layer
     * collects that day's events under the row-cache lock into a
     * single static day buffer (safe: every caller holds display_lock
     * — the bus rx path takes it explicitly, the gesture/view path
     * runs inside the LVGL pump). */
    struct tm today;
    time_t local = calendar_local_now();
    localtime_r(&local, &today);

    bool any = false;
    for (int day = 0; day < 8; day++) {
        /* calendar-day arithmetic (tm_mday += day + mktime normalize —
         * never seconds arithmetic, which drifts across DST); noon
         * dodges the transition hours entirely */
        struct tm d = today;
        d.tm_mday += day;
        d.tm_hour = 12;
        d.tm_min = 0;
        d.tm_sec = 0;
        mktime(&d);
        int y = d.tm_year + 1900, m = d.tm_mon + 1, dd = d.tm_mday;
        /* Wire format is yyyy-mm-dd: clamp to the documented range so the
         * packed date and the snprintf directives stay provably in-bounds
         * (gcc-15 -Wformat-truncation needs the range visible here; on a
         * sane clockbase mktime never leaves these bounds — a value
         * outside them means a corrupt timebase, already garbage to the
         * packed date either way). */
        if (y < 1000) y = 1000; else if (y > 9999) y = 9999;
        if (m < 1) m = 1; else if (m > 12) m = 12;
        if (dd < 1) dd = 1; else if (dd > 31) dd = 31;
        uint16_t packed = (uint16_t)(((y - 2000) << 9) | (m << 5) | dd);
        char date[16];
        snprintf(date, sizeof(date), "%04d-%02d-%02d", y, m, dd);

        static clock_cal_event_t ev[CLOCK_CAL_EVENTS_MAX];
        size_t evn = clock_row_cache_cal_events(packed, ev,
                                                CLOCK_CAL_EVENTS_MAX);
        if (evn == 0) {
            continue;
        }
        any = true;

        /* sort by (hh, mm, priority) — insertion sort; n <= 16 */
        for (size_t i = 1; i < evn; i++) {
            clock_cal_event_t key = ev[i];
            size_t j = i;
            while (j > 0 &&
                   (ev[j - 1].hh > key.hh ||
                    (ev[j - 1].hh == key.hh && ev[j - 1].mm > key.mm) ||
                    (ev[j - 1].hh == key.hh && ev[j - 1].mm == key.mm &&
                     ev[j - 1].priority > key.priority))) {
                ev[j] = ev[j - 1];
                j--;
            }
            ev[j] = key;
        }

        for (size_t i = 0; i < evn; i++) {
            char line[80];
            snprintf(line, sizeof(line), "%02u:%02u %s%s",
                     ev[i].hh, ev[i].mm, ev[i].title,
                     ev[i].priority == 0 ? " !" : "");
            add_day(panel, date, line);
        }
    }
    if (!any) {
        /* honest empty state: an always-blank panel looks broken */
        lv_obj_t *e = lv_label_create(panel);
        lv_label_set_text(e, "No upcoming events");
        lv_obj_set_style_text_font(e, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(e, ui_theme_palette()->on_surface, 0);
    }
}
