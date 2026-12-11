/*
 * ui_clock_face.c — main display: HH:MM:SS clock with sensor chips in
 * the right-hand corner (CO2, heart rate, temperature, humidity per the
 * plan). Wallpaper slot renders the glTF scene in ACTIVE mode only;
 * NIGHT_STANDBY forces a pure black background.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <string.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_app.h"
#include "power_modes.h"
#include "ui_clock_face.h"
#include "ui_theme.h"
#include "pps_time.h"

static lv_obj_t *scr;
static lv_obj_t *time_label;
static lv_obj_t *chips[4];
static lv_obj_t *wallpaper;
static char chip_texts[4][32];

static void build_face(void)
{
    if (scr) {
        lv_obj_del(scr);
    }
    scr = lv_obj_create(NULL);
    ui_theme_apply(scr);

    /* Wallpaper layer: in ACTIVE the glTF scene draws here (runtime
     * attaches); every other mode is pure black. */
    wallpaper = lv_obj_create(scr);
    lv_obj_set_size(wallpaper, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(wallpaper, lv_color_hex(0x000000), 0);
    lv_obj_set_style_border_width(wallpaper, 0, 0);
    lv_obj_center(wallpaper);

    /* Time: HH:MM:SS, display-large. */
    time_label = lv_label_create(scr);
    ui_style_time_label(time_label);
    lv_obj_align(time_label, LV_ALIGN_CENTER, 0, -40);
    lv_label_set_text(time_label, "00:00:00");

    /* Sensor chips, right-hand corner column: CO2, HR, temp, humidity. */
    static const char *icons[4] = {"CO2", "HR", "TMP", "HUM"};
    for (int i = 0; i < 4; i++) {
        chips[i] = lv_obj_create(scr);
        ui_style_chip(chips[i]);
        lv_obj_set_size(chips[i], 128, 44);
        lv_obj_align(chips[i], LV_ALIGN_TOP_RIGHT, -12, 8 + i * 52);
        lv_obj_t *l = lv_label_create(chips[i]);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 4, 0);
        lv_label_set_text_fmt(l, "%s %s", icons[i], chip_texts[i]);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
    }

    lv_scr_load(scr);
}

void ui_clock_face_init(void)
{
    memset(chip_texts, 0, sizeof(chip_texts));
    build_face();
}

/* Called once per second (from the LVGL timer / second tick). */
void ui_clock_face_tick(void)
{
    if (!time_label) {
        return;
    }
    time_t local = clock_time_epoch() + clock_time_tz_offset();
    struct tm tmv;
    localtime_r(&local, &tmv);
    char buf[16];
    strftime(buf, sizeof(buf), "%H:%M:%S", &tmv);
    lv_label_set_text(time_label, buf);

    clock_sensors_t sn;
    clock_sensors_load(&sn);
    /* CO2: honest "----" when disconnected (user requirement) */
    if (!sn.scd30_connected || !sn.co2_valid) {
        strncpy(chip_texts[0], "----", sizeof(chip_texts[0]));
    } else {
        snprintf(chip_texts[0], sizeof(chip_texts[0]), "%dppm",
                 (int)sn.co2_ppm);
    }
    if (!sn.ld6003_connected) {
        strncpy(chip_texts[1], "----", sizeof(chip_texts[1]));
    } else if (sn.hr_valid) {
        snprintf(chip_texts[1], sizeof(chip_texts[1]), "%dbpm",
                 sn.heart_rate_bpm);
    } else {
        strncpy(chip_texts[1], "----", sizeof(chip_texts[1]));
    }
    if (!sn.scd30_connected) {
        strncpy(chip_texts[2], "----", sizeof(chip_texts[2]));
    } else {
        snprintf(chip_texts[2], sizeof(chip_texts[2]), "%.1fC",
                 (double)sn.temperature_c);
    }
    if (!sn.scd30_connected) {
        strncpy(chip_texts[3], "----", sizeof(chip_texts[3]));
    } else {
        snprintf(chip_texts[3], sizeof(chip_texts[3]), "%.0f%%",
                 (double)sn.humidity_pct);
    }

    /* Refresh chips: label is first child. */
    for (int i = 0; i < 4; i++) {
        lv_obj_t *l = lv_obj_get_child(chips[i], 0);
        if (l) {
            lv_label_set_text_fmt(l, "%s", chip_texts[i]);
        }
    }

    /* Night standby re-themes the face (black + orange). */
    static clock_mode_t last_mode;
    clock_mode_t m = power_modes_get();
    if (m != last_mode) {
        last_mode = m;
        build_face();
    }
}
