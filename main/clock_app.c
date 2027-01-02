/*
 * clock_app.c — central app object: owns the sensor snapshot, the row
 * cache (plaintext alarms/calendar/todos), settings, and the power-mode
 * state machine. Runs on the P4 app and sim builds.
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
    s->hardsw_period_min = 20;   /* session 34: hard-switch re-fire period (min) */
    s->wake_word_enabled = false;   /* S35: opt-in until templates are trained */
    s->wake_word_sensitivity = 60;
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
    g_app.sensors_write_lock = xSemaphoreCreateMutex();
    if (!g_app.sensors_write_lock) {
        vSemaphoreDelete(g_app.settings_lock);
        vSemaphoreDelete(g_app.row_cache_lock);
        return ESP_ERR_NO_MEM;
    }
    clock_settings_restore_nvs();
    ESP_LOGI(TAG, "clock app object initialised (mode=%s)",
             clock_mode_name(g_app.mode));
    return ESP_OK;
}

/* Sensor snapshot: seqlock-lite. THE writer (under sensors_write_lock)
 * increments seq to odd, writes, increments to even. Readers retry if
 * they saw odd or a changed counter. The struct is small enough that
 * this is cheaper than a mutex on the hot render path.
 *
 * SOUNDNESS REQUIRES mutually exclusive writers (wave-10 P1): with two
 * tasks doing unsynchronized seq++ pairs around overlapping data
 * writes, the shared counter can be EVEN while a write is in flight
 * (T1: 0->1 mid-write, T2: 1->2), and a reader that sampled seq==2,
 * copied the half-written struct and re-sampled seq==2 accepts a torn
 * snapshot. All store paths serialize on sensors_write_lock, so the
 * counter advances by exactly 2 per completed write and "seq unchanged
 * and even" again implies "no write ran during the copy". The fences
 * are thread fences (the old signal fences only ordered within one
 * thread, which is meaningless for a cross-task seqlock). */
static void sensors_seq_write_locked(const clock_sensors_t *in)
{
    g_app.sensors.seq++;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    g_app.sensors.data = *in;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    g_app.sensors.seq++;
}

void clock_sensors_store(const clock_sensors_t *in)
{
    xSemaphoreTake(g_app.sensors_write_lock, portMAX_DELAY);
    sensors_seq_write_locked(in);
    xSemaphoreGive(g_app.sensors_write_lock);
}

/* Read-modify-write pair (the GPS task's partial updates): hold the
 * writer lock across load+store so a concurrent sensor poll cannot be
 * lost, and so the base the fields are merged into is consistent. */
void clock_sensors_write_begin(clock_sensors_t *out)
{
    xSemaphoreTake(g_app.sensors_write_lock, portMAX_DELAY);
    clock_sensors_load(out);
}

void clock_sensors_write_commit(const clock_sensors_t *in)
{
    sensors_seq_write_locked(in);
    xSemaphoreGive(g_app.sensors_write_lock);
}

void clock_sensors_load(clock_sensors_t *out)
{
    uint32_t s0, s1;
    do {
        s0 = g_app.sensors.seq;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        *out = g_app.sensors.data;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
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
    if (count > CLOCK_CAL_BUCKETS_MAX) {
        count = CLOCK_CAL_BUCKETS_MAX;
    }
    xSemaphoreTake(g_app.row_cache_lock, portMAX_DELAY);
    memcpy(g_app.row_cache.cal_buckets, buckets, count * sizeof(clock_cal_bucket_t));
    g_app.row_cache.cal_bucket_count = count;
    xSemaphoreGive(g_app.row_cache_lock);
}

/* "cal:{yyyymmdd}" -> the yyyymmdd digits as one integer. yyyymmdd as
 * a plain number is monotone in the calendar date across month and
 * year boundaries (20261231 < 20270101), so it orders buckets exactly
 * like time does. row_json.c's ingest has already validated the full
 * id shape (cal_bucket_id_ok); this re-check is defensive only. */
static bool cal_id_date(const char *id, uint32_t *out)
{
    if (strlen(id) != 12 || strncmp(id, "cal:", 4) != 0) {
        return false;
    }
    uint32_t v = 0;
    for (size_t k = 4; k < 12; k++) {
        if (id[k] < '0' || id[k] > '9') {
            return false;
        }
        v = v * 10u + (uint32_t)(id[k] - '0');
    }
    *out = v;
    return true;
}

/* §12 ingest merge: replace-or-append ONE bucket by row id (the alarm
 * cache's per-row merge, done in place under the lock — the whole-cache
 * copy-in/copy-out of clock_row_cache_cal_replace would need ~40 KB of
 * stack for 23 buckets, far beyond the 4 KB bus rx task).
 *
 * At cap (23 distinct ids cached) a NEW bucket-day is no longer
 * refused: §12's window is a sliding 23 buckets [today-1 .. today+21]
 * whose rotation DELETEs the oldest bucket and adds a new one EVERY
 * DAY, so a new-day bucket at cap means the window slid forward —
 * evict the OLDEST cached bucket (the one the rotation just DELETEd
 * server-side) and cache the new one. The old refusal froze the
 * calendar after 23 distinct bucket-days of normal operation
 * (session-27 audit P0). A bucket NOT newer than the oldest cached
 * one is out-of-window (a long-DELETEd day re-served by a stale or
 * hostile server) and is still refused. */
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
        if (n < CLOCK_CAL_BUCKETS_MAX) {
            g_app.row_cache.cal_buckets[n] = *bucket;
            g_app.row_cache.cal_bucket_count = n + 1;
        } else {
            /* window slid: evict the lowest-date cached bucket when
             * the arriving bucket is newer than it */
            uint32_t in_date, lo_date = 0;
            size_t lo = 0;
            bool have_lo = false;
            for (size_t k = 0; k < n; k++) {
                uint32_t d;
                if (cal_id_date(g_app.row_cache.cal_buckets[k].id, &d) &&
                    (!have_lo || d < lo_date)) {
                    lo = k;
                    lo_date = d;
                    have_lo = true;
                }
            }
            if (have_lo && cal_id_date(bucket->id, &in_date) &&
                in_date > lo_date) {
                ESP_LOGI(TAG, "cal cache: %s evicted for %s (§12 slide)",
                         g_app.row_cache.cal_buckets[lo].id, bucket->id);
                g_app.row_cache.cal_buckets[lo] = *bucket;
            } else {
                ESP_LOGW(TAG, "cal cache full (%d) — out-of-window bucket "
                         "%s not cached", CLOCK_CAL_BUCKETS_MAX, bucket->id);
            }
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
 * 64-todo copy would also be too much stack for the bus rx task).
 *
 * At cap (64 distinct ids) a NEW id is no longer flatly refused: §13's
 * working set is open todos PLUS done ones from the last 7 days, and
 * the writer rolls the older completed todos OFF via ver-conditioned
 * DELETE — so a new id arriving at cap evicts the most-rolled-off
 * CACHED row, the done one with the smallest done_at. If every
 * cached row is open (an honest writer never exceeds 64 live rows),
 * nothing is evictable and the new id is refused as before (dropping
 * a live open todo to make room would be worse than not caching the
 * newcomer). The old refusal froze the todo list — and kept deleted
 * rows rendering — after one working-set turnover (session-27 audit
 * P0). */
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
            size_t victim = (size_t)-1;
            uint32_t victim_done_at = 0;
            for (size_t k = 0; k < n; k++) {
                const clock_todo_t *t = &g_app.row_cache.todos[k];
                if (t->done && (victim == (size_t)-1 ||
                                t->done_at < victim_done_at)) {
                    victim = k;
                    victim_done_at = t->done_at;
                }
            }
            if (victim != (size_t)-1) {
                ESP_LOGI(TAG, "todo cache: rolled-off %s evicted for %s (§13)",
                         g_app.row_cache.todos[victim].id, todo->id);
                g_app.row_cache.todos[victim] = *todo;
            } else {
                ESP_LOGW(TAG, "todo cache full (%d) — %s not cached (no "
                         "rolled-off row to evict)", CLOCK_TODO_MAX, todo->id);
            }
        }
    }
    xSemaphoreGive(g_app.row_cache_lock);
}

/* ---- §9a R2 alarm live-set bookkeeping (F3, v5.10) ----------------------
 *
 * ids of alarm rows DELIVERED since the last session marker. The
 * engine's manifest walk re-delivers every live row each session (an
 * unchanged row re-emits from the engine's delivered-row cache,
 * net_rows.c), so "not re-delivered since the previous marker" means
 * "absent from a complete manifest walk" = DELETEd server-side (§9a
 * R2). The sweep happens at the NEXT marker, which is the start of
 * the sync following the one that observed the deletion — §9a R2's
 * "drop it from the cache on the NEXT successful full-sync".
 *
 * Why deferred-sweep instead of clearing the alarm cache at the marker
 * like cal/todo: L4. A clear-then-repopulate cycle leaves the alarm
 * cache EMPTY (or stale-partial) for however long the walk's fetches
 * take — and if the network dies mid-walk, EMPTY until the next
 * successful sync. The sweep never removes a row the engine has not
 * first proven absent: alarms keep firing from cache through every
 * degraded-window walk. last_fired bookkeeping is independent of row
 * presence by construction (alarm_state.c NVS, §9a R2), and swept rows
 * keep their NVS last_fired — harmless if the row ever returns. */
/* Seen-set capacity: INDEPENDENT of the 12-alarm cache cap. §11's
 * cap-12 is per-WRITER discipline — the server enforces nothing, so
 * two writers legally produce a 24-alarm manifest (S52 audit F1.1:
 * the old CLOCK_ALARM_MAX-sized set overflowed there, permanently
 * disabling the sweep). The seen-set records ids at DELIVERY time
 * (row_json.c, before the cache merge), so a set of 64 tracks every
 * delivered id even when the over-cap ones never enter the cache;
 * the sweep then still distinguishes "delivered" from "absent".
 * 64 x 41B = 2.6 KiB static. Overflow beyond 64 distinct delivered
 * alarms in one session (4+ writers all at cap) remains fail-safe
 * keep. */
#define ALM_SEEN_MAX 64
static char s_alm_seen[ALM_SEEN_MAX][41];   /* "alm:"+uuid4 == 40+NUL */
static size_t s_alm_seen_n;
/* Two-miss rule (S51 audit P1): an alarm id is swept only when it was
 * NOT delivered in TWO consecutive complete sessions. One missed
 * delivery — a transient GET failure plus an engine cache miss (row
 * >1 KiB, pool wrap, or the RAM cache is cold after an engine
 * reboot) — must never erase a live alarm: absence of DELIVERY is not
 * proof of absence from the MANIFEST. First miss goes here; the next
 * marker sweeps only ids that missed again. Bounded by the cache cap
 * (only CACHED ids are ever recorded as misses). */
static char s_alm_missed[CLOCK_ALARM_MAX][41];
static size_t s_alm_missed_n;
/* Seen-set overflow (>64 delivered alarms): fail-safe — a session
 * whose live set we could not fully record must not sweep anything. */
static bool s_alm_seen_overflow;

/* An alarm row was delivered this session (row_json.c, BEFORE the
 * payload parse — a malformed delivery keeps the previous good cache
 * entry and must keep it swept-alive too). Bus rx task + boot-time
 * pre-seed, both under row_cache_lock. */
void clock_row_cache_alarm_seen(const char *id)
{
    if (!id[0]) {
        return;
    }
    xSemaphoreTake(g_app.row_cache_lock, portMAX_DELAY);
    for (size_t i = 0; i < s_alm_seen_n; i++) {
        if (strcmp(s_alm_seen[i], id) == 0) {
            xSemaphoreGive(g_app.row_cache_lock);
            return;
        }
    }
    if (s_alm_seen_n < ALM_SEEN_MAX) {
        strlcpy(s_alm_seen[s_alm_seen_n], id, sizeof(s_alm_seen[0]));
        s_alm_seen_n++;
    } else {
        /* live set larger than the seen-set: record that this session
         * is not fully knowable — the sweep must fail-safe to keep. */
        s_alm_seen_overflow = true;
    }
    xSemaphoreGive(g_app.row_cache_lock);
}

/* §7 live-set reset: one COMPLETE manifest walk = one reader session.
 * Called by rows_batch_apply when the engine's session marker arrives
 * (a plain ROWS_BATCH with count == 0, emitted after the manifest
 * completeness gate — see net_client.c sync_rows). The §12/§13 caches
 * start the session EMPTY and re-populate from the rows the walk then
 * delivers, so a row the server DELETEd (§9 rotation / roll-off) is
 * absent from the manifest and therefore STOPS RENDERING instead of
 * lingering until reboot (session-27 audit P0).
 *
 * The ALARM cache is swept, not cleared (F3): only ids NOT re-delivered
 * since the previous marker go — a phone-evicted alarm (§11 cap-12
 * eviction) now stops ringing on the sync after its disappearance
 * instead of forever. */
void clock_row_cache_session_begin(void)
{
    bool swept = false;
    xSemaphoreTake(g_app.row_cache_lock, portMAX_DELAY);
    if (s_alm_seen_overflow) {
        /* could not record the full live set: sweep NOTHING this
         * session (fail-safe keep). cal/todo still clear — their
         * content is re-delivered wholesale every session. */
        ESP_LOGW(TAG, "alarm live set overflowed the seen-set - "
                 "sweep deferred (fail-safe keep)");
    } else {
        size_t w = 0;
        size_t missed_w = 0;
        for (size_t i = 0; i < g_app.row_cache.alarm_count; i++) {
            const char *id = g_app.row_cache.alarms[i].id;
            bool live = false;
            for (size_t k = 0; k < s_alm_seen_n; k++) {
                if (strcmp(s_alm_seen[k], id) == 0) {
                    live = true;
                    break;
                }
            }
            if (live) {
                g_app.row_cache.alarms[w++] = g_app.row_cache.alarms[i];
                continue;
            }
            /* first miss: carry to the next session (two-miss rule) */
            bool second_miss = false;
            for (size_t k = 0; k < s_alm_missed_n; k++) {
                if (strcmp(s_alm_missed[k], id) == 0) {
                    second_miss = true;
                    break;
                }
            }
            if (!second_miss) {
                if (s_alm_missed_n < CLOCK_ALARM_MAX) {
                    strlcpy(s_alm_missed[s_alm_missed_n], id,
                            sizeof(s_alm_missed[0]));
                    s_alm_missed_n++;
                }
                ESP_LOGW(TAG, "alarm %s not delivered this session - "
                         "kept (two-miss rule; sweep on the next miss)",
                         id);
                g_app.row_cache.alarms[w++] = g_app.row_cache.alarms[i];
            } else {
                ESP_LOGI(TAG, "alarm %s swept (§9a R2: absent two "
                         "consecutive sessions)",
                         id);
            }
        }
        /* compact the missed set: keep ONLY ids that missed THIS
         * session (still cached but not delivered). A delivered id
         * starts its count over (delivered-then-missed = first miss);
         * a swept id leaves with its cache entry. */
        for (size_t k = 0; k < s_alm_missed_n; k++) {
            bool delivered = false;
            for (size_t j = 0; j < s_alm_seen_n; j++) {
                if (strcmp(s_alm_missed[k], s_alm_seen[j]) == 0) {
                    delivered = true;
                    break;
                }
            }
            if (delivered) {
                continue;
            }
            bool still = false;
            for (size_t j = 0; j < w; j++) {
                if (strcmp(s_alm_missed[k],
                           g_app.row_cache.alarms[j].id) == 0) {
                    still = true;
                    break;
                }
            }
            if (still) {
                memcpy(s_alm_missed[missed_w], s_alm_missed[k],
                       sizeof(s_alm_missed[0]));
                missed_w++;
            }
        }
        s_alm_missed_n = missed_w;
        if (g_app.row_cache.alarm_count != w) {
            g_app.row_cache.alarm_count = w;
            swept = true;
        }
    }
    s_alm_seen_n = 0;
    s_alm_seen_overflow = false;
    g_app.row_cache.cal_bucket_count = 0;
    g_app.row_cache.todo_count = 0;
    xSemaphoreGive(g_app.row_cache_lock);
    if (swept) {
        clock_row_cache_save_nvs();   /* a reboot must not resurrect it */
    }
}

/* Host-test reboot seam (same pattern as net_rows_cache_reset /
 * row_json_floor_reset): a real P4 reboot zeroes this file's §9a
 * bookkeeping statics (fresh process) while NVS survives; the host
 * selftest runs one process and must reset them explicitly to model
 * the boot sequence honestly before clock_row_cache_restore_nvs()
 * re-seeds the seen-set. NOT called anywhere in production. */
void clock_row_cache_seen_reset(void)
{
    xSemaphoreTake(g_app.row_cache_lock, portMAX_DELAY);
    s_alm_seen_n = 0;
    s_alm_missed_n = 0;
    s_alm_seen_overflow = false;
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
            /* §9a R2 pre-seed (F3): rows restored from NVS survived the
             * PREVIOUS session's sweep, i.e. a complete manifest walk
             * delivered them — treat them as seen so the FIRST marker
             * after boot does not sweep the whole cache before the
             * walk re-establishes the live set. */
            for (size_t i = 0; i < n / sizeof(clock_alarm_t); i++) {
                clock_row_cache_alarm_seen(alarms[i].id);
            }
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
