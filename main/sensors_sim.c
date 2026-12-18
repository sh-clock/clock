/*
 * sensors_sim.c — deterministic sensor simulation, selected by the ONE
 * compiler flag CONFIG_CLOCK_SENSOR_SIM (Kconfig "Clock configuration"
 * -> "Simulate all sensors").
 *
 * Design: the sim layer implements the same sensor_hal API as the real
 * drivers, so the entire app (power modes, alarm engine, UI, statusbar)
 * runs unmodified. Simulated feeds:
 *   - SCD30: CO2 420..1500 ppm slow drift, T 21-23C, RH 40-55%
 *   - LD6003: presence with scripted enter/leave schedule; HR 52-72bpm
 *     while present, 0 when away (not detectable)
 *   - LD2450: target walking in/out scripted around presence
 *   - VEML7700: lux day curve (night dark) + "light on" scenario
 *   - GPS: fix, 6-10 sats, uncertainty 1.5-4m, NMEA time string
 *   - PPS: 1 Hz simulated pulse (the pps_time module accepts a sim
 *     edge source instead of MCPWM)
 *   - SSD1306 statusbar + WS2812 + audio ramp: backed by the host-side
 *     emulator (see components/sim_hw) so we can visually verify.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_model.h"
#include "clock_app.h"
#include "sensor_hal.h"
#include "pps_time.h"
#include "sim_hw.h"
#include "power_modes.h"
#include "alarm_engine.h"

static const char *TAG = "sensorsim";

/* -------- scripted day (seconds into the sim) --------------------------
 * 0..30   nobody present, dark (night)          -> NIGHT_SLEEP expected
 * 30      light on + LD6003 presence            -> NIGHT_STANDBY expected
 * 120     light off + presence gone             -> NIGHT_SLEEP again
 * 200     day window (time jumps via settings) -> ACTIVE
 * 260     person leaves (LD2450 tracks exit)    -> DAY_IDLE expected
 * 320     person walks in                       -> ACTIVE
 * ------------------------------------------------------------ */

static bool sim_presence(void)
{
    int64_t t = esp_timer_get_time() / 1000000;
    if (t < 30) return false;
    if (t < 120) return true;      // light on at night, user awake
    if (t < 200) return false;
    if (t < 260) return true;      // day, present
    if (t < 320) return false;     // left the room
    return true;                    // walked back in
}

/* ALARM-exit script: while an alarm rings the scripted occupant stays
 * until 60 s into the alarm, then leaves (LD2450 -> "nobody in the
 * room"; the alarm engine ends the alarm via the exit-proof path), and
 * walks back in 40 s after the last alarm ended. This forces plausible
 * presence transitions so power_modes + alarm termination can be
 * exercised end-to-end on sim builds. */
static bool sim_alarm_absent(int64_t t)
{
    static int64_t ring_start = -1;
    static int64_t end_start = -1;
    if (alarm_is_active()) {
        if (ring_start < 0) {
            ring_start = t;
        }
        end_start = -1;
        return (t - ring_start) >= 60;
    }
    if (ring_start >= 0) {
        ring_start = -1;
        end_start = t;
    }
    if (end_start >= 0) {
        if (t - end_start < 40) {
            return true;
        }
        end_start = -1;
    }
    return false;
}

static bool sim_light_on(void)
{
    int64_t t = esp_timer_get_time() / 1000000;
    if (t < 30) return false;
    if (t < 120) return true;
    return true;    // daytime ambient
}

static void sim_scd30(clock_sensors_t *sn)
{
    int64_t t = esp_timer_get_time() / 1000000;
    sn->co2_ppm = 420.0f + 200.0f * sinf((float)t / 97.0f)
                + (sim_presence() ? 180.0f : 0.0f);
    sn->temperature_c = 21.5f + 1.2f * sinf((float)t / 311.0f);
    sn->humidity_pct = 47.0f + 5.0f * sinf((float)t / 173.0f);
    sn->co2_valid = true;
    sn->scd30_connected = true;
}

static void sim_radars(clock_sensors_t *sn)
{
    int64_t t = esp_timer_get_time() / 1000000;
    bool present = sim_presence() && !sim_alarm_absent(t);
    sn->presence = present;
    sn->hr_valid = present;
    sn->heart_rate_bpm = present ? (uint8_t)(62 + (t % 8)) : 0;
    sn->ld6003_connected = true;
    /* LD2450: same occupancy with a moving target position; "light
     * gate": presence needs 2 consecutive frames (implemented in the
     * driver) — sim just exposes the ground truth. */
    sn->ld2450_present = present;
    sn->ld2450_moving = present;    /* scripted occupant walks about */
    sn->ld2450_x_mm = (int16_t)(800 * cosf((float)t / 5.0f));
    sn->ld2450_y_mm = (int16_t)(600 * sinf((float)t / 7.0f));
    sn->ld2450_connected = true;
    /* ALARM mode powers the LD6003 down (brownout risk): it reports no
     * presence/HR then, leaving the LD2450 as the primary sensor. */
    if (power_modes_get() == CLOCK_MODE_ALARM) {
        sn->presence = false;
        sn->hr_valid = false;
        sn->heart_rate_bpm = 0;
    }
    /* Feed the exit-proof verdict (LD2450 is the primary presence sensor
     * during ALARM; the engine ends a ringing alarm after
     * CLOCK_ALARM_EXIT_ABSENCE_SECONDS of "nobody in the room").
     * Honest feed, same gate as app_main.c's sensor task: only a
     * powered, connected radar yields a verdict. */
    if (power_modes_ld2450_powered() && sn->ld2450_connected) {
        alarm_engine_set_presence(sn->ld2450_present);
    } else {
        alarm_engine_presence_unknown();
    }
}

static void sim_veml7700(clock_sensors_t *sn)
{
    /* day = bright (>= 300 lx), night dark unless "light on" */
    int64_t t = esp_timer_get_time() / 1000000;
    if (t < 200) {
        sn->lux = sim_light_on() ? 210.0f : 0.4f;   // night
    } else {
        sn->lux = 320.0f + 40.0f * sinf((float)t / 61.0f);
    }
    sn->lux_valid = true;
    sn->veml7700_connected = true;
}

static void sim_gps(clock_sensors_t *sn)
{
    int64_t t = esp_timer_get_time() / 1000000;
    sn->gps_fix = true;
    sn->gps_sats = (uint8_t)(6 + (t % 5));
    sn->gps_signal = sn->gps_sats >= 9 ? 4 : (sn->gps_sats >= 8 ? 3 :
                     (sn->gps_sats >= 7 ? 2 : 1));
    sn->gps_uncertainty = 150u + (uint32_t)(50.0f * fabsf(sinf((float)t / 13.0f)));
    sn->gps_connected = true;
}

/* -------- sensor_hal API (sim implementation) ------------------------ */

void sensor_hal_poll_all(void)
{
    clock_sensors_t sn = {};
    sim_scd30(&sn);
    sim_radars(&sn);
    sim_veml7700(&sn);
    sim_gps(&sn);
    clock_sensors_store(&sn);
}

void sensor_hal_ld2450_power(bool on)
{
    ESP_LOGI(TAG, "sim LD2450 power %d", on);
}

void sensor_hal_ld6003_power(bool on)
{
    static int s_last_en = -1;
    if (on != s_last_en) {
        s_last_en = on;
        ESP_LOGI(TAG, "sim LD6003 EN %d", on);
    }
}

void sensor_hal_screen_power(bool on)
{
    ESP_LOGI(TAG, "sim screen power %d", on);
    sim_hw_screen_power(on);
}

void sensor_hal_ws2812_power(bool on)
{
    sim_hw_ws2812_power(on);
}

esp_err_t sensor_hal_audio_init(void)
{
    return sim_hw_audio_init();
}

void sensor_hal_alarm_ramp_start(int target_pct, int ramp_seconds)
{
    sim_hw_audio_ramp_start(target_pct, ramp_seconds);
}

void sensor_hal_alarm_ramp_stop(void)
{
    sim_hw_audio_ramp_stop();
}

esp_err_t sensor_hal_ws2812_init(void)
{
    return sim_hw_ws2812_init();
}

void sensor_hal_ws2812_flash(bool on)
{
    sim_hw_ws2812_flash(on);
}

esp_err_t sensor_hal_ssd1306_init(void)
{
    return sim_hw_ssd1306_init();
}

void sensor_hal_ssd1306_statusbar(const clock_status_t *st, const clock_sensors_t *sn)
{
    sim_hw_ssd1306_statusbar(st, sn);
}

/* NIGHT_SLEEP display power (spec: OLED off while sleeping): no-op in
 * sim — the emulated panel has no power-down behaviour to model. */
void sensor_hal_ssd1306_off(void) {}
void sensor_hal_ssd1306_on(void) {}

bool sensor_hal_probe_i2c_devices(void)
{
    /* sim: everything connected */
    return true;
}

/* GPS NMEA pump: sim sets the epoch once (absolute, matching the
 * second pump's freerun), then edges only — the pump owns advancement
 * (single-writer rule; fixes the 2x clock bug). */
void sensor_hal_gps_task(void *arg)
{
    /* Boot at midnight LOCAL (2026-12-12 00:00 +08 = 2026-12-11
     * 16:00:00 UTC = 1796950800... compute: 2026-12-11 16:00 UTC =
     * 1796976000 - 8*3600 = 1796947200) so the scripted timeline
     * exercises the night window from boot. */
    time_t base = 1797004800;   // 2026-12-12 00:00 local (+08; 2026-12-11 16:00 UTC)
    int64_t now_us = esp_timer_get_time();
    time_t t = base + (time_t)(now_us / 1000000);
    clock_time_set_epoch(t, 8 * 3600);
    ESP_LOGI(TAG, "sim GPS: epoch set (%lld), 1Hz PPS started", (long long)t);
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        pps_sim_edge();
    }
}
