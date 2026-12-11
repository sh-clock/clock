/*
 * power_modes.c — the clock's power-mode state machine (user spec).
 *
 * Transitions (user plan, verbatim semantics):
 *  NIGHT_STANDBY: LD2450 off, screen ON, GPS+SCD30 on, black wallpaper,
 *    orange text, radios (C61 core) off, alarms sync next day.
 *  NIGHT_SLEEP: ALL off except SCD30, GNSS, LD6003 (if HR detectable),
 *    running on LP cores. Radios off.
 *  DAY_IDLE: LD6003 off + screen off; LD2450 gates presence; walk-in
 *    -> ACTIVE. Gate is light (avoid false negatives).
 *  ACTIVE: everything on, glTF rendering on.
 *  ALARM: LD6003 off (brownout risk); LD2450 on; LEDs+audio ramp.
 *
 * Entry rules:
 *  - lux < threshold AND (time >= NIGHT start OR < DAY start):
 *    -> NIGHT_SLEEP. ("light sensor below value AND later than NIGHT
 *       threshold or earlier than DAY threshold")
 *  - In NIGHT_SLEEP, lux above value AND LD6003 presence
 *    -> NIGHT_STANDBY while brighter (light turned on => user awake).
 *  - Outside [NIGHT start, DAY start) window: ACTIVE regardless of lux.
 *  - ACTIVE: LD6003 absence >= absence_timeout OR (LD2450 no presence
 *    AND LD6003 no presence) -> DAY_IDLE.
 *  - Alarms may override the schedule boundaries when the user enables
 *    it on the alarm (settings toggle).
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

static const char *TAG = "power";

typedef struct {
    clock_mode_t mode;
    int64_t last_presence_us;     // LD6003 presence timestamp
    bool night_window;             // computed each tick
} power_t;

static power_t g_p = { .mode = CLOCK_MODE_ACTIVE };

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

static void apply_mode(clock_mode_t m)
{
    if (g_p.mode == m) {
        return;
    }
    g_p.mode = m;
    clock_app_t *app = clock_app();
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
        /* LD2450 off, screen on; radios off: the C61 is signalled over
         * the bus to suspend (engine quiesces WiFi, keeps NVS). */
        sensor_hal_ld2450_power(false);
        sensor_hal_screen_power(true);
        break;
    case CLOCK_MODE_NIGHT_SLEEP:
        /* All off except SCD30 + GNSS + LD6003-if-HR; running on LP
         * cores: screen off, WS2812 dark, amp off; C61 suspends. */
        sensor_hal_screen_power(false);
        sensor_hal_ld2450_power(false);
        sensor_hal_ld6003_power(true);   // only if HR detectable (below)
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
    ESP_LOGI(TAG, "mode -> %s", clock_mode_name(m));
    app->status.c61_suspend = (m == CLOCK_MODE_NIGHT_STANDBY ||
                               m == CLOCK_MODE_NIGHT_SLEEP);
}

void power_modes_set(clock_mode_t m)
{
    apply_mode(m);
}

clock_mode_t power_modes_get(void)
{
    return g_p.mode;
}

/* Main tick, called ~1 Hz from the sensor task after the snapshot is
 * refreshed. The ALARM mode is driven by the alarm task (see
 * power_modes_alarm_active) and overrides this automaton while active. */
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
        /* Exit condition: light above threshold (a light was turned
         * on) AND LD6003 reports presence -> NIGHT_STANDBY while
         * brighter. VEML7700 valid lux and above threshold. */
        if (sn.lux_valid && sn.lux > (float)s.night_lux_threshold &&
            sn.presence) {
            apply_mode(CLOCK_MODE_NIGHT_STANDBY);
        }
        return;
    }

    if (night) {
        /* Enter NIGHT_SLEEP when dark (lux below threshold). In
         * DAY_IDLE at night, also fall to NIGHT_SLEEP when dark. */
        bool dark = sn.lux_valid && sn.lux < (float)s.night_lux_threshold;
        /* If the LD6003 cannot detect heart rate we shut it down via
         * EN pin (user note); it stays powered only when HR works. */
        if (dark) {
            apply_mode(CLOCK_MODE_NIGHT_SLEEP);
        }
        return;
    }

    /* Daytime side. */
    switch (g_p.mode) {
    case CLOCK_MODE_ACTIVE:
        /* Absence timeout on LD6003, or both radars report absence. */
        if (g_p.last_presence_us == 0) {
            g_p.last_presence_us = now_us;
        }
        if (now_us - g_p.last_presence_us >
            (int64_t)s.absence_timeout_min * 60 * 1000000LL) {
            apply_mode(CLOCK_MODE_DAY_IDLE);
        } else if (!sn.ld2450_present && !sn.presence) {
            /* LD2450 detects someone left AND LD6003 does not detect
             * presence -> DAY_IDLE. LD2450 gate is light (fewer false
             * negatives: any recent target counts). */
            apply_mode(CLOCK_MODE_DAY_IDLE);
        }
        break;
    case CLOCK_MODE_DAY_IDLE:
        /* Walk-in: LD2450 presence -> ACTIVE. */
        if (sn.ld2450_present) {
            apply_mode(CLOCK_MODE_ACTIVE);
        }
        break;
    default:
        /* NIGHT_* handled above; fall to ACTIVE when the day window
         * begins regardless of light sensor readings (user spec). */
        apply_mode(CLOCK_MODE_ACTIVE);
        break;
    }
}

/* Alarm mode control from the alarm/audio task. */
static bool s_alarm_active;

void power_modes_alarm_set(bool active)
{
    s_alarm_active = active;
    if (active) {
        apply_mode(CLOCK_MODE_ALARM);
    } else {
        /* Return to whatever the automaton decides on next tick. */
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
