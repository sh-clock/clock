/*
 * alarm_engine.c — trigger authority for all alarms (protocol §11, §18.3).
 *
 * Fires from the LOCAL plaintext row cache; never blocks on the engine
 * or the network (L4). Handles: weekly/once scheduling, the 05:00
 * client floor, last_fired self-suppression for "once" alarms,
 * require_exit escalation (5 min rings until exit_proof or the 360 min
 * cap), and emits ring/silenced/snoozed/missed events to the bus.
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

/* ---- date helpers (UTC-unaware: engine time + fixed home-TZ offset) ---- */

static uint16_t date_pack(int y, int m, int d)
{
    return (uint16_t)(((y - 2000) << 9) | (m << 5) | d);
}

static void date_unpack(uint16_t p, int *y, int *m, int *d)
{
    *y = 2000 + ((p >> 9) & 0x7F);
    *m = (p >> 5) & 0x0F;
    *d = p & 0x1F;
}

/* tm_wday: 0=Sunday. Clock alarm days: bit0=Mon .. bit6=Sun. */
static uint8_t day_bit_from_wday(int wday)
{
    /* wday 1(Mon)->bit0 ... wday 6(Sat)->bit5, wday 0(Sun)->bit6 */
    return (uint8_t)(1u << ((wday + 6) % 7));
}

/* ---- occurrence (§10): occ = hex16 of HMAC-SHA256(K_c2u, "occ:" ||
 * alm_id || ":" || YYYY-MM-DD)[0:8]. The C61 computes it (it holds
 * K_c2u); the P4's engine never needs the key — it relays alm+date. ---- */

typedef struct {
    clock_alarm_event_t events[4];
    QueueHandle_t queue;
} alarm_engine_t;

static alarm_engine_t g_eng;

static void emit(clock_alarm_event_kind_t kind, const clock_alarm_t *a,
                 const char *date, uint32_t ts)
{
    clock_alarm_event_t ev = {
        .kind = kind,
        .alarm = *a,
        .ts = ts,
    };
    strncpy(ev.occ, "", sizeof(ev.occ) - 1);
    if (date) {
        strncpy(ev.date, date, sizeof(ev.date) - 1);
        ev.date[sizeof(ev.date) - 1] = 0;
    }
    if (g_eng.queue) {
        xQueueSend(g_eng.queue, &ev, 0);   // non-blocking: UI must never stall
    }
}

/* Ring events carry the occurrence date so the C61 can fold it into the
 * WS event's occ. The C61 owns the HMAC; the P4 supplies the pieces. */
static void ring(const clock_alarm_t *a, const char *date, uint32_t ts)
{
    emit(CLOCK_ALARM_RING, a, date, ts);
}

/* ---- the scheduler tick ------------------------------------------------
 * Called once per second from the PPS-disciplined time source, aligned
 * to the top of the local second (with the draw-ahead lead applied).
 * -------------------------------------------------------------------- */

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
        /* last_fired suppression (engine-side, §11) */
        if (a->last_fired_date[0] && strcmp(a->last_fired_date, today) == 0) {
            continue;
        }
        bool fire = false;
        if (a->kind == CLOCK_ALARM_ONCE) {
            int y, m, d;
            date_unpack(a->date_packed, &y, &m, &d);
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
            /* Record suppression locally: survives reboot via NVS mirror
             * (alarm_state_save below). */
            size_t tdn = strlen(today);
            memcpy(alarms[i].last_fired_date, today,
                   tdn < sizeof(alarms[i].last_fired_date)
                   ? tdn : sizeof(alarms[i].last_fired_date) - 1);
            alarms[i].last_fired_date[tdn < sizeof(alarms[i].last_fired_date)
                                      ? tdn : sizeof(alarms[i].last_fired_date) - 1] = 0;
            clock_row_cache_replace(alarms, n);
            alarm_state_save(alarms, n);
        }
    }
}

/* Escalation state for require_exit alarms currently ringing. */
typedef struct {
    char alm[48];
    char date[11];
    uint32_t first_ring_ts;
    uint32_t last_ring_ts;    // 5-minute re-ring
    bool active;
} escalation_t;

static escalation_t g_esc[4];

void alarm_engine_notify_exit_proof(const char *alm, const char *date)
{
    for (int i = 0; i < 4; i++) {
        if (g_esc[i].active && strcmp(g_esc[i].alm, alm) == 0 &&
            strcmp(g_esc[i].date, date) == 0) {
            g_esc[i].active = false;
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
            for (int j = 0; j < 4; j++) {
                if (g_esc[j].active && strcmp(g_esc[j].alm, alm) == 0) {
                    g_esc[j].active = false;
                }
            }
        }
    }
}

void alarm_engine_snooze(const char *alm, uint16_t minutes)
{
    clock_alarm_t alarms[CLOCK_ALARM_MAX];
    size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(alarms[i].id, alm) == 0 && !alarms[i].require_exit) {
            emit(CLOCK_ALARM_SNOOZED, &alarms[i], NULL, (uint32_t)clock_time_epoch());
            /* Snooze = re-ring in `minutes`: shift hh/mm forward on the
             * in-memory copy; the phone owns the row, we just schedule. */
            uint16_t mins = alarms[i].hh * 60 + alarms[i].mm + minutes;
            alarms[i].hh = (mins / 60) % 24;
            alarms[i].mm = mins % 60;
            /* Clear today's suppression so the shifted time can fire. */
            alarms[i].last_fired_date[0] = '\0';
        }
    }
    clock_row_cache_replace(alarms, n);
}

/* Called once a second after the schedule tick: drives re-rings and
 * escalation cap. */
static void escalation_tick(void)
{
    uint32_t now = (uint32_t)clock_time_epoch();
    for (int i = 0; i < 4; i++) {
        if (!g_esc[i].active) {
            continue;
        }
        if (now - g_esc[i].last_ring_ts >= 5 * 60) {
            if (now - g_esc[i].first_ring_ts >= 360 * 60) {  // ESCALATION_MAX_MINUTES
                g_esc[i].active = false;
                clock_alarm_t alarms[CLOCK_ALARM_MAX];
                size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
                for (size_t k = 0; k < n; k++) {
                    if (strcmp(alarms[k].id, g_esc[i].alm) == 0) {
                        emit(CLOCK_ALARM_MISSED, &alarms[k], g_esc[i].date, now);
                        ESP_LOGW(TAG, "escalation cap reached, missed: %s", g_esc[i].alm);
                    }
                }
            } else {
                g_esc[i].last_ring_ts = now;
                clock_alarm_t alarms[CLOCK_ALARM_MAX];
                size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
                for (size_t k = 0; k < n; k++) {
                    if (strcmp(alarms[k].id, g_esc[i].alm) == 0) {
                        ring(&alarms[k], g_esc[i].date, now);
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
        escalation_tick();
    }
}

QueueHandle_t alarm_engine_event_queue(void)
{
    return g_eng.queue;
}

esp_err_t alarm_engine_start(void)
{
    g_eng.queue = xQueueCreate(8, sizeof(clock_alarm_event_t));
    if (!g_eng.queue) {
        return ESP_ERR_NO_MEM;
    }
    /* Restore last_fired suppression state from NVS. */
    alarm_state_load_all();
    if (xTaskCreate(alarm_task, "alarm", 4096, NULL, 10, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "alarm engine started");
    return ESP_OK;
}

/* Ring events also open escalation slots (called from the bus/event pump). */
void alarm_engine_ring_seen(const clock_alarm_event_t *ev)
{
    if (ev->kind != CLOCK_ALARM_RING) {
        return;
    }
    for (int i = 0; i < 4; i++) {
        if (g_esc[i].active && strcmp(g_esc[i].alm, ev->alarm.id) == 0 &&
            strcmp(g_esc[i].date, ev->date) == 0) {
            return;  // already ringing
        }
    }
    for (int i = 0; i < 4; i++) {
        if (!g_esc[i].active) {
            size_t aln = strlen(ev->alarm.id);
            memcpy(g_esc[i].alm, ev->alarm.id,
                   aln < sizeof(g_esc[i].alm) ? aln : sizeof(g_esc[i].alm) - 1);
            g_esc[i].alm[sizeof(g_esc[i].alm) - 1] = 0;
            size_t dtn = strlen(ev->date);
            memcpy(g_esc[i].date, ev->date,
                   dtn < sizeof(g_esc[i].date) ? dtn : sizeof(g_esc[i].date) - 1);
            g_esc[i].date[sizeof(g_esc[i].date) - 1] = 0;
            g_esc[i].first_ring_ts = ev->ts;
            g_esc[i].last_ring_ts = ev->ts;
            g_esc[i].active = ev->alarm.require_exit;
            return;
        }
    }
}
