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
#include "sensor_hal.h"   /* hard alarm switch interlock (S34) */
#include "pps_time.h"
#include "bus_client.h"

/* §10 occurrence-date helper: defined below the emitters; forward-
 * declared because target builds use -std=gnu23 (implicit decls are
 * errors, unlike the gnu11 host selftest builds). */
static const char *ring_date_of(const char *alm);

static const char *TAG = "alarm";

/* ---- date helpers (fixed home-TZ offset; no DST) --------------------- */

/* Switch-gated alarm helper: an alarm whose armed opts record carries
 * ALARM_OPT_SWITCH rings only while the hard toggle reads ON. Switch
 * off at fire time skips the minute WITHOUT consuming last_fired —
 * the alarm re-fires at its next matching day/time once switched on.
 *
 * KNOWN COST (wave-10 P3, deliberately NOT "fixed"): this opens+reads
 * NVS once per alarm per 1 Hz tick (schedule_tick, hardsw_tick and
 * alarm_engine_next_ts all call through here — up to ~3x12 reads/s).
 * A per-id opts cache would need cross-task invalidation on every
 * alarm_opts_store/clear (UI task) plus the row-cache replace path;
 * the fake-NVS-backed in-memory host builds make a wrong cache
 * silently wrong in tests too. The reads hit the NVS cache in RAM
 * (nvs_open/get on a warm handle pair is a few hundred us) and the
 * tick is 1 Hz — measured cost, accepted until a profile shows it. */
static bool alarm_switch_gates(const clock_alarm_t *a)
{
    alarm_opts_t o;
    return alarm_opts_load(a->id, &o) &&
           (o.flags & ALARM_OPT_SWITCH) &&
           !sensor_hal_alarm_switch();
}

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

/* ---- WS radar emission sink (§10/§11) ---------------------------------- */

static alarm_engine_ws_sink_t s_ws_sink;

void alarm_engine_set_ws_sink(alarm_engine_ws_sink_t sink)
{
    s_ws_sink = sink;
}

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
    /* §10 wiring: every ring/silenced/snoozed/missed emission flows to
     * the WS radar (via the bus on the split device). Non-blocking
     * (the sink queues; L4). */
    if (s_ws_sink) {
        s_ws_sink(&ev);
    }
}

/* Ring tracking (see the user-facing termination surface below): a
 * forward decl so ring() can feed it before the full block. */
static void ring_track(const clock_alarm_t *a, const char *date);
static void ring_untrack(const char *alm);

static void ring(const clock_alarm_t *a, const char *date, uint32_t ts)
{
    emit(CLOCK_ALARM_RING, a, date, ts);
    ring_track(a, date);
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

    /* Minute-crossing detection (wave-10 P3): the old tm_sec==0 exact
     * test missed any alarm minute the 1 Hz tick did not land on
     * exactly (a GPS time jump, a stalled tick). Track the last
     * tick's local minute; when the minute index advanced, every
     * crossed minute is a fire candidate. A normal sec-0 tick crosses
     * exactly one minute — the current one — so steady-state behavior
     * is unchanged; a jump lands the skipped minutes once each (capped
     * at one day of crossings so a wild jump cannot machine-gun a
     * month of rings). */
    static int64_t s_last_min = -1;
    int64_t now_min = (int64_t)(local / 60);
    int64_t cross_from = s_last_min;
    s_last_min = now_min;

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
        /* Hard-toggle interlock: skip the whole minute while OFF (no
         * ring, no last_fired) — re-fires at the next match when ON. */
        if (alarm_switch_gates(a)) {
            continue;
        }
        bool fire = false;
        char fire_date[11] = { 0 };
        if (cross_from >= 0 && now_min > cross_from) {
            /* crossed-minute scan (jump-tolerant fire window) */
            int64_t lo = cross_from + 1;
            if (now_min - lo > 1440) {
                lo = now_min - 1440;
            }
            for (int64_t m = lo; m <= now_min; m++) {
                struct tm tmin;
                time_t mt = (time_t)(m * 60);
                localtime_r(&mt, &tmin);
                char mdate[11];
                strftime(mdate, sizeof(mdate), "%Y-%m-%d", &tmin);
                /* per-minute last_fired suppression (a jump across
                 * midnight must not re-fire yesterday's alarms) */
                if (a->last_fired_date[0] &&
                    strcmp(mdate, a->last_fired_date) <= 0) {
                    continue;
                }
                bool hit = false;
                if (a->kind == CLOCK_ALARM_ONCE) {
                    int y = 2000 + ((a->date_packed >> 9) & 0x7F);
                    int mo = (a->date_packed >> 5) & 0x0F;
                    int d = a->date_packed & 0x1F;
                    char date[11];
                    snprintf(date, sizeof(date), "%04d-%02d-%02d", y, mo, d);
                    hit = strcmp(date, mdate) == 0 &&
                          tmin.tm_hour == a->hh && tmin.tm_min == a->mm;
                } else {
                    hit = (a->days & day_bit_from_wday(tmin.tm_wday)) &&
                          tmin.tm_hour == a->hh && tmin.tm_min == a->mm;
                }
                if (hit) {
                    fire = true;
                    memcpy(fire_date, mdate, sizeof(fire_date));
                    break;
                }
            }
        } else if (tmv.tm_sec == 0) {
            /* same-minute fallback: the exact legacy match */
            if (a->kind == CLOCK_ALARM_ONCE) {
                int y = 2000 + ((a->date_packed >> 9) & 0x7F);
                int mo = (a->date_packed >> 5) & 0x0F;
                int d = a->date_packed & 0x1F;
                char date[11];
                snprintf(date, sizeof(date), "%04d-%02d-%02d", y, mo, d);
                if (strcmp(date, today) == 0 && tmv.tm_hour == a->hh &&
                    tmv.tm_min == a->mm) {
                    fire = true;
                }
            } else {
                if ((a->days & day_bit_from_wday(tmv.tm_wday)) &&
                    tmv.tm_hour == a->hh && tmv.tm_min == a->mm) {
                    fire = true;
                }
            }
            if (fire) {
                memcpy(fire_date, today, sizeof(fire_date));
            }
        }
        if (fire) {
            ESP_LOGI(TAG, "firing %s at %s %02d:%02d",
                     a->id, fire_date, a->hh, a->mm);
            ring(a, fire_date, (uint32_t)now);
            /* Suppression: targeted update under the cache lock (never a
             * full-cache replace that could revert concurrent row edits). */
            clock_row_cache_set_last_fired(a->id, fire_date);
            alarm_state_save(a->id, fire_date);
        }
    }
}

/* ---- escalation (§11: 5-min re-ring, 360-min cap -> MISSED) -------------
 *
 * Exit-proof termination lives BELOW (after end_one/the ring tracking
 * it needs): a validated proof must END the ringing alarm, not just
 * close the escalation slot. */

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
            emit(CLOCK_ALARM_SNOOZED, &alarms[i], ring_date_of(alm),
                 (uint32_t)clock_time_epoch());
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
                    /* wave-10 P2-2: the row may have been disabled (or
                     * hard-switch gated) while the snooze was pending —
                     * a disabled alarm must NOT re-ring. Cancel the
                     * snooze WITHOUT consuming last_fired: once the row
                     * is re-enabled it fires at its next real hh:mm. */
                    if (!alarms[k].enabled || alarm_switch_gates(&alarms[k])) {
                        ESP_LOGI(TAG, "snooze of %s cancelled (row disabled "
                                 "or switch-gated mid-snooze)",
                                 g_snooze[j].alm);
                        break;
                    }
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

/* ---- hard alarm switch (session 34) ------------------------------------
 * Owner feature: a physical SPST toggle to GND (SENSOR_HAL_ALARM_SW,
 * active LOW) picks ONE alarm (the unique enabled alarm whose armed
 * alarm_opts record carries ALARM_OPT_SWITCH). While the switch reads
 * ON, that alarm re-fires every hardsw_period_min minutes IN ADDITION
 * to its normal hh:mm schedule — the switch ADDS periodic re-fires, it
 * never disables the schedule. Rules:
 *   (a) switch OFF: no periodic rings, and the schedule RESETS —
 *       next_ts is recomputed from the moment it turns ON again
 *       (next fire one full period after the ON edge);
 *   (b) do not double-fire within the same minute as a schedule ring
 *       (snooze/escalation re-rings already space themselves; a
 *       last_ring within 60 s means a schedule/snooze ring just
 *       sounded — skip this periodic one);
 *   (c) last_fired self-suppression does NOT apply here — the whole
 *       point is periodic re-fire;
 *   (d) settings are cached and reloaded only on a switch-state CHANGE
 *       edge (a settings read per 1 Hz tick would be needlessly heavy).
 * The re-fire goes through ring(), so the RING executor applies the
 * per-alarm opts (volume/ramp/light/sound) and ring_track/escalation
 * behave identically to any other ring; the WS sink emits every
 * periodic RING event, which is what the phone's remote-control view
 * sees. Snooze slots are deliberately NOT reused: a user SNOOZE (or a
 * presence-proof silence) must not re-arm the hard-switch re-fire —
 * dedicated engine-local state, reset on every OFF edge. */
typedef struct {
    char     alm[48];       /* the linked alarm id ("" while unlinked) */
    uint32_t next_ts;      /* absolute epoch (UTC) of the next re-fire */
} hardsw_t;

static hardsw_t g_hardsw;
static bool     s_hardsw_last_on;   /* switch level last tick (edge det) */
static bool     s_hardsw_active;    /* switch has been ON since the edge */
static uint16_t s_hardsw_period;    /* cached hardsw_period_min (edge load) */
static uint32_t s_hardsw_last_ring;  /* last re-fire epoch (double-fire guard) */

static void hardsw_reset(void)
{
    g_hardsw.alm[0] = 0;
    g_hardsw.next_ts = 0;
    s_hardsw_active = false;
    s_hardsw_last_ring = 0;
}

static void hardsw_tick(void)
{
    bool on = sensor_hal_alarm_switch_on();

    /* (a)/(d) OFF edge: kill the schedule (next fire is recomputed on
     * the next ON edge, one full period later — NOT resumed from the
     * pre-OFF next_ts). Settings reload happens on BOTH edges (period
     * may have been edited while the switch was off). */
    if (on != s_hardsw_last_on) {
        clock_settings_t s;
        clock_settings_load(&s);
        s_hardsw_period = s.hardsw_period_min;
        if (s_hardsw_period < 5) {
            s_hardsw_period = 5;   /* range floor (UI slider 5..120) */
        }
        s_hardsw_last_on = on;
        if (!on) {
            hardsw_reset();
            ESP_LOGI(TAG, "hard switch OFF: periodic re-fires stopped");
        } else {
            s_hardsw_active = true;
        }
    }

    if (!s_hardsw_active) {
        return;
    }

    /* Relink every tick (cheap: one row-cache snapshot read; the rows
     * may sync/change at any time, and the opts record is per-alarm). */
    clock_alarm_t alarms[CLOCK_ALARM_MAX];
    size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
    const clock_alarm_t *linked = NULL;
    for (size_t k = 0; k < n; k++) {
        if (!alarms[k].enabled) {
            continue;
        }
        alarm_opts_t o;
        if (alarm_opts_load(alarms[k].id, &o) &&
            (o.flags & ALARM_OPT_SWITCH)) {
            linked = &alarms[k];
            break;   /* unique by contract: the settings picker arms ONE */
        }
    }
    if (!linked) {
        /* No linked alarm right now (flag cleared / row deleted /
         * disabled): hold, keep the schedule empty. */
        g_hardsw.alm[0] = 0;
        g_hardsw.next_ts = 0;
        return;
    }
    if (strcmp(g_hardsw.alm, linked->id) != 0) {
        /* Link changed (different alarm now carries the flag): reset
         * the schedule so the first re-fire is a full period out.
         * alm[48] vs id[53]: truncation can't happen for a REAL row id
         * ("alm:"+uuid4 = 44 chars); clamp like the snooze path. */
        size_t aln = strlen(linked->id);
        if (aln >= sizeof(g_hardsw.alm)) {
            aln = sizeof(g_hardsw.alm) - 1;
        }
        memcpy(g_hardsw.alm, linked->id, aln);
        g_hardsw.alm[aln] = '\0';
        g_hardsw.next_ts = 0;
        s_hardsw_last_ring = 0;
        ESP_LOGI(TAG, "hard switch linked to %s", linked->id);
    }

    uint32_t now = (uint32_t)clock_time_epoch();
    if (g_hardsw.next_ts == 0) {
        /* ON edge (or fresh link): first periodic fire one full period
         * from now — "the user chooses the period", not an instant
         * burst. */
        g_hardsw.next_ts = now + (uint32_t)s_hardsw_period * 60u;
        return;
    }
    /* Backward time step (GPS resync): re-arm, same as snooze_tick. */
    if (now < s_hardsw_last_ring && s_hardsw_last_ring != 0) {
        s_hardsw_last_ring = now;
        g_hardsw.next_ts = now + (uint32_t)s_hardsw_period * 60u;
        return;
    }
    if (now < g_hardsw.next_ts) {
        return;
    }
    /* (b) double-fire guard: a schedule ring (or snooze/escalation
     * re-ring) within the last 60 s already sounded this alarm — skip
     * this periodic one, try again next period. */
    if (s_hardsw_last_ring != 0 && now - s_hardsw_last_ring < 60u) {
        g_hardsw.next_ts = now + (uint32_t)s_hardsw_period * 60u;
        return;
    }
    char date[11];
    time_t local = (time_t)now + clock_time_tz_offset();
    struct tm tmv;
    localtime_r(&local, &tmv);
    strftime(date, sizeof(date), "%Y-%m-%d", &tmv);
    /* (c) periodic ring: full opts/WS/ring-track treatment; the RING
     * executor applies the per-alarm record exactly as for a schedule
     * ring, and the WS sink flows each one to the phone. */
    ring((const clock_alarm_t *)linked, date, now);
    s_hardsw_last_ring = now;
    g_hardsw.next_ts = now + (uint32_t)s_hardsw_period * 60u;
}

bool alarm_engine_hardsw_linked(void)
{
    clock_alarm_t alarms[CLOCK_ALARM_MAX];
    size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
    for (size_t k = 0; k < n; k++) {
        if (!alarms[k].enabled) {
            continue;
        }
        alarm_opts_t o;
        if (alarm_opts_load(alarms[k].id, &o) &&
            (o.flags & ALARM_OPT_SWITCH)) {
            return true;
        }
    }
    return false;
}

uint32_t alarm_engine_hardsw_next_ts(void)
{
    if (!s_hardsw_active) {
        return 0;
    }
    return g_hardsw.next_ts;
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
                /* wave-10 P2-1: untrack BEFORE emit (end_one's order —
                 * see below) so the MISSED alarm leaves
                 * alarm_is_active() false: the banner comes down and
                 * no later end path emits a spurious SILENCED. */
                ring_untrack(g_eng.esc[i].alm);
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

/* ---- user-facing termination surface (§11 interaction model) --------
 * The alarm rings until one of: SILENCED (user tap / LD2450 absence),
 * SNOOZED (user hold: absolute re-ring), or MISSED (escalation cap).
 *
 * A ring opens an escalation slot ONLY for require_exit alarms (see
 * alarm_engine_ring_seen), so "what is ringing" is tracked separately in
 * s_ring[]. All public setters below run from other tasks (UI, sensor)
 * and are guarded by s_lock against the 1 Hz scheduler tick. */

#define SNOOZE_CAP_MIN 30
#define RING_SLOTS CLOCK_ALARM_MAX

static SemaphoreHandle_t s_lock;
static char s_ring[RING_SLOTS][48];     /* alarm ids currently ringing */
static char s_ring_date[RING_SLOTS][11]; /* occurrence date of each ring
                                          * (§10: occ binds alm+date, so
                                          * silenced/snoozed must carry
                                          * the ring's date, not "") */
static int s_ring_n;

/* ---- room-presence model (§11 "person left => alarm ends") ----------------
 * Two honest sources feed ONE effective verdict:
 *   radar  — the LD2450 while powered+connected (sensor task calls
 *            alarm_engine_set_presence / _presence_unknown; night modes
 *            cut the radar, §18.3);
 *   phone  — the ui's §10 status "state" (advisory), relayed engine->P4
 *            as the §18.4 sketch PRESENCE frame (bus_client.c ->
 *            alarm_engine_phone_presence). "present"/"night" = the user
 *            is home (night = asleep at home); "away" = gone.
 * Effective verdict = radar when it has data, else the phone, else
 * unknown — and unknown is NOT absence (honest-sensor principle: no
 * absence accrues without a source actually reporting; a night alarm
 * must not read powered-off silence as "nobody home"). The
 * s_person_present/s_presence_known pair below IS the effective
 * verdict; sources recompute it through presence_recompute_locked,
 * which keeps the edge rules: present cancels absence, the first
 * known-absent verdict after unknown starts the clock NOW. */
static bool s_person_present = true;   /* EFFECTIVE verdict (see above) */
static bool s_presence_known = true;
static bool s_radar_present = true;    /* LD2450 source */
static bool s_radar_known = true;
static bool s_phone_present;           /* §10 ui status source */
static bool s_phone_known;
static uint32_t s_absent_since;          /* epoch the last source said "gone" */
static bool s_absent_latched;            /* N s of absence => person left */

/* Called from ring() — always inside the locked tick. */
static void ring_track(const clock_alarm_t *a, const char *date)
{
    for (int i = 0; i < s_ring_n; i++) {
        if (strcmp(s_ring[i], a->id) == 0) {
            if (date && date[0]) {
                snprintf(s_ring_date[i], sizeof(s_ring_date[i]), "%s", date);
            }
            return;
        }
    }
    if (s_ring_n < RING_SLOTS) {
        size_t aln = strlen(a->id);
        if (aln >= sizeof(s_ring[0])) {
            aln = sizeof(s_ring[0]) - 1;
        }
        memcpy(s_ring[s_ring_n], a->id, aln);
        s_ring[s_ring_n][aln] = 0;
        snprintf(s_ring_date[s_ring_n], sizeof(s_ring_date[s_ring_n]), "%s",
                 date ? date : "");
        s_ring_n++;
    }
}

/* Occurrence date a ringing alarm rang on (for the §10 event payloads:
 * ring/silenced/snoozed occ keys on alm+date). "" when unknown. */
static const char *ring_date_of(const char *alm)
{
    for (int i = 0; i < s_ring_n; i++) {
        if (strcmp(s_ring[i], alm) == 0) {
            return s_ring_date[i];
        }
    }
    return "";
}

static void ring_untrack(const char *alm)
{
    for (int i = 0; i < s_ring_n; i++) {
        if (strcmp(s_ring[i], alm) == 0) {
            memmove(s_ring[i], s_ring[i + 1],
                    (size_t)(s_ring_n - 1 - i) * sizeof(s_ring[0]));
            s_ring_n--;
            return;
        }
    }
}

bool alarm_is_active(void)
{
    return s_ring_n > 0;
}

/* End ONE ringing alarm: emits kind (the audio/LED executor listens on
 * the event queue), closes any escalation slot and stops tracking it.
 * Caller holds s_lock.
 *
 * Order (wave-10 P2-4): ring_untrack runs BEFORE emit. The audio
 * executor decides whether to stop the flash/ramp by querying
 * alarm_is_active() when it receives the end event; with emit first, a
 * racing audio task could dequeue the event while this alarm is still
 * tracked, see "something rings" and never stop a LONE ring. Untrack
 * first, and the event arrives with the ring set already updated. */
static void end_one(const clock_alarm_t *a, clock_alarm_event_kind_t kind)
{
    /* The §10 payload needs the occurrence date (occ = HMAC over
     * alm+date): use the date the alarm RANG on, not today (a snooze
     * or absence-proof after midnight still belongs to the ring's
     * occurrence). Captured BEFORE untrack (ring_untrack memmoves the
     * s_ring_date storage it points into). */
    char rd[11];
    snprintf(rd, sizeof(rd), "%s", ring_date_of(a->id));
    for (int j = 0; j < ESCALATION_SLOTS; j++) {
        if (g_eng.esc[j].active && strcmp(g_eng.esc[j].alm, a->id) == 0) {
            g_eng.esc[j].active = false;
        }
    }
    ring_untrack(a->id);
    emit(kind, a, rd, (uint32_t)clock_time_epoch());
}

/* ---- exit proof (§10 ui->clock event, relayed by the C61; §18.3) --------
 * A VALIDATED proof ends the alarm, not just the escalation re-ring
 * bookkeeping: without this the remote path stopped the 5-min re-rings
 * but left the current ring playing (audio ramp + WS2812 flash keep
 * running — audio_alarm only stops on SILENCED/MISSED/SNOOZED — and
 * the banner stayed up via alarm_is_active). The local LD2450-absence
 * proof has always ended it through end_one(SILENCED) below; the
 * remote path must do exactly the same. Caller holds s_lock. Returns
 * whether an outstanding occurrence matched (and was ended). */
static bool notify_exit_proof_locked(const char *alm, const char *date)
{
    bool hit = false;
    for (int i = 0; i < ESCALATION_SLOTS; i++) {
        if (g_eng.esc[i].active && strcmp(g_eng.esc[i].alm, alm) == 0 &&
            strcmp(g_eng.esc[i].date, date) == 0) {
            g_eng.esc[i].active = false;
            hit = true;
            ESP_LOGI(TAG, "exit proof accepted for %s", alm);
        }
    }
    if (!hit) {
        return false;   /* no outstanding require_exit occurrence */
    }
    clock_alarm_t alarms[CLOCK_ALARM_MAX];
    size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
    for (size_t i = 0; i < n; i++) {
        if (!alarms[i].require_exit || strcmp(alarms[i].id, alm) != 0) {
            continue;
        }
        bool ringing = false;
        for (int k = 0; k < s_ring_n; k++) {
            if (strcmp(s_ring[k], alarms[i].id) == 0) {
                ringing = true;
                break;
            }
        }
        if (ringing) {
            end_one(&alarms[i], CLOCK_ALARM_SILENCED);
        }
    }
    return true;
}

/* Called from the bus RX task (BUS_T_EXIT_PROOF_SEALED — the C61
 * sealed + validated a WS §10 exit_proof against the outstanding
 * occurrence) and, in its locked form, from presence_tick (the local
 * LD2450-absence proof, which already holds s_lock). */
void alarm_engine_notify_exit_proof(const char *alm, const char *date)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    notify_exit_proof_locked(alm, date);
    xSemaphoreGive(s_lock);
}

void alarm_user_silence(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* Snapshot the cache once; end every non-require_exit ringing alarm. */
    clock_alarm_t alarms[CLOCK_ALARM_MAX];
    size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
    for (size_t i = 0; i < n; i++) {
        const clock_alarm_t *a = &alarms[i];
        if (a->require_exit) {
            continue;   /* §11: ends via exit proof or the cap, not a tap */
        }
        bool ringing = false;
        for (int k = 0; k < s_ring_n; k++) {
            if (strcmp(s_ring[k], a->id) == 0) {
                ringing = true;
                break;
            }
        }
        if (ringing) {
            end_one(a, CLOCK_ALARM_SILENCED);
        }
    }
    ESP_LOGI(TAG, "user silenced (%d still ringing)", s_ring_n);
    xSemaphoreGive(s_lock);
}

void alarm_user_snooze(uint16_t minutes)
{
    if (!s_lock) {
        return;
    }
    if (minutes > SNOOZE_CAP_MIN) {
        minutes = SNOOZE_CAP_MIN;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    clock_alarm_t alarms[CLOCK_ALARM_MAX];
    size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
    for (size_t i = 0; i < n; i++) {
        const clock_alarm_t *a = &alarms[i];
        if (a->require_exit) {
            continue;   /* not snoozable either (§11) */
        }
        /* Only alarms that are actually ringing: end_one emits SNOOZED. */
        bool ringing = false;
        for (int k = 0; k < s_ring_n; k++) {
            if (strcmp(s_ring[k], a->id) == 0) {
                ringing = true;
                break;
            }
        }
        if (!ringing) {
            continue;
        }
        /* alarm_engine_snooze() emits SNOOZED and arms the absolute
         * re-ring; here just close the escalation slot and stop
         * tracking (not audible again until the re-ring fires). */
        for (int j = 0; j < ESCALATION_SLOTS; j++) {
            if (g_eng.esc[j].active && strcmp(g_eng.esc[j].alm, a->id) == 0) {
                g_eng.esc[j].active = false;
            }
        }
        ring_untrack(a->id);
        alarm_engine_snooze(a->id, minutes);
    }
    ESP_LOGI(TAG, "user snoozed %u min", minutes);
    xSemaphoreGive(s_lock);
}

/* ---- presence feed (tri-state at the source, two sources) -------
 * See the model block above. Public setters only record a SOURCE
 * verdict; presence_recompute_locked folds the sources into the
 * effective verdict under the lock. The caller (sensor task) feeds
 * radar verdicts only while the radar is up; the bus RX task feeds
 * phone verdicts when the engine relays a §10 ui status PRESENCE
 * frame. */

/* Caller holds s_lock. src names the logging source ("LD2450"/"phone"). */
static void presence_recompute_locked(const char *src)
{
    bool known, present;
    if (s_radar_known) {
        known = true;
        present = s_radar_present;
    } else if (s_phone_known) {
        known = true;
        present = s_phone_present;
    } else {
        known = false;
        present = false;
    }
    if (!known) {
        if (s_presence_known) {
            ESP_LOGI(TAG, "%s: no data (off/disconnected) — presence unknown",
                     src);
        }
        s_presence_known = false;
        s_absent_since = 0;
        s_absent_latched = false;
        return;
    }
    if (present) {
        if (!s_person_present) {
            ESP_LOGI(TAG, "%s: person present again", src);
        }
        s_person_present = true;
        s_presence_known = true;
        s_absent_since = 0;
        s_absent_latched = false;
    } else if (s_person_present || !s_presence_known) {
        /* present->absent edge, or the FIRST known verdict after a
         * no-data gap (a source just powered on / the phone just
         * reported): the absence clock starts NOW — never from a
         * stale pre-gap stamp. */
        s_person_present = false;
        s_presence_known = true;
        s_absent_since = (uint32_t)clock_time_epoch();
        ESP_LOGI(TAG, "%s: nobody in the room", src);
    }
}

void alarm_engine_set_presence(bool person_present)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_radar_present = person_present;
    s_radar_known = true;
    presence_recompute_locked("LD2450");
    xSemaphoreGive(s_lock);
}

/* No-data feed (radar powered off or disconnected): hold absence
 * accrual — stamp cleared, nothing latched, nothing marked present.
 * The next set_presence() verdict starts from a fresh state, so
 * absence cannot age across a powered-off gap. The PHONE source
 * survives: it covers exactly the radar's blind windows. */
void alarm_engine_presence_unknown(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_radar_known = false;
    presence_recompute_locked("LD2450");
    xSemaphoreGive(s_lock);
}

/* §10 ui status "state" (advisory), relayed by the engine as the
 * §18.4 sketch PRESENCE frame: the phone's user-presence verdict.
 * present=true is "present"/"night" (the user is home — night means
 * asleep at home, NOT absent); false is "away". */
void alarm_engine_phone_presence(bool present)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_phone_present = present;
    s_phone_known = true;
    presence_recompute_locked("phone");
    xSemaphoreGive(s_lock);
}

/* Room absence (LD2450, or the phone's §10 "away" via PRESENCE when the
 * radar is dark) -> exit proof ends the ringing require_exit alarms
 * (§11: "person left => alarm ends"). Runs on the alarm task tick so
 * engine state is single-threaded here; the public setters above only
 * record the verdict. */
static void presence_tick(void)
{
    if (s_ring_n == 0 || !s_presence_known || s_person_present ||
        s_absent_latched) {
        return;
    }
    uint32_t now = (uint32_t)clock_time_epoch();
    if (s_absent_since == 0 || now < s_absent_since) {
        s_absent_since = now;   /* time stepped back (GPS resync): re-arm */
        return;
    }
    if (now - s_absent_since < (uint32_t)CONFIG_CLOCK_ALARM_EXIT_ABSENCE_SECONDS) {
        return;
    }
    s_absent_latched = true;
    time_t local = clock_time_epoch() + clock_time_tz_offset();
    struct tm tmv;
    localtime_r(&local, &tmv);
    char today[11];
    strftime(today, sizeof(today), "%Y-%m-%d", &tmv);
    clock_alarm_t alarms[CLOCK_ALARM_MAX];
    size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
    for (size_t i = 0; i < n; i++) {
        const clock_alarm_t *a = &alarms[i];
        bool ringing = false;
        for (int k = 0; k < s_ring_n; k++) {
            if (strcmp(s_ring[k], a->id) == 0) {
                ringing = true;
                break;
            }
        }
        if (!ringing) {
            continue;
        }
        if (a->require_exit) {
            /* Proof on the occurrence the alarm RANG on (a ring after
             * midnight belongs to its ring date): the locked variant
             * also ENDS the ringing alarm (SILENCED emit), so only the
             * alarms it could not match fall through to end_one. */
            const char *rd = ring_date_of(a->id);
            const char *occ_date = rd[0] ? rd : today;
            bool ended = notify_exit_proof_locked(a->id, occ_date);
            bus_client_send_exit_proof(a->id, occ_date);
            ESP_LOGI(TAG, "exit proof (room absence %us) for %s",
                     (unsigned)(now - s_absent_since), a->id);
            if (!ended) {
                end_one(a, CLOCK_ALARM_SILENCED);
            }
        } else {
            end_one(a, CLOCK_ALARM_SILENCED);
        }
    }
    /* Person is gone: any pending snooze re-ring of theirs dies too. */
    for (int j = 0; j < CLOCK_ALARM_MAX; j++) {
        g_snooze[j].active = false;
    }
}

static void alarm_task(void *arg)
{
    while (1) {
        /* Wait for the PPS-disciplined top-of-second tick. pps_time
         * blocks until the next second boundary (lead applied). */
        clock_time_wait_second();
        if (s_lock) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
        }
        schedule_tick();
        snooze_tick();
        hardsw_tick();
        escalation_tick();
        presence_tick();
        if (s_lock) {
            xSemaphoreGive(s_lock);
        }
    }
}

QueueHandle_t alarm_engine_event_queue(void)
{
    return g_eng.queue;
}

/* Next firing time (unix seconds, UTC) across enabled alarms, for the
 * statusbar "time to next alarm" field. Uses the same 05:00 floor and
 * day logic as the scheduler. schedule_tick fires on WALL time (epoch
 * + tz offset), so the day/hh:mm match tests below run in wall space;
 * every candidate is then converted to a true UTC epoch (wall value
 * minus tz offset) before it is compared with `now` or returned. */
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
        /* Switch OFF: a gated alarm must not be advertised (it would
         * never ring) — invisible in next_ts until switched on. */
        if (alarm_switch_gates(a)) {
            continue;
        }
        uint32_t candidate = 0;   /* UTC epoch of the next firing */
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
                /* t2 holds WALL fields, so timegm yields a wall value
                 * (true UTC + tz offset). Subtract the offset ONCE to
                 * get the UTC epoch; guard against `now` (UTC) too. */
                time_t t_utc = t - clock_time_tz_offset();
                if (t_utc > now) {
                    candidate = (uint32_t)t_utc;
                }
            }
        } else {
            /* Search the next 8 days for the first day that matches. */
            for (int add = 0; add < 8; add++) {
                time_t day = local + (time_t)add * 86400;
                struct tm td;
                localtime_r(&day, &td);
                if (a->days & day_bit_from_wday(td.tm_wday)) {
                    int secs_today = td.tm_hour * 3600 + td.tm_min * 60 + td.tm_sec;
                    /* Wall moment of hh:mm: `local`/`day` are wall
                     * values (UTC + tz offset), so t is too. Convert
                     * to UTC ONCE (subtract tz offset) because `now`
                     * is a true UTC epoch. */
                    time_t t = day - secs_today + a->hh * 3600 + a->mm * 60;
                    time_t t_utc = t - clock_time_tz_offset();
                    if (t_utc > now) {
                        candidate = (uint32_t)t_utc;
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
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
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
static void ring_seen_locked(const clock_alarm_event_t *ev)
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

void alarm_engine_ring_seen(const clock_alarm_event_t *ev)
{
    /* Called from the audio task AND the bus RX task; writes g_eng.esc[]
     * so it must hold s_lock like every other writer (audit #2). */
    if (!s_lock) { return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ring_seen_locked(ev);
    xSemaphoreGive(s_lock);
}
