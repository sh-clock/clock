/*
 * ui_model_fake.c — host-harness implementations of the app-model API
 * the real UI code consumes (clock_app/power_modes/pps_time), so the
 * real ui_*.c / status_display.c / status_font.c run unmodified on the
 * host for visual audits.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include "clock_model.h"
#include "clock_app.h"
#include "power_modes.h"
#include "pps_time.h"
#include "sensor_hal.h"
#include "ui_theme.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

/* ---- the app object ---- */

static clock_app_t g_app;

clock_app_t *clock_app(void)
{
    return &g_app;
}

esp_err_t clock_app_init(void)
{
    return ESP_OK;
}

/* ---- fake calendar rows (what ui_calendar_refresh reads via
 * clock_row_cache_cal) ---- */

/* date_packed = (year-2000)<<9 | month<<5 | day. Seeds span the seeded
 * wall date (2026-12-12) + the following days; priorities 0..2 (a
 * priority of 0 renders the "!" marker in ui_calendar_refresh). */
static const clock_cal_bucket_t g_fake_cal[] = {
    { .events = {
        { .id = "d:11111111-1111-4111-8111-111111111111",
          .date_packed = (26u << 9) | (12u << 5) | 12u, .hh = 9, .mm = 30,
          .title = "Standup", .priority = 1 },
        { .id = "d:22222222-2222-4222-8222-222222222222",
          .date_packed = (26u << 9) | (12u << 5) | 12u, .hh = 18, .mm = 0,
          .title = "Dentist", .priority = 0 },
      }, .count = 2 },
    { .events = {
        { .id = "d:33333333-3333-4333-8333-333333333333",
          .date_packed = (26u << 9) | (12u << 5) | 14u, .hh = 7, .mm = 15,
          .title = "Flight to Tokyo", .priority = 2 },
      }, .count = 1 },
};

void clock_sensors_store(const clock_sensors_t *in)
{
    g_app.sensors.data = *in;
}

void clock_sensors_load(clock_sensors_t *out)
{
    *out = g_app.sensors.data;
}

size_t clock_row_cache_alarms(clock_alarm_t *out, size_t cap)
{
    size_t n = g_app.row_cache.alarm_count;
    if (n > cap) {
        n = cap;
    }
    memcpy(out, g_app.row_cache.alarms, n * sizeof(clock_alarm_t));
    return n;
}

void clock_row_cache_replace(const clock_alarm_t *alarms, size_t count)
{
    if (count > CLOCK_ALARM_MAX) {
        count = CLOCK_ALARM_MAX;
    }
    memcpy(g_app.row_cache.alarms, alarms, count * sizeof(clock_alarm_t));
    g_app.row_cache.alarm_count = count;
}

void clock_row_cache_cal(clock_cal_bucket_t *out, size_t *count_io)
{
    size_t n = g_app.row_cache.cal_bucket_count;
    if (n > *count_io) {
        n = *count_io;
    }
    memcpy(out, g_app.row_cache.cal_buckets, n * sizeof(clock_cal_bucket_t));
    *count_io = n;
}

void clock_settings_load(clock_settings_t *out)
{
    *out = g_app.settings;
}

void clock_settings_store(const clock_settings_t *in)
{
    g_app.settings = *in;
}

/* ---- power modes ---- */

static clock_mode_t g_mode = CLOCK_MODE_ACTIVE;
static bool s_alarm_active = false;   /* alarm banner visibility for the harness */

clock_mode_t power_modes_get(void)
{
    return g_mode;
}

void harness_alarm_set(bool on) { s_alarm_active = on; }
void power_modes_set(clock_mode_t m)
{
    g_mode = m;
}

/* ---- pps time ---- */

static time_t g_epoch;
static int32_t g_tz = 8 * 3600;

void clock_time_set_epoch(time_t t, int32_t tz)
{
    g_epoch = t;
    if (tz) {
        g_tz = tz;
    }
}

time_t clock_time_epoch(void)
{
    if (g_epoch == 0) {
        return time(NULL);   /* host wall clock when not seeded */
    }
    return g_epoch;
}

int32_t clock_time_tz_offset(void)
{
    return g_tz;
}

/* ---- sensor_hal (used by status_display for targets) ---- */

/* Fake sensors on: GPS fix, CO2, HR, lux, both radars. */
static clock_sensors_t g_fake_sensors = {
    .co2_ppm = 815.0f,
    .temperature_c = 22.5f,
    .humidity_pct = 45.0f,
    .co2_valid = true,
    .scd30_connected = true,
    .hr_valid = true,
    .heart_rate_bpm = 62,
    .presence = true,
    .ld6003_connected = true,
    .lux_valid = true,
    .lux = 137.0f,
    .veml7700_connected = true,
    .ld2450_present = true,
    .ld2450_connected = true,
    .ld2450_x_mm = -520,
    .ld2450_y_mm = 1480,
    .gps_connected = true,
    .gps_fix = true,
    .gps_sats = 9,
    .gps_signal = 4,
    .gps_uncertainty = 8,
};

void sensor_hal_ssd1306_statusbar(const clock_status_t *st, const clock_sensors_t *sn)
{
    (void)st;
    (void)sn;
}

/* harness helper: install the fake sensor snapshot */
void harness_set_fake_sensors(void)
{
    clock_sensors_store(&g_fake_sensors);
}

/* harness helper: install the fake calendar buckets (row cache the
 * calendar view renders; same struct clock_row_cache_cal serves) */
void harness_set_fake_cal(void)
{
    size_t n = sizeof(g_fake_cal) / sizeof(g_fake_cal[0]);
    memcpy(g_app.row_cache.cal_buckets, g_fake_cal, n * sizeof(clock_cal_bucket_t));
    g_app.row_cache.cal_bucket_count = n;
}

/* ---- alarm engine stubs for the harness (ui banner binds these) ---- */
#include <stdbool.h>
bool alarm_is_active(void) { return s_alarm_active; }
void alarm_user_silence(void) { s_alarm_active = false; }
void alarm_user_snooze(uint16_t minutes) { (void)minutes; s_alarm_active = false; }
