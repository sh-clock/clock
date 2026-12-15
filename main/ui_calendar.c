/*
 * ui_calendar.c — calendar view (KashCal-inspired list of today + next
 * 7 days rendered from the cached cal buckets; events with priority
 * ordering). Read-only on the clock (phone forks own the rows).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <string.h>
#include <lvgl.h>

#include "ui_calendar.h"
#include "clock_app.h"
#include "ui_theme.h"
#include "ui_clock_face.h"

static lv_obj_t *scr;
static lv_obj_t *panel;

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
     * bottom with the same 16px margin the ALARM banner uses. */
    lv_obj_set_size(panel, 720, 420);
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

    clock_cal_bucket_t buckets[23];
    size_t n = 23;
    clock_row_cache_cal(buckets, &n);
    for (size_t b = 0; b < n && b < 8; b++) {
        /* sort events by (hh, mm) within the bucket */
        const clock_cal_bucket_t *bk = &buckets[b];
        for (uint8_t i = 0; i < bk->count; i++) {
            char line[80];
            snprintf(line, sizeof(line), "%02u:%02u %s%s",
                     bk->events[i].hh, bk->events[i].mm, bk->events[i].title,
                     bk->events[i].priority == 0 ? " !" : "");
            char date[16];
            int y = 2000 + ((bk->events[i].date_packed >> 9) & 0x7F);
            int m = (bk->events[i].date_packed >> 5) & 0x0F;
            int d = bk->events[i].date_packed & 0x1F;
            snprintf(date, sizeof(date), "%04d-%02d-%02d", y, m, d);
            add_day(panel, date, line);
        }
    }
}
