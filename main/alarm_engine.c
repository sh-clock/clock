/*
 * alarm_engine.c — trigger authority for all alarms (protocol §11, §18.3).
 *
 * Fires from the LOCAL plaintext row cache; never blocks on the engine
 * or the network (L4). Handles: weekly/once scheduling, the 05:00
 * client floor, last_fired self-suppression ("date <= last_fired" per
 * §11), require_exit escalation (5 min re-rings until exit_proof or
 * the 360 min cap), snooze (correctly re-armed, survives midnight and
 * row refresh), and emits ring/silenced/snoozed/missed events.
 *
 * All cache mutations happen under the cache lock via targeted setters
 * (no more full-cache replaces from stale snapshots — audit defect #9).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <time.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>

#include "clock_model.h"
#include "clock_app.h"
#include "alarm_engine.h"
#include "pps_time.h"

static const char *TAG = "alarm";

/* ---- date helpers (fixed home-TZ offset; no DST) --------------------- */

/* tm_wday: 0=Sunday. Clock alarm days: bit0=Mon .. bit6=Sun. */
static uint8_t day_bit_from_wday(int wday)
{
    /* wday 1(Mon)->bit0 ... wday 6(Sat)->bit5, wday 0(Sun)->bit6 */
    return (uint8_t)(1u << ((wday + 6) % 7));
}

/* ---- engine state ------------------------------------------------------ */

#define ALARM_QUEUE_DEPTH 16
#define ESCALATION_SLOTS  12          /* == CLOCK_ALARM_MAX: every alarm */

typedef struct {
    char alm[48];
    char date[11];
    uint32_t first_ring_ts;
    uint32_t last_ring_ts;    // 5-minute re-ring
    bool active;
} escalation_t;

typedef struct {
    QueueHandle_t queue;
    escalation_t esc[ESCALATION_SLOTS];
} alarm_engine_t;

static alarm_engine_t g_eng;

static void emit(clock_alarm_event_kind_t kind, const clock_alarm_t *a,
                 const char *date, uint32_t ts)
{
    clock_alarm_event_t ev = {};
    ev.kind = kind;
    ev.alarm = *a;
    ev.ts = ts;
    ev.occ[0] = 0;
    if (date && strlen(date) < sizeof(ev.date)) {
        memcpy(ev.date, date, strlen(date));
    }
    if (g_eng.queue) {
        if (xQueueSend(g_eng.queue, &ev, 0) != pdTRUE) {
            /* Queue full: log loudly — a dropped RING means a silent
             * alarm (audit defect #10). */
            ESP_LOGE(TAG, "event queue full, DROPPED kind=%u alm=%s",
                     (unsigned)kind, a->id);
        }
    }
}

static void ring(const clock_alarm_t *a, const char *date, uint32_t ts)
{
    emit(CLOCK_ALARM_RING, a, date, ts);
}

/* ---- scheduler tick ---------------------------------------------------- */

static void schedule_tick(void)
{
    time_t now = clock_time_epoch();
    time_t local = now + clock_time_tz_offset();
    struct tm tmv;
    localtime_r(&local, &tmv);
    char today[11];
    strftime(today, sizeof(today), "%Y-%m-%d", &tmv);

    clock_alarm_t alarms[CLOCK_ALARM_MAX];
    size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);

    for (size_t i = 0; i < n; i++) {
        const clock_alarm_t *a = &alarms[i];
        if (!a->enabled) {
            continue;
        }
        /* 05:00 floor: client convention — hh < 5 is corrupted (§11) */
        if (a->hh < 5) {
            continue;
        }
        /* last_fired suppression, §11: "suppresses while
         * date <= last_fired" — lexicographic ISO date compare is
         * chronological. */
        if (a->last_fired_date[0] && strcmp(today, a->last_fired_date) <= 0) {
            continue;
        }
        bool fire = false;
        if (a->kind == CLOCK_ALARM_ONCE) {
            int y = 2000 + ((a->date_packed >> 9) & 0x7F);
            int m = (a->date_packed >> 5) & 0x0F;
            int d = a->date_packed & 0x1F;
            char date[11];
            snprintf(date, sizeof(date), "%04d-%02d-%02d", y, m, d);
            if (strcmp(date, today) == 0 && tmv.tm_hour == a->hh &&
                tmv.tm_min == a->mm && tmv.tm_sec == 0) {
                fire = true;
            }
        } else {
            if ((a->days & day_bit_from_wday(tmv.tm_wday)) &&
                tmv.tm_hour == a->hh && tmv.tm_min == a->mm && tmv.tm_sec == 0) {
                fire = true;
            }
        }
        if (fire) {
            ESP_LOGI(TAG, "firing %s at %04d-%02d-%02d %02d:%02d",
                     a->id, tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                     tmv.tm_hour, tmv.tm_min);
            ring(a, today, (uint32_t)now);
            /* Suppression: targeted update under the cache lock (never a
             * full-cache replace that could revert concurrent row edits). */
            clock_row_cache_set_last_fired(a->id, today);
            alarm_state_save(a->id, today);
        }
    }
}

/* ---- escalation (§11: 5-min re-ring, 360-min cap -> MISSED) ------------- */

void alarm_engine_notify_exit_proof(const char *alm, const char *date)
{
    for (int i = 0; i < ESCALATION_SLOTS; i++) {
        if (g_eng.esc[i].active && strcmp(g_eng.esc[i].alm, alm) == 0 &&
            strcmp(g_eng.esc[i].date, date) == 0) {
            g_eng.esc[i].active = false;
            ESP_LOGI(TAG, "exit proof accepted for %s", alm);
        }
    }
}

void alarm_engine_silence(const char *alm)
{
    clock_alarm_t alarms[CLOCK_ALARM_MAX];
    size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(alarms[i].id, alm) == 0 && !alarms[i].require_exit) {
            emit(CLOCK_ALARM_SILENCED, &alarms[i], NULL, (uint32_t)clock_time_epoch());
            for (int j = 0; j < ESCALATION_SLOTS; j++) {
                if (g_eng.esc[j].active && strcmp(g_eng.esc[j].alm, alm) == 0) {
                    g_eng.esc[j].active = false;
                }
            }
        }
    }
}

/* Snooze: re-ring in `minutes` minutes. Survives midnight (computed as an
 * absolute local-time re-ring, not hh/mm arithmetic) and survives row
 * refreshes (the snooze state is engine-local, not stored in the row). */
typedef struct {
    char alm[48];
    uint32_t re_ring_ts;      /* absolute epoch (UTC) when to ring again */
    bool active;
} snooze_t;

static snooze_t g_snooze[CLOCK_ALARM_MAX];

void alarm_engine_snooze(const char *alm, uint16_t minutes)
{
    clock_alarm_t alarms[CLOCK_ALARM_MAX];
    size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(alarms[i].id, alm) == 0 && !alarms[i].require_exit) {
            emit(CLOCK_ALARM_SNOOZED, &alarms[i], NULL, (uint32_t)clock_time_epoch());
            for (int j = 0; j < CLOCK_ALARM_MAX; j++) {
                if (!g_snooze[j].active || strcmp(g_snooze[j].alm, alm) == 0) {
                    size_t aln = strlen(alm);
                    if (aln >= sizeof(g_snooze[j].alm)) {
                        aln = sizeof(g_snooze[j].alm) - 1;
                    }
                    memcpy(g_snooze[j].alm, alm, aln);
                    g_snooze[j].alm[aln] = 0;
                    g_snooze[j].re_ring_ts =
                        (uint32_t)clock_time_epoch() + (uint32_t)minutes * 60;
                    g_snooze[j].active = true;
                    ESP_LOGI(TAG, "snoozed %s for %u min", alm, minutes);
                    break;
                }
            }
        }
    }
}

static void snooze_tick(void)
{
    uint32_t now = (uint32_t)clock_time_epoch();
    for (int j = 0; j < CLOCK_ALARM_MAX; j++) {
        if (!g_snooze[j].active) {
            continue;
        }
        /* Absolute compare — a backward time step re-arms safely
         * instead of firing immediately (or never). */
        if (now >= g_snooze[j].re_ring_ts) {
            g_snooze[j].active = false;
            clock_alarm_t alarms[CLOCK_ALARM_MAX];
            size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
            for (size_t k = 0; k < n; k++) {
                if (strcmp(alarms[k].id, g_snooze[j].alm) == 0) {
                    char date[11];
                    time_t local = (time_t)now + clock_time_tz_offset();
                    struct tm tmv;
                    localtime_r(&local, &tmv);
                    strftime(date, sizeof(date), "%Y-%m-%d", &tmv);
                    ring(&alarms[k], date, now);
                }
            }
        }
    }
}

static void escalation_tick(void)
{
    uint32_t now = (uint32_t)clock_time_epoch();
    for (int i = 0; i < ESCALATION_SLOTS; i++) {
        if (!g_eng.esc[i].active) {
            continue;
        }
        /* Time may step backwards (GPS resync). Skip this tick when the
         * delta is implausible instead of misfiring (audit defect #12). */
        if (now < g_eng.esc[i].last_ring_ts) {
            g_eng.esc[i].last_ring_ts = now;
            continue;
        }
        uint32_t since_last = now - g_eng.esc[i].last_ring_ts;
        uint32_t since_first = now - g_eng.esc[i].first_ring_ts;
        if (since_last >= 5 * 60) {
            if (since_first >= 360 * 60) {   // ESCALATION_MAX_MINUTES
                g_eng.esc[i].active = false;
                clock_alarm_t alarms[CLOCK_ALARM_MAX];
                size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
                for (size_t k = 0; k < n; k++) {
                    if (strcmp(alarms[k].id, g_eng.esc[i].alm) == 0) {
                        emit(CLOCK_ALARM_MISSED, &alarms[k], g_eng.esc[i].date, now);
                        ESP_LOGW(TAG, "escalation cap reached, missed: %s",
                                 g_eng.esc[i].alm);
                    }
                }
            } else {
                g_eng.esc[i].last_ring_ts = now;
                clock_alarm_t alarms[CLOCK_ALARM_MAX];
                size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
                for (size_t k = 0; k < n; k++) {
                    if (strcmp(alarms[k].id, g_eng.esc[i].alm) == 0) {
                        ring(&alarms[k], g_eng.esc[i].date, now);
                    }
                }
            }
        }
    }
}

static void alarm_task(void *arg)
{
    while (1) {
        /* Wait for the PPS-disciplined top-of-second tick. pps_time
         * blocks until the next second boundary (lead applied). */
        clock_time_wait_second();
        schedule_tick();
        snooze_tick();
        escalation_tick();
    }
}

QueueHandle_t alarm_engine_event_queue(void)
{
    return g_eng.queue;
}

/* Next firing time (unix seconds, UTC) across enabled alarms, for the
 * statusbar "time to next alarm" field. Uses the same 05:00 floor and
 * day logic as the scheduler. */
uint32_t alarm_engine_next_ts(void)
{
    time_t now = clock_time_epoch();
    time_t local = now + clock_time_tz_offset();
    struct tm tmv;
    localtime_r(&local, &tmv);
    char today[11];
    strftime(today, sizeof(today), "%Y-%m-%d", &tmv);

    clock_alarm_t alarms[CLOCK_ALARM_MAX];
    size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
    uint32_t best = 0;

    for (size_t i = 0; i < n; i++) {
        const clock_alarm_t *a = &alarms[i];
        if (!a->enabled || a->hh < 5) {
            continue;
        }
        if (a->last_fired_date[0] && strcmp(today, a->last_fired_date) <= 0) {
            continue;   // suppressed today
        }
        uint32_t candidate = 0;
        if (a->kind == CLOCK_ALARM_ONCE) {
            int y = 2000 + ((a->date_packed >> 9) & 0x7F);
            int m = (a->date_packed >> 5) & 0x0F;
            int d = a->date_packed & 0x1F;
            char date[11];
            snprintf(date, sizeof(date), "%04d-%02d-%02d", y, m, d);
            if (strcmp(date, today) > 0) {
                struct tm t2 = { .tm_year = y - 1900, .tm_mon = m - 1,
                                 .tm_mday = d, .tm_hour = a->hh,
                                 .tm_min = a->mm, .tm_sec = 0 };
                time_t t = timegm(&t2);   /* wall-value space, like weekly */
                candidate = (uint32_t)t;
            }
        } else {
            /* Search the next 8 days for the first day that matches. */
            for (int add = 0; add < 8; add++) {
                time_t day = local + (time_t)add * 86400;
                struct tm td;
                localtime_r(&day, &td);
                if (a->days & day_bit_from_wday(td.tm_wday)) {
                    int secs_today = td.tm_hour * 3600 + td.tm_min * 60 + td.tm_sec;
                    time_t t = day - secs_today + a->hh * 3600 + a->mm * 60;
                    if (t > now) {
                        candidate = (uint32_t)t;
                        break;
                    }
                }
            }
        }
        if (candidate && (best == 0 || candidate < best)) {
            best = candidate;
        }
    }
    return best;
}

esp_err_t alarm_engine_start(void)
{
    if (g_eng.queue) {
        return ESP_OK;   /* idempotent: no double task/queue (audit #11) */
    }
    g_eng.queue = xQueueCreate(ALARM_QUEUE_DEPTH, sizeof(clock_alarm_event_t));
    if (!g_eng.queue) {
        return ESP_ERR_NO_MEM;
    }
    /* Restore last_fired suppression state from NVS. */
    alarm_state_load_all();
    if (xTaskCreate(alarm_task, "alarm", 4096, NULL, 10, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "alarm engine started (queue=%d esc=%d)",
             ALARM_QUEUE_DEPTH, ESCALATION_SLOTS);
    return ESP_OK;
}

/* Ring events also open escalation slots (called from the bus/event pump
 * and by audio_alarm's event loop). */
void alarm_engine_ring_seen(const clock_alarm_event_t *ev)
{
    if (ev->kind != CLOCK_ALARM_RING) {
        return;
    }
    for (int i = 0; i < ESCALATION_SLOTS; i++) {
        if (g_eng.esc[i].active && strcmp(g_eng.esc[i].alm, ev->alarm.id) == 0 &&
            strcmp(g_eng.esc[i].date, ev->date) == 0) {
            return;  // already ringing
        }
    }
    for (int i = 0; i < ESCALATION_SLOTS; i++) {
        if (!g_eng.esc[i].active) {
            size_t aln = strlen(ev->alarm.id);
            if (aln >= sizeof(g_eng.esc[i].alm)) {
                aln = sizeof(g_eng.esc[i].alm) - 1;
            }
            memcpy(g_eng.esc[i].alm, ev->alarm.id, aln);
            g_eng.esc[i].alm[aln] = 0;
            size_t dtn = strlen(ev->date);
            if (dtn >= sizeof(g_eng.esc[i].date)) {
                dtn = sizeof(g_eng.esc[i].date) - 1;
            }
            memcpy(g_eng.esc[i].date, ev->date, dtn);
            g_eng.esc[i].date[dtn] = 0;
            g_eng.esc[i].first_ring_ts = ev->ts;
            g_eng.esc[i].last_ring_ts = ev->ts;
            g_eng.esc[i].active = ev->alarm.require_exit;
            return;
        }
    }
    ESP_LOGW(TAG, "escalation slots exhausted for %s", ev->alarm.id);
}
