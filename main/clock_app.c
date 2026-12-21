/*
 * clock_app.c — central app object: owns the sensor snapshot, the row
 * cache (plaintext alarms/calendar/todos), settings, and the power-mode
 * state machine. Runs on P4 (app) and S3 (tester).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>
#include <nvs.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_model.h"
#include "clock_app.h"

static const char *TAG = "clock";

static void clock_settings_restore_nvs(void);

static const char *mode_names[CLOCK_MODE_COUNT] = {
    [CLOCK_MODE_ACTIVE]       = "ACTIVE",
    [CLOCK_MODE_DAY_IDLE]     = "DAY_IDLE",
    [CLOCK_MODE_NIGHT_STANDBY] = "NIGHT_STANDBY",
    [CLOCK_MODE_NIGHT_SLEEP]  = "NIGHT_SLEEP",
    [CLOCK_MODE_ALARM]        = "ALARM",
};

const char *clock_mode_name(clock_mode_t mode)
{
    if ((unsigned)mode < CLOCK_MODE_COUNT) {
        return mode_names[mode];
    }
    return "?";
}

void clock_settings_defaults(clock_settings_t *s)
{
    memset(s, 0, sizeof(*s));
    s->night_start_hh = 22;
    s->night_start_mm = 0;
    s->day_start_hh   = 7;
    s->day_start_mm   = 0;
    s->night_lux_threshold = CONFIG_CLOCK_NIGHT_LUX_THRESHOLD;
    s->alarm_override_schedule = true;
    s->alarm_volume_max = CONFIG_CLOCK_ALARM_VOLUME_MAX;
    s->alarm_ramp_seconds = CONFIG_CLOCK_ALARM_RAMP_SECONDS;
    s->absence_timeout_min = CONFIG_CLOCK_ABSENCE_TIMEOUT_MIN;
    s->wallpaper_on = true;
    s->display_brightness = 100;
}

static clock_app_t g_app;

clock_app_t *clock_app(void)
{
    return &g_app;
}

esp_err_t clock_app_init(void)
{
    clock_settings_defaults(&g_app.settings);
    g_app.mode = CLOCK_MODE_ACTIVE;
    g_app.sensors.seq = 0;
    g_app.row_cache.alarm_count = 0;
    g_app.row_cache.cal_bucket_count = 0;
    g_app.row_cache.todo_count = 0;
    g_app.status.net = CLOCK_NET_OFF;
    g_app.status.wifi_rssi = INT8_MIN;
    g_app.status.c61_up = false;
    g_app.status.next_alarm_ts = 0;
    g_app.row_cache_lock = xSemaphoreCreateMutex();
    if (!g_app.row_cache_lock) {
        return ESP_ERR_NO_MEM;
    }
    g_app.settings_lock = xSemaphoreCreateMutex();
    if (!g_app.settings_lock) {
        vSemaphoreDelete(g_app.row_cache_lock);
        return ESP_ERR_NO_MEM;
    }
    clock_settings_restore_nvs();
    ESP_LOGI(TAG, "clock app object initialised (mode=%s)",
             clock_mode_name(g_app.mode));
    return ESP_OK;
}

/* Sensor snapshot: seqlock-lite. Writer increments seq to odd, writes,
 * increments to even. Readers retry if they saw odd or a wrap. The
 * struct is small enough that this is cheaper than a mutex on the hot
 * render path. */
void clock_sensors_store(const clock_sensors_t *in)
{
    g_app.sensors.seq++;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    g_app.sensors.data = *in;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    g_app.sensors.seq++;
}

void clock_sensors_load(clock_sensors_t *out)
{
    uint32_t s0, s1;
    do {
        s0 = g_app.sensors.seq;
        __atomic_signal_fence(__ATOMIC_SEQ_CST);
        *out = g_app.sensors.data;
        __atomic_signal_fence(__ATOMIC_SEQ_CST);
        s1 = g_app.sensors.seq;
    } while (s0 != s1 || (s0 & 1));
}

/* Row cache: lock-guarded. The alarm engine reads a snapshot under the
 * lock; the engine-side writer replaces entries under the same lock. */
size_t clock_row_cache_alarms(clock_alarm_t *out, size_t cap)
{
    xSemaphoreTake(g_app.row_cache_lock, portMAX_DELAY);
    size_t n = g_app.row_cache.alarm_count;
    if (n > cap) {
        n = cap;
    }
    memcpy(out, g_app.row_cache.alarms, n * sizeof(clock_alarm_t));
    xSemaphoreGive(g_app.row_cache_lock);
    return n;
}

void clock_row_cache_replace(const clock_alarm_t *alarms, size_t count)
{
    if (count > CLOCK_ALARM_MAX) {
        count = CLOCK_ALARM_MAX;
    }
    xSemaphoreTake(g_app.row_cache_lock, portMAX_DELAY);
    memcpy(g_app.row_cache.alarms, alarms, count * sizeof(clock_alarm_t));
    g_app.row_cache.alarm_count = count;
    xSemaphoreGive(g_app.row_cache_lock);
    clock_row_cache_save_nvs();
}

void clock_row_cache_set_last_fired(const char *alm_id, const char *date)
{
    xSemaphoreTake(g_app.row_cache_lock, portMAX_DELAY);
    for (size_t i = 0; i < g_app.row_cache.alarm_count; i++) {
        if (strcmp(g_app.row_cache.alarms[i].id, alm_id) == 0) {
            memset(g_app.row_cache.alarms[i].last_fired_date, 0,
                   sizeof(g_app.row_cache.alarms[i].last_fired_date));
            size_t dn = strlen(date);
            if (dn >= sizeof(g_app.row_cache.alarms[i].last_fired_date)) {
                dn = sizeof(g_app.row_cache.alarms[i].last_fired_date) - 1;
            }
            memcpy(g_app.row_cache.alarms[i].last_fired_date, date, dn);
            break;
        }
    }
    xSemaphoreGive(g_app.row_cache_lock);
}

void clock_row_cache_cal(clock_cal_bucket_t *out, size_t *count_io)
{
    xSemaphoreTake(g_app.row_cache_lock, portMAX_DELAY);
    size_t n = g_app.row_cache.cal_bucket_count;
    if (n > *count_io) {
        n = *count_io;
    }
    memcpy(out, g_app.row_cache.cal_buckets, n * sizeof(clock_cal_bucket_t));
    *count_io = n;
    xSemaphoreGive(g_app.row_cache_lock);
}

void clock_row_cache_cal_replace(const clock_cal_bucket_t *buckets, size_t count)
{
    if (count > 23) {
        count = 23;
    }
    xSemaphoreTake(g_app.row_cache_lock, portMAX_DELAY);
    memcpy(g_app.row_cache.cal_buckets, buckets, count * sizeof(clock_cal_bucket_t));
    g_app.row_cache.cal_bucket_count = count;
    xSemaphoreGive(g_app.row_cache_lock);
}

/* §12 ingest merge: replace-or-append ONE bucket by row id (the alarm
 * cache's per-row merge, done in place under the lock — the whole-cache
 * copy-in/copy-out of clock_row_cache_replace would need ~40 KB of
 * stack for 23 buckets, far beyond the 4 KB bus rx task). A 24th
 * distinct bucket is refused with a log: the spec window is exactly 23
 * buckets, so this only ever fires on a misbehaving server (T2: the
 * honest reaction is to not cache it, like an alarm beyond cap 12). */
void clock_row_cache_cal_merge(const clock_cal_bucket_t *bucket)
{
    xSemaphoreTake(g_app.row_cache_lock, portMAX_DELAY);
    size_t n = g_app.row_cache.cal_bucket_count;
    size_t i;
    for (i = 0; i < n; i++) {
        if (strcmp(g_app.row_cache.cal_buckets[i].id, bucket->id) == 0) {
            g_app.row_cache.cal_buckets[i] = *bucket;   // fresh row replaces
            break;
        }
    }
    if (i == n) {
        if (n < 23) {
            g_app.row_cache.cal_buckets[n] = *bucket;
            g_app.row_cache.cal_bucket_count = n + 1;
        } else {
            ESP_LOGW(TAG, "cal cache full (23) — bucket %s not cached",
                     bucket->id);
        }
    }
    xSemaphoreGive(g_app.row_cache_lock);
}

/* §12 reader rule: collect the events for ONE packed date across all
 * cached buckets, under the lock, into the caller's (small) array.
 * An event's own date is the render truth — the bucket-day grouping is
 * storage only. This is the stack-safe read path for ui_calendar: a
 * whole-cache snapshot (clock_row_cache_cal with 23 buckets) is ~40 KB
 * and would blow the 4 KB bus rx / LVGL pump stacks it is called on. */
size_t clock_row_cache_cal_events(uint16_t date_packed,
                                  clock_cal_event_t *out, size_t cap)
{
    size_t n = 0;
    xSemaphoreTake(g_app.row_cache_lock, portMAX_DELAY);
    for (size_t b = 0; b < g_app.row_cache.cal_bucket_count && n < cap; b++) {
        const clock_cal_bucket_t *bk = &g_app.row_cache.cal_buckets[b];
        for (uint8_t i = 0; i < bk->count && n < cap; i++) {
            if (bk->events[i].date_packed == date_packed) {
                out[n++] = bk->events[i];
            }
        }
    }
    xSemaphoreGive(g_app.row_cache_lock);
    return n;
}

void clock_row_cache_todo(clock_todo_t *out, size_t *count_io)
{
    xSemaphoreTake(g_app.row_cache_lock, portMAX_DELAY);
    size_t n = g_app.row_cache.todo_count;
    if (n > *count_io) {
        n = *count_io;
    }
    memcpy(out, g_app.row_cache.todos, n * sizeof(clock_todo_t));
    *count_io = n;
    xSemaphoreGive(g_app.row_cache_lock);
}

void clock_row_cache_todo_replace(const clock_todo_t *todos, size_t count)
{
    if (count > CLOCK_TODO_MAX) {
        count = CLOCK_TODO_MAX;
    }
    xSemaphoreTake(g_app.row_cache_lock, portMAX_DELAY);
    memcpy(g_app.row_cache.todos, todos, count * sizeof(clock_todo_t));
    g_app.row_cache.todo_count = count;
    xSemaphoreGive(g_app.row_cache_lock);
}

/* §13 ingest merge: replace-or-append ONE todo by row id (same
 * in-place-under-lock pattern as clock_row_cache_cal_merge — a full
 * 64-todo copy would also be too much stack for the bus rx task). */
void clock_row_cache_todo_merge(const clock_todo_t *todo)
{
    xSemaphoreTake(g_app.row_cache_lock, portMAX_DELAY);
    size_t n = g_app.row_cache.todo_count;
    size_t i;
    for (i = 0; i < n; i++) {
        if (strcmp(g_app.row_cache.todos[i].id, todo->id) == 0) {
            g_app.row_cache.todos[i] = *todo;
            break;
        }
    }
    if (i == n) {
        if (n < CLOCK_TODO_MAX) {
            g_app.row_cache.todos[n] = *todo;
            g_app.row_cache.todo_count = n + 1;
        } else {
            ESP_LOGW(TAG, "todo cache full (64) — %s not cached", todo->id);
        }
    }
    xSemaphoreGive(g_app.row_cache_lock);
}

void clock_settings_load(clock_settings_t *out)
{
    xSemaphoreTake(g_app.settings_lock, portMAX_DELAY);
    *out = g_app.settings;
    xSemaphoreGive(g_app.settings_lock);
}

/* Settings persistence (settings NVS blob; the user's plan: "The
 * user has the option to set ALL options" — they must survive reboot). */
static void clock_settings_save_nvs(const clock_settings_t *s)
{
    nvs_handle_t h;
    if (nvs_open("clock", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_blob(h, "settings", s, sizeof(*s));
    nvs_commit(h);
    nvs_close(h);
}

static void clock_settings_restore_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open("clock", NVS_READONLY, &h) != ESP_OK) {
        return;   /* first boot: defaults stay */
    }
    clock_settings_t s;
    size_t len = sizeof(s);
    if (nvs_get_blob(h, "settings", &s, &len) == ESP_OK && len == sizeof(s)) {
        xSemaphoreTake(g_app.settings_lock, portMAX_DELAY);
        g_app.settings = s;
        xSemaphoreGive(g_app.settings_lock);
    }
    nvs_close(h);
}

void clock_settings_store(const clock_settings_t *in)
{
    xSemaphoreTake(g_app.settings_lock, portMAX_DELAY);
    g_app.settings = *in;
    xSemaphoreGive(g_app.settings_lock);
    clock_settings_save_nvs(in);
}

/* NVS mirror of the plaintext alarm cache (§18.3). Single blob; alarms
 * only (calendar/todos are re-fetched by the engine and are not
 * alarm-critical). */
esp_err_t clock_row_cache_restore_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open("rowcache", NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "row cache NVS: empty (first boot)");
        return ESP_OK;   // not an error: empty cache
    }
    size_t n = 0;
    clock_alarm_t alarms[CLOCK_ALARM_MAX];
    esp_err_t err = nvs_get_blob(h, "cache", NULL, &n);
    if (err == ESP_OK && n <= sizeof(alarms)) {
        err = nvs_get_blob(h, "cache", alarms, &n);
        if (err == ESP_OK) {
            clock_row_cache_replace(alarms, n / sizeof(clock_alarm_t));
            ESP_LOGI(TAG, "restored %u alarms from NVS",
                     (unsigned)(n / sizeof(clock_alarm_t)));
        }
    }
    nvs_close(h);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

void clock_row_cache_save_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open("rowcache", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    clock_alarm_t alarms[CLOCK_ALARM_MAX];
    size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
    nvs_set_blob(h, "cache", alarms, n * sizeof(clock_alarm_t));
    nvs_commit(h);
    nvs_close(h);
}
