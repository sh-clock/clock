/*
 * power_modes.c — the clock's power-mode state machine (user spec).
 *
 * Transitions (user plan, verbatim semantics):
 *  NIGHT_STANDBY: LD2450 off, screen ON, GPS+SCD30 on, black wallpaper,
 *    orange text, radios (C61 core) off, alarms sync next day.
 *  NIGHT_SLEEP: ALL off except SCD30, GNSS, LD6003. Radios off.
 *    DEVIATION from the plan's "LD6003 shut down via EN pin when it
 *    cannot detect heart rate" rule: the EN gate is deliberately NOT
 *    applied in NIGHT_SLEEP. Presence is the mode's only wake source
 *    (exit rule b), so powering the radar off on a lost HR lock would
 *    self-deadlock the exit until the day window — the tick repowers
 *    it whenever HR is not valid (see the hr_valid branch in the
 *    NIGHT_SLEEP tick); only the ALARM and DAY_IDLE modes gate EN.
 *  DAY_IDLE: LD6003 off + screen off; LD2450 gates presence; walk-in
 *    (a MOVING target — a person, not the furniture the radar keeps
 *    tracking) -> ACTIVE. Gate is light (avoid false negatives: any
 *    genuine motion wakes).
 *  ACTIVE: everything on, glTF rendering on.
 *  ALARM: LD6003 off (brownout risk); LD2450 on; LEDs+audio ramp.
 *
 * Entry/exit rules (audit-fixed):
 *  - Enter NIGHT_SLEEP: night window AND dark (lux < threshold).
 *  - Exit NIGHT_SLEEP (checked FIRST, regardless of window):
 *      a) day window began -> ACTIVE regardless of light sensor, OR
 *      b) lux above threshold AND LD6003 presence -> NIGHT_STANDBY
 *         while brighter (light on => user awake), OR
 *      c) bright-room dead-sensor escape (wave-10 P1): lux above
 *         threshold sustained ~120 s while the LD6003 is DISCONNECTED
 *         -> NIGHT_STANDBY. Exit b can never fire with a dead radar
 *         (presence stuck false), there is no wake button, and the
 *         wake word is opt-in — without this the clock would sit
 *         screen-off and unusable until morning. This is the night
 *         side's symmetric twin of the DAY_IDLE 120 s dead-radar
 *         lockout escape below. ld6003_connected is the honest
 *         absent-sensor signal (3 s UART watchdog): presence==false
 *         alone is "nobody home", NOT "sensor gone", and must not
 *         trigger the escape.
 *  - NIGHT_STANDBY demotes back to NIGHT_SLEEP when it goes dark again.
 *  - ACTIVE -> DAY_IDLE on absence timeout OR both-radars-absent.
 *  - DAY_IDLE -> ACTIVE on LD2450 walk-in; last_presence_us is RESET
 *    on that transition so a just-repowered LD6003 gets its full grace
 *    period instead of being judged on stale absence.
 *  - DAY_IDLE -> ACTIVE after a 120 s lockout when the LD2450 is
 *    disconnected: a dead presence sensor must not brick the clock
 *    (honest reporting; the schedule is a hint, not enforcement).
 *  - Radios suspend is actually signalled over the bus (TELEMETRY).
 *  - alarm_override_schedule (settings): while an alarm is actively
 *    ringing in ALARM mode the automaton defers to it (the alarm task
 *    owns the mode). The setting decides whether a ring may CROSS the
 *    night boundary at all: the alarm task enters ALARM mode only when
 *    the setting is on or the ring starts outside the night window
 *    (power_modes_in_night_window); otherwise the ring proceeds (audio
 *    + LED + banner do not depend on the power mode) and the automaton
 *    stays in its NIGHT state.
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
#include "power_modes.h"
#include "sensor_hal.h"
#include "pps_time.h"
#include "alarm_engine.h"
#include "bus_client.h"

static const char *TAG = "power";

typedef struct {
    clock_mode_t mode;
    int64_t last_presence_us;     // LD6003 presence timestamp
    int64_t idle_since_us;         // DAY_IDLE entry stamp (lockout timer)
    int64_t bright_since_us;      // NIGHT_SLEEP bright-room stamp (dead
                                   // LD6003 escape, wave-10 P1; 0 = dark)
    bool night_window;            // computed each tick
    bool voice_hold;              // wake-word NIGHT_STANDBY hold
} power_t;

static power_t g_p = { .mode = CLOCK_MODE_ACTIVE };

/* One-shot "LD2450 disconnected in DAY_IDLE" warning. Reset on every
 * DAY_IDLE entry (in apply_mode) so each dead-radar episode logs once
 * instead of spamming at the 1 Hz tick rate. */
static bool s_warned;

/* Is local time within the night window [night_start, day_start)? */
static bool in_night_window(const clock_settings_t *s)
{
    time_t local = clock_time_epoch() + clock_time_tz_offset();
    struct tm tmv;
    localtime_r(&local, &tmv);
    int mins = tmv.tm_hour * 60 + tmv.tm_min;
    int night = s->night_start_hh * 60 + s->night_start_mm;
    int day = s->day_start_hh * 60 + s->day_start_mm;
    if (night <= day) {
        return mins >= night && mins < day;
    }
    /* window wraps midnight */
    return mins >= night || mins < day;
}

/* Public accessor: the alarm executor (audio_alarm.c RING path) must
 * apply the SAME night-window test as the tick when deciding whether a
 * ring may cross the schedule boundary (alarm_override_schedule). */
bool power_modes_in_night_window(void)
{
    clock_settings_t s;
    clock_settings_load(&s);
    return in_night_window(&s);
}

/* If the LD6003 cannot detect heart rate we shut it down via the EN
 * pin (user rule: "* if LD6003 cannot detect heart rate when I am
 * sleeping, it will be shut down via en pin"). */
static bool ld6003_wanted(bool in_sleep)
{
    if (!in_sleep) {
        return true;    /* ACTIVE/ALARM modes decide separately */
    }
    clock_sensors_t sn;
    clock_sensors_load(&sn);
    /* In NIGHT_SLEEP keep it on only while HR is detectable. */
    return sn.hr_valid;
}

static void apply_mode(clock_mode_t m)
{
    if (g_p.mode == m) {
        return;
    }
    clock_mode_t prev = g_p.mode;
    g_p.mode = m;
    /* Stamp the DAY_IDLE lockout window on entry; clear it on entry to
     * any other mode (the DAY_IDLE tick uses it for the dead-radar
     * escape). Same for the NIGHT_SLEEP bright-room stamp (dead-LD6003
     * escape): armed only while IN the mode. */
    if (m == CLOCK_MODE_DAY_IDLE) {
        g_p.idle_since_us = esp_timer_get_time();
        s_warned = false;
    } else {
        g_p.idle_since_us = 0;
    }
    if (m == CLOCK_MODE_NIGHT_SLEEP) {
        g_p.bright_since_us = 0;
    }
    switch (m) {
    case CLOCK_MODE_ACTIVE:
        sensor_hal_ld2450_power(true);
        sensor_hal_ld6003_power(true);
        sensor_hal_screen_power(true);
        break;
    case CLOCK_MODE_DAY_IDLE:
        /* LD6003 (via en pin) and screen powered down; LD2450 gates. */
        sensor_hal_ld6003_power(false);
        sensor_hal_screen_power(false);
        sensor_hal_ld2450_power(true);
        break;
    case CLOCK_MODE_NIGHT_STANDBY:
        /* LD2450 off, screen on; radios off via bus TELEMETRY. */
        sensor_hal_ld2450_power(false);
        sensor_hal_screen_power(true);
        break;
    case CLOCK_MODE_NIGHT_SLEEP:
        /* All off except SCD30 + GNSS + LD6003-if-HR. */
        sensor_hal_screen_power(false);
        sensor_hal_ld2450_power(false);
        sensor_hal_ld6003_power(ld6003_wanted(true));
        break;
    case CLOCK_MODE_ALARM:
        /* LD6003 off (brownout risk); LD2450 on for exit detection. */
        sensor_hal_ld6003_power(false);
        sensor_hal_ld2450_power(true);
        sensor_hal_screen_power(true);
        break;
    default:
        break;
    }
    ESP_LOGI(TAG, "mode %s -> %s", clock_mode_name(prev), clock_mode_name(m));

    clock_app_t *app = clock_app();
    bool suspend = (m == CLOCK_MODE_NIGHT_STANDBY ||
                    m == CLOCK_MODE_NIGHT_SLEEP);
    app->status.c61_suspend = suspend;
    /* Actually signal the engine (radios off at night; the real mode
     * also feeds the §10 WS status "state" via TELEMETRY). */
    bus_client_telemetry((uint8_t)m);
}

void power_modes_set(clock_mode_t m)
{
    apply_mode(m);
}

/* Wake-word hold: 'clock on' at night pins NIGHT_STANDBY while dark;
 * 'clock off' (or day) clears it. */
void power_modes_voice_hold(bool on)
{
    g_p.voice_hold = on;
}

clock_mode_t power_modes_get(void)
{
    return g_p.mode;
}

/* Main tick, called ~1 Hz from the sensor task after the snapshot is
 * refreshed. The ALARM mode is driven by the alarm task and overrides
 * this automaton while active. */
void power_modes_tick(void)
{
    if (g_p.mode == CLOCK_MODE_ALARM) {
        return;   // alarm task owns the mode until finished
    }

    clock_settings_t s;
    clock_settings_load(&s);
    clock_sensors_t sn;
    clock_sensors_load(&sn);

    bool night = in_night_window(&s);
    g_p.night_window = night;

    int64_t now_us = esp_timer_get_time();
    if (sn.presence) {
        g_p.last_presence_us = now_us;
    }

    if (g_p.mode == CLOCK_MODE_NIGHT_SLEEP) {
        /* Exit a: day window began -> ACTIVE regardless of light. */
        if (!night) {
            apply_mode(CLOCK_MODE_ACTIVE);
            g_p.last_presence_us = now_us;
            return;
        }
        /* Exit b: light on AND LD6003 presence -> NIGHT_STANDBY. The EN
         * gate must not power the radar off here: presence is the wake
         * source for this very decision (self-deadlock, audit #3). */
        if (sn.lux_valid && sn.lux > (float)s.night_lux_threshold &&
            sn.presence) {
            apply_mode(CLOCK_MODE_NIGHT_STANDBY);
            return;
        }
        /* Exit c (wave-10 P1): bright-room dead-sensor escape. Exit b
         * needs LD6003 presence; with the radar DISCONNECTED presence
         * can never go true, no wake button exists and the wake word
         * is opt-in — the clock would stay screen-off until morning.
         * Sustained brightness (~120 s, the DAY_IDLE dead-radar
         * lockout twin) with ld6003_connected FALSE (the honest
         * absent-sensor signal — presence==false alone is "nobody
         * home", not "sensor gone") is the user turning the light on
         * for good: leave NIGHT_SLEEP. */
        if (sn.lux_valid && sn.lux > (float)s.night_lux_threshold) {
            if (g_p.bright_since_us == 0) {
                g_p.bright_since_us = now_us;
                if (!sn.ld6003_connected) {
                    ESP_LOGW(TAG, "NIGHT_SLEEP: bright room with the "
                             "LD6003 disconnected - escape armed");
                }
            } else if (!sn.ld6003_connected &&
                       now_us - g_p.bright_since_us > 120000000LL) {
                apply_mode(CLOCK_MODE_NIGHT_STANDBY);
                return;
            }
        } else {
            g_p.bright_since_us = 0;
        }
        if (!sn.hr_valid) {
            sensor_hal_ld6003_power(true);   /* presence source stays alive */
        } else {
            sensor_hal_ld6003_power(ld6003_wanted(true));
        }
        return;
    }

    if (g_p.mode == CLOCK_MODE_NIGHT_STANDBY) {
        /* Demote back to NIGHT_SLEEP when it goes dark again (the light
         * was turned off); stay put otherwise (day-window escape is
         * handled by the day branch below since night==false).
         * The wake-word hold ('clock on' while dark) suspends the dark
         * demote until 'clock off' or day — the user asked for it. */
        if (night && !g_p.voice_hold) {
            bool dark = sn.lux_valid && sn.lux < (float)s.night_lux_threshold;
            if (dark) {
                apply_mode(CLOCK_MODE_NIGHT_SLEEP);
            }
        }
        /* Not night any more: fall through to the day switch below on
         * the next branch. */
        if (!night) {
            /* Day began while in standby: ACTIVE regardless of lux. */
            g_p.voice_hold = false;
            apply_mode(CLOCK_MODE_ACTIVE);
            g_p.last_presence_us = now_us;
        }
        return;
    }

    if (night) {
        /* Night window and we're in a day-ish mode: go dark => sleep. */
        bool dark = sn.lux_valid && sn.lux < (float)s.night_lux_threshold;
        if (dark) {
            apply_mode(CLOCK_MODE_NIGHT_SLEEP);
        }
        return;
    }

    /* Daytime side. */
    switch (g_p.mode) {
    case CLOCK_MODE_ACTIVE:
        if (g_p.last_presence_us == 0) {
            g_p.last_presence_us = now_us;
        }
        if (now_us - g_p.last_presence_us >
            (int64_t)s.absence_timeout_min * 60 * 1000000LL) {
            apply_mode(CLOCK_MODE_DAY_IDLE);
        } else if (!sn.ld2450_present && !sn.presence &&
                   sn.ld2450_connected) {
            /* LD2450 sees no target AND LD6003 no presence -> DAY_IDLE.
             * ld2450_connected guard: an absent radar must not fabricate
             * "nobody home" (honest disconnected reporting). */
            apply_mode(CLOCK_MODE_DAY_IDLE);
        }
        break;
    case CLOCK_MODE_DAY_IDLE:
        /* Walk-in: a MOVING LD2450 target -> ACTIVE. A static tracked
         * object (furniture the radar never drops) must not defeat the
         * absence timeout — ld2450.c flags targets above a small
         * conservative speed threshold, so any genuine walk-in motion
         * wakes (the gate stays light). Reset the absence clock so the
         * just-repowered LD6003 gets its grace period. */
        if (sn.ld2450_moving) {
            apply_mode(CLOCK_MODE_ACTIVE);
            g_p.last_presence_us = now_us;
        } else if (!sn.ld2450_connected) {
            /* Dead-radar lockout escape. A disconnected LD2450 can never
             * report a walk-in, so without this the clock would sit
             * with the screen off, unusable, for the whole day. The
             * system must report honestly when sensors are disconnected
             * — and the schedule is a hint, not a hard enforcement —
             * so after a 120 s lockout we give up on the dead radar
             * and make the clock usable again. LD6003 is off in
             * DAY_IDLE and cannot serve as a backup wake source; the
             * timeout is the only honest escape. */
            if (!s_warned) {
                ESP_LOGW(TAG, "LD2450 disconnected in DAY_IDLE: "
                         "lockout escape armed");
                s_warned = true;
            }
            if (g_p.idle_since_us != 0 &&
                now_us - g_p.idle_since_us > 120000000LL) {
                apply_mode(CLOCK_MODE_ACTIVE);
                g_p.last_presence_us = now_us;
            }
        }
        break;
    default:
        /* DAY window with no night/dark condition: ACTIVE regardless of
         * light sensor readings (user spec). */
        apply_mode(CLOCK_MODE_ACTIVE);
        g_p.last_presence_us = now_us;
        break;
    }
}

/* Alarm mode control from the alarm/audio task. */
void power_modes_alarm_set(bool active)
{
    if (active) {
        apply_mode(CLOCK_MODE_ALARM);
    } else {
        /* Return to whatever the automaton decides on next tick; prime
         * the presence clock so we don't instantly demote to DAY_IDLE. */
        apply_mode(CLOCK_MODE_ACTIVE);
        g_p.last_presence_us = esp_timer_get_time();
    }
}

/* Engine-side: is the C61 required to suspend its radios? */
bool power_modes_radios_off(void)
{
    return g_p.mode == CLOCK_MODE_NIGHT_STANDBY ||
           g_p.mode == CLOCK_MODE_NIGHT_SLEEP;
}

/* Is the LD2450 powered in the current mode? Mirrors the apply_mode
 * table (ACTIVE / DAY_IDLE / ALARM on, night modes off). The sensor
 * task gates the alarm engine's presence feed on this: a powered-off
 * radar reports NOTHING, and no-data is not "nobody in the room"
 * (honest-sensor principle — else a night alarm reads hours of
 * powered-off silence as absence and silences itself). */
bool power_modes_ld2450_powered(void)
{
    return g_p.mode == CLOCK_MODE_ACTIVE ||
           g_p.mode == CLOCK_MODE_DAY_IDLE ||
           g_p.mode == CLOCK_MODE_ALARM;
}

/* The alarm_override_schedule setting: while set, a firing alarm is
 * allowed to leave NIGHT_SLEEP/NIGHT_STANDBY outside the normal rules
 * (alarm wins over the sleep schedule boundaries). The alarm task now
 * enters ALARM mode conditionally — override on OR ring starting
 * outside the night window (audio_alarm.c) — so this query reports
 * whether an override-enabled alarm currently holds the mode. */
bool power_modes_alarm_override_active(void)
{
    clock_settings_t s;
    clock_settings_load(&s);
    return s.alarm_override_schedule && g_p.mode == CLOCK_MODE_ALARM;
}
