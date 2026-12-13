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

typedef struct {
    bool light_on;
    bool sound_on;
} alarm_opts_t;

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
        case CLOCK_ALARM_RING:
            power_modes_alarm_set(true);
            /* LIGHT ON: flash WS2812 white full brightness. */
            sensor_hal_ws2812_flash(true);
            /* SOUND ON: the user settings drive the executor — load the
             * volume cap and ramp period once per ring (nonblocking). */
            clock_settings_t s;
            clock_settings_load(&s);
            sensor_hal_alarm_ramp_start(s.alarm_volume_max,
                                        s.alarm_ramp_seconds);
            ESP_LOGI(TAG, "RING %s (light+sound ramp %d%%/%ds)",
                     ev.alarm.id, s.alarm_volume_max, s.alarm_ramp_seconds);
            break;
        case CLOCK_ALARM_SILENCED:
        case CLOCK_ALARM_MISSED:
            sensor_hal_ws2812_flash(false);
            sensor_hal_alarm_ramp_stop();
            power_modes_alarm_set(false);
            ESP_LOGI(TAG, "alarm ended (%d) for %s", ev.kind, ev.alarm.id);
            break;
        case CLOCK_ALARM_SNOOZED:
            sensor_hal_ws2812_flash(false);
            sensor_hal_alarm_ramp_stop();
            /* keep mode ACTIVE: snooze re-rings at the shifted time. */
            power_modes_alarm_set(false);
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
