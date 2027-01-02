#pragma once
/*
 * clock_app.h — global app object and accessors.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include "clock_model.h"
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* atomic sensor snapshot: seqlock with EXACTLY ONE writer at a
     * time (sensors_write_lock below). Two tasks write this — the
     * sensor task (sensor_hal_poll_all) and the GPS task (gps_nmea.c)
     * — and a seqlock is only sound with mutually exclusive writers:
     * with two unsynchronized seq++ pairs the counter can read even
     * while a write is in flight, and a reader accepts a torn struct
     * (wave-10 P1). Readers stay lock-free. */
    struct {
        uint32_t seq;
        clock_sensors_t data;
    } sensors;
    SemaphoreHandle_t sensors_write_lock;

    /* plaintext row cache (engine keeps it fresh; L4 offline authority) */
    struct {
        clock_alarm_t alarms[CLOCK_ALARM_MAX];
        size_t alarm_count;
        clock_cal_bucket_t cal_buckets[23];
        size_t cal_bucket_count;
        clock_todo_t todos[CLOCK_TODO_MAX];
        size_t todo_count;
    } row_cache;
    SemaphoreHandle_t row_cache_lock;

    clock_settings_t settings;
    SemaphoreHandle_t settings_lock;

    clock_mode_t mode;
    clock_status_t status;
} clock_app_t;

clock_app_t *clock_app(void);
esp_err_t clock_app_init(void);

void clock_sensors_store(const clock_sensors_t *in);
void clock_sensors_load(clock_sensors_t *out);
/* Read-modify-write pair for partial writers (the GPS task updates a
 * few fields on top of the sensor task's snapshot): write_begin takes
 * the writer lock and loads a consistent base; write_commit stores
 * and releases. Whole-struct writers use clock_sensors_store. */
void clock_sensors_write_begin(clock_sensors_t *out);
void clock_sensors_write_commit(const clock_sensors_t *in);

size_t clock_row_cache_alarms(clock_alarm_t *out, size_t cap);
void clock_row_cache_replace(const clock_alarm_t *alarms, size_t count);
/* Targeted single-alarm update under the cache lock (used by the
 * scheduler: no stale-snapshot full-cache replaces). */
void clock_row_cache_set_last_fired(const char *alm_id, const char *date);
void clock_row_cache_cal(clock_cal_bucket_t *out, size_t *count_io);
void clock_row_cache_cal_replace(const clock_cal_bucket_t *buckets, size_t count);
/* §12 reader rule: events for ONE packed date across all buckets, under
 * the lock (the stack-safe read path — a 23-bucket snapshot is ~40 KB,
 * too big for the 4 KB stacks ui_calendar_refresh runs on). */
size_t clock_row_cache_cal_events(uint16_t date_packed,
                                  clock_cal_event_t *out, size_t cap);
/* §12/§13 ingest: replace-or-append ONE bucket/todo by row id, in
 * place under the cache lock (row_json.c calls these per decrypted
 * row; the whole-cache _replace variants are too stack-hungry for the
 * bus rx task at cal/todo sizes). At cap the merges evict: the oldest
 * cached bucket for a newer bucket-day (§12 slide) / the rolled-off
 * done todo (§13), instead of refusing. */
void clock_row_cache_cal_merge(const clock_cal_bucket_t *bucket);
void clock_row_cache_todo(clock_todo_t *out, size_t *count_io);
void clock_row_cache_todo_replace(const clock_todo_t *todos, size_t count);
void clock_row_cache_todo_merge(const clock_todo_t *todo);
/* §7 live-set reset for ONE sync session (rows_batch_apply calls it on
 * the engine's session marker): cal/todo caches start the session empty
 * and re-populate from the walk's rows, so rows absent from the
 * complete manifest stop rendering. Alarms are SWEPT, not cleared
 * (§9a R2 / F3): only ids not re-delivered since the previous marker
 * go — see the block comment in clock_app.c. */
void clock_row_cache_session_begin(void);

/* Record an alarm row id as delivered-this-session (row_json.c, before
 * the payload parse). Feeds the §9a R2 sweep above. */
void clock_row_cache_alarm_seen(const char *id);

/* Host-test reboot seam: zero the §9a live-set bookkeeping exactly as
 * a fresh boot does (the file statics die with the process; NVS does
 * not). The net_selftest uses this to model a P4 reboot before
 * clock_row_cache_restore_nvs() re-seeds. Never called in production. */
void clock_row_cache_seen_reset(void);

void clock_settings_load(clock_settings_t *out);
void clock_settings_store(const clock_settings_t *in);

#ifdef __cplusplus
}
#endif

/* NVS persistence of the plaintext alarm cache (§18.3): blob "cache" in
 * namespace "rowcache" — survives reboot with the engine dead. */
esp_err_t clock_row_cache_restore_nvs(void);
void clock_row_cache_save_nvs(void);
