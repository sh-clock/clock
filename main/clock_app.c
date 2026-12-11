/*
 * clock_app.c — central app object: owns the sensor snapshot, the row
 * cache (plaintext alarms/calendar/todos), settings, and the power-mode
 * state machine. Runs on P4 (app) and S3 (tester).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_model.h"
#include "clock_app.h"

static const char *TAG = "clock";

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

void clock_settings_load(clock_settings_t *out)
{
    xSemaphoreTake(g_app.settings_lock, portMAX_DELAY);
    *out = g_app.settings;
    xSemaphoreGive(g_app.settings_lock);
}

void clock_settings_store(const clock_settings_t *in)
{
    xSemaphoreTake(g_app.settings_lock, portMAX_DELAY);
    g_app.settings = *in;
    xSemaphoreGive(g_app.settings_lock);
}
