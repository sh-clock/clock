/*
 * audio_alarm.c — alarm sound+light executor.
 *
 * On RING: LEDs flash white full brightness; sound ramps 5% -> the
 * user-settable target (settings alarm_volume_max) over the
 * user-settable period (alarm_ramp_seconds). Both are loaded from the
 * settings store per ring; the CONFIG_* constants are only defaults.
 * Volume is capped in software: the MAX98357A drives a 3W/4ohm speaker
 * at smartphone-loudness parity.
 *
 * Per-alarm overrides (local UI "ALL options" clause): an ARMED
 * alarm_opts_t NVS record (alarm_state.c, device-side like last_fired)
 * replaces the global volume/ramp/night-override/light/sound for THAT
 * alarm; light/sound off give a silent (LED-only) or sound-only alarm.
 *
 * The settings store also drives the POWER side of a ring:
 * alarm_override_schedule (default on) lets a firing alarm cross the
 * automatic night/day boundary (ALARM mode: screen on, full power).
 * With it off and the ring starting inside the night window, the
 * alarm still rings — audio ramp, LED flash and the UI banner do not
 * depend on the power mode — but the power automaton is left in its
 * NIGHT state (dark room stays dark; only sound+LED announce).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_model.h"
#include "clock_app.h"
#include "alarm_engine.h"
#include "power_modes.h"
#include "sensor_hal.h"
#include "audio_alarm.h"

static const char *TAG = "alarm_audio";

/* Did THIS task enter ALARM power mode for the current ring? A ring
 * that respects a disabled alarm_override_schedule inside the night
 * window never sets it — the end path must not release a mode the
 * automaton owns. Sticky across escalation re-rings of the same
 * alarm; cleared on every end path. */
static bool s_set_mode;

/* End-of-ring mode release: only hand the mode back if we took it AND
 * the automaton is still in ALARM. If we never entered ALARM (night
 * window + override off) the automaton kept ticking on its own and may
 * since have left the night state by itself (day began mid-ring) —
 * releasing then would force a spurious ACTIVE transition on a mode we
 * never owned. */
static void alarm_release_mode(void)
{
    if (s_set_mode && power_modes_get() == CLOCK_MODE_ALARM) {
        power_modes_alarm_set(false);
    }
    s_set_mode = false;
}

static void alarm_task(void *arg)
{
    QueueHandle_t q = alarm_engine_event_queue();
    while (1) {
        clock_alarm_event_t ev;
        if (xQueueReceive(q, &ev, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        alarm_engine_ring_seen(&ev);
        switch (ev.kind) {
        case CLOCK_ALARM_RING: {
            /* Global user settings drive the executor — load the volume
             * cap and ramp period once per ring (nonblocking), then
             * apply the per-alarm override record if one is armed
             * (local UI; absent record = globals, unchanged path). */
            clock_settings_t s;
            clock_settings_load(&s);
            int vol = s.alarm_volume_max;
            int ramp = s.alarm_ramp_seconds;
            bool override = s.alarm_override_schedule;
            bool light = true;   /* plan: "full brightness leds" */
            bool sound = true;  /* plan: "5% volume" ramp */
            alarm_opts_t o;
            bool per_al = alarm_opts_load(ev.alarm.id, &o);
            if (per_al) {
                /* Range guards: a corrupt record must not push an
                 * out-of-range value into the ramp (audio_hw clamps
                 * anyway; this keeps the log line honest). */
                if (o.volume <= 100) {
                    vol = o.volume;
                }
                if (o.ramp_s <= 3600) {
                    ramp = o.ramp_s;
                }
                override = (o.flags & ALARM_OPT_OVERRIDE) != 0;
                light = (o.flags & ALARM_OPT_LIGHT) != 0;
                sound = (o.flags & ALARM_OPT_SOUND) != 0;
            }
            /* LIGHT ON: flash WS2812 white full brightness. */
            if (light) {
                sensor_hal_ws2812_flash(true);
            }
            /* SOUND ON: ramp 5% -> target over ramp seconds. */
            if (sound) {
                sensor_hal_alarm_ramp_start(vol, ramp);
            }
            /* Power side: alarm_override_schedule (default on) lets the
             * ring cross the automatic night/day boundary. With it off
             * and the ring starting inside the night window, do NOT
             * enter ALARM mode — the ring proceeds with sound+LED+banner
             * and the power automaton stays in its NIGHT state. */
            if (override || !power_modes_in_night_window()) {
                power_modes_alarm_set(true);
                s_set_mode = true;
            }
            ESP_LOGI(TAG, "RING %s (%s volume %d%%/%ds, %s)",
                     ev.alarm.id, per_al ? "per-alarm" : "global",
                     vol, ramp, s_set_mode ? "ALARM mode" : "night mode kept");
            break;
        }
        case CLOCK_ALARM_SILENCED:
        case CLOCK_ALARM_MISSED:
            sensor_hal_ws2812_flash(false);
            sensor_hal_alarm_ramp_stop();
            alarm_release_mode();
            ESP_LOGI(TAG, "alarm ended (%d) for %s", ev.kind, ev.alarm.id);
            break;
        case CLOCK_ALARM_SNOOZED:
            sensor_hal_ws2812_flash(false);
            sensor_hal_alarm_ramp_stop();
            /* Release ALARM only if we took it: the snooze re-ring
             * re-evaluates the mode at the shifted time. */
            alarm_release_mode();
            break;
        }
    }
}

esp_err_t audio_alarm_start(void)
{
    if (xTaskCreate(alarm_task, "alarm_audio", 4096, NULL, 9, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
