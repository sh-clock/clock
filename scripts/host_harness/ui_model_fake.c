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
#include "alarm_engine.h"
#include "display.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

/* ---- the app object ---- */

/* Settings seeded with the REAL defaults (clock_settings_defaults in
 * clock_app.c, which is not compiled into the host harness): the
 * settings screen must snap with the values a first-boot device
 * shows (22:00 / 07:00 / 5 lx / override on / 60% / 120 s / 10 min /
 * wallpaper on / 100%), not zeroes. */
static clock_app_t g_app = {
    .settings = {
        .night_start_hh = 22, .night_start_mm = 0,
        .day_start_hh = 7, .day_start_mm = 0,
        .night_lux_threshold = 5,
        .alarm_override_schedule = true,
        .alarm_volume_max = 60,
        .alarm_ramp_seconds = 120,
        .absence_timeout_min = 10,
        .wallpaper_on = true,
        .display_brightness = 100,
    },
};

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

/* ---- display backlight stub: the harness has no LEDC PWM; record the
 * last percent the settings screen pushed so the harness can prove the
 * UI -> executor wiring (display.c's real path drives the LEDC duty). */

static int s_backlight_pct = 100;

void display_set_backlight(uint8_t pct)
{
    s_backlight_pct = pct;
}

int harness_backlight_pct(void)
{
    return s_backlight_pct;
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

/* ---- fake alarm rows (what the settings per-alarm picker reads via
 * clock_row_cache_alarms): two weekly + one require_exit once-alarm,
 * the shape the phone app syncs. */

static const clock_alarm_t g_fake_alarms[] = {
    { .id = "alm:11111111-1111-4111-8111-111111111111",
      .kind = CLOCK_ALARM_WEEKLY, .days = 0x1F, .hh = 7, .mm = 0,
      .label = "Weekday wake", .enabled = true },
    { .id = "alm:22222222-2222-4222-8222-222222222222",
      .kind = CLOCK_ALARM_WEEKLY, .days = 0x40, .hh = 9, .mm = 30,
      .label = "Weekend run", .enabled = true },
    { .id = "alm:33333333-3333-4333-8333-333333333333",
      .kind = CLOCK_ALARM_ONCE, .date_packed = (26u << 9) | (12u << 5) | 25u,
      .hh = 6, .mm = 45, .label = "Flight", .enabled = true,
      .require_exit = true },
};

void harness_set_fake_alarms(void)
{
    size_t n = sizeof(g_fake_alarms) / sizeof(g_fake_alarms[0]);
    memcpy(g_app.row_cache.alarms, g_fake_alarms, n * sizeof(clock_alarm_t));
    g_app.row_cache.alarm_count = n;
}

/* ---- alarm_opts fake (the REAL one persists per-alarm records in
 * NVS, alarm_state.c; the host harness keeps them in memory — enough
 * to prove the UI -> record wiring end-to-end on the host). ---- */

#define FAKE_OPTS_MAX 16

static struct {
    char        id[48];
    alarm_opts_t o;
    bool        used;
} g_opts[FAKE_OPTS_MAX];

static int opts_slot(const char *id, bool create)
{
    int free_i = -1;
    for (int i = 0; i < FAKE_OPTS_MAX; i++) {
        if (g_opts[i].used && strcmp(g_opts[i].id, id) == 0) {
            return i;
        }
        if (!g_opts[i].used && free_i < 0) {
            free_i = i;
        }
    }
    if (create && free_i >= 0) {
        snprintf(g_opts[free_i].id, sizeof(g_opts[free_i].id), "%s", id);
        g_opts[free_i].used = true;
        return free_i;
    }
    return -1;
}

bool alarm_opts_load(const char *alm_id, alarm_opts_t *out)
{
    int i = opts_slot(alm_id, false);
    if (i < 0 || !(g_opts[i].o.flags & ALARM_OPT_ARMED)) {
        return false;
    }
    if (out) {
        *out = g_opts[i].o;
    }
    return true;
}

void alarm_opts_store(const char *alm_id, const alarm_opts_t *o)
{
    int i = opts_slot(alm_id, true);
    if (i >= 0) {
        g_opts[i].o = *o;
    }
}

void alarm_opts_clear(const char *alm_id)
{
    int i = opts_slot(alm_id, false);
    if (i >= 0) {
        g_opts[i].used = false;
    }
}

/* ---- alarm engine stubs for the harness (ui banner binds these) ---- */
#include <stdbool.h>
bool alarm_is_active(void) { return s_alarm_active; }
void alarm_user_silence(void) { s_alarm_active = false; }
void alarm_user_snooze(uint16_t minutes) { (void)minutes; s_alarm_active = false; }

/* ---- setup-channel announce fake (pairing QR material) ----
 *
 * Mirrors what setup_channel.c does when the C61's SETUP_ANNOUNCE
 * lands (setup_channel_on_announce): it fills s_qr with
 * "shclock1|<pass32>|<pub64hex>" and s_pass_ui with the 32-char
 * base32 password, then ui_notify(1) feeds both to
 * ui_settings_setup_update(1, s_qr, s_pass_ui) — the QR encodes
 * password AND pubkey (one 106-char payload), the pass is also shown
 * as text. The construction below is byte-identical to
 * setup_channel.c (snprintf + lowercase-hex loop at offset 42), run
 * on a real bus_setup_announce_t shape (pub[32] + pass[33]; the real
 * code drops an announce whose strnlen(pass) != 32). Fixed values so
 * the harness snap is reproducible: a base32(20B)-shaped 32-char
 * password and a static X25519-looking pubkey. */
#include "bus_proto.h"

void harness_setup_fake_announce(char qr[128], char pass[33])
{
    static const char fake_pass[33] = "JBSWY3DPEHPK3PXPJBSWY3DPEHPK3PXP";
    static const uint8_t fake_pub[32] = {
        0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0xf6, 0x07, 0x18,
        0x29, 0x3a, 0x4b, 0x5c, 0x6d, 0x7e, 0x8f, 0x90,
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00,
    };
    bus_setup_announce_t a;
    memset(&a, 0, sizeof(a));
    memcpy(a.pub, fake_pub, 32);
    memcpy(a.pass, fake_pass, sizeof(a.pass));   /* 32 chars + NUL */

    /* same construction as setup_channel.c's on_announce */
    snprintf(qr, 128, "%s|%.32s|", BUS_SETUP_QR_PREFIX, a.pass);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        qr[42 + i * 2]     = hex[a.pub[i] >> 4];
        qr[42 + i * 2 + 1] = hex[a.pub[i] & 0xF];
    }
    qr[42 + 64] = '\0';   /* explicit: do not rely on BSS zero-init */
    snprintf(pass, 33, "%.32s", a.pass);
}
