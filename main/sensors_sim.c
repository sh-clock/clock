/*
 * sensors_sim.c — deterministic sensor simulation, selected by the ONE
 * compiler flag CONFIG_CLOCK_SENSOR_SIM (Kconfig "Clock configuration"
 * -> "Simulate all sensors").
 *
 * Design: the sim layer implements the same sensor_hal API as the real
 * drivers, so the entire app (power modes, alarm engine, UI, statusbar)
 * runs unmodified. Simulated feeds:
 *   - SCD30: CO2 310..1200 ppm (floor >= outdoor air), T 21-23C, RH 40-55%
 *   - LD6003: presence with scripted enter/leave schedule; HR 52-72bpm
 *     while present, 0 when away (not detectable)
 *   - LD2450: target walking in/out scripted around presence
 *   - VEML7700: lux day curve (night dark) + "light on" scenario
 *   - GPS: fix, 6-10 sats, uncertainty 2-10m (hdopx2.5 m, like hw), NMEA time string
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
#include "ld6003_frame.h"
#include "sensors_sim.h"
#include "pps_time.h"
#include "sim_hw.h"
#include "gt911.h"
#include "power_modes.h"
#include "alarm_engine.h"

static const char *TAG = "sensorsim";

/* -------- fault injection (audit 2c; harness-only API) --------------
 * Models the REAL drivers' failure paths so the honest disconnected UI
 * states are reachable in sim builds. Never called by the app; with no
 * fault injected the behavior is EXACTLY the previous happy path.
 * Per-fault observable semantics (see sensors_sim.h for the full
 * table): DISCONNECTED = probe fails from the first poll;
 * TIMEOUT/GARBAGE = the driver's watchdog window first (connected,
 * no valid data), then the same honest disconnect the real driver
 * reports (LD2450 5 polls, LD6003 3, GPS 60; scd30 keeps connected
 * with no data — its "data not ready" path; veml7700/gt911 have no
 * watchdog: every read errors). */
static sensors_sim_fault_t s_fault[SENSORS_SIM_SENSOR_COUNT];
static uint32_t s_fault_polls[SENSORS_SIM_SENSOR_COUNT];
static bool s_fault_logged[SENSORS_SIM_SENSOR_COUNT];

/* Watchdog windows in polls (the sensor task polls at ~1 Hz —
 * ld2450.c 5 s, ld6003.c 3 s, gps_nmea.c 60 s). */
static uint32_t fault_window(sensors_sim_sensor_t s)
{
    switch (s) {
    case SENSORS_SIM_LD2450: return 5;
    case SENSORS_SIM_LD6003: return 3;
    case SENSORS_SIM_GPS:    return 60;
    default:                 return 0;   /* i2c/touch: immediate */
    }
}

/* True once a TIMEOUT/GARBAGE fault's watchdog window has elapsed. */
static bool fault_fired(sensors_sim_sensor_t s)
{
    return s_fault[s] != SENSORS_SIM_FAULT_NONE &&
           s_fault_polls[s] >= fault_window(s);
}

void sensors_sim_inject_fault(sensors_sim_sensor_t sensor,
                               sensors_sim_fault_t fault)
{
    if ((int)sensor < 0 || sensor >= SENSORS_SIM_SENSOR_COUNT ||
        s_fault[sensor] == fault) {
        return;
    }
    s_fault[sensor] = fault;
    s_fault_polls[sensor] = 0;
    s_fault_logged[sensor] = false;
    static const char *names[] = { "ld2450", "scd30", "veml7700",
                                   "ld6003", "gps", "gt911" };
    static const char *kinds[] = { "none", "disconnected (probe fails)",
                                   "timeout (no data)",
                                   "garbage frames (CRC fails)" };
    ESP_LOGW(TAG, "sim fault: %s -> %s", names[sensor], kinds[fault]);
    if (sensor == SENSORS_SIM_GT911 && fault != SENSORS_SIM_FAULT_NONE) {
        /* gt911_touch.c on i2c errors releases the sample (LVGL sees
         * RELEASED) — inject the same released sample. */
        gt911_sample_t rel = { 0, 0, false, 0 };
        gt911_inject_sample(&rel);
    }
}

sensors_sim_fault_t sensors_sim_fault_of(sensors_sim_sensor_t sensor)
{
    if ((int)sensor < 0 || sensor >= SENSORS_SIM_SENSOR_COUNT) {
        return SENSORS_SIM_FAULT_NONE;
    }
    return s_fault[sensor];
}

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
    switch (s_fault[SENSORS_SIM_SCD30]) {
    case SENSORS_SIM_FAULT_DISCONNECTED:
        /* scd30.c !s_ok / bus error: honest disconnect, no data */
        sn->scd30_connected = false;
        sn->co2_valid = false;
        return;
    case SENSORS_SIM_FAULT_TIMEOUT:
        /* scd30.c "connected, data not ready yet" (rd[1]&1 == 0) */
        sn->scd30_connected = true;
        sn->co2_valid = false;
        return;
    case SENSORS_SIM_FAULT_GARBAGE:
        /* scd30.c CRC mismatch: LOGW + early return — connected keeps
         * its value, no valid data this poll */
        sn->scd30_connected = true;
        sn->co2_valid = false;
        return;
    default:
        break;
    }
    /* keep the floor at/above outdoor air (~410 ppm — an SCD30 cannot
     * read below it) and reach ~1200+ with presence so elevated-CO2
     * UI paths get coverage */
    sn->co2_ppm = 430.0f + 120.0f * sinf((float)t / 97.0f)
                + (sim_presence() ? 650.0f : 0.0f);
    sn->temperature_c = 21.5f + 1.2f * sinf((float)t / 311.0f);
    sn->humidity_pct = 47.0f + 5.0f * sinf((float)t / 173.0f);
    sn->co2_valid = true;
    sn->scd30_connected = true;
}

static void sim_radars(clock_sensors_t *sn)
{
    int64_t t = esp_timer_get_time() / 1000000;
    bool present = sim_presence() && !sim_alarm_absent(t);

    /* LD2450 fault modeling (ld2450.c: no valid frame for 5 s =>
     * disconnected + no presence verdict; during the window frames
     * are dropped so present=false, position frozen). */
    if (s_fault[SENSORS_SIM_LD2450] == SENSORS_SIM_FAULT_DISCONNECTED ||
        fault_fired(SENSORS_SIM_LD2450)) {
        sn->ld2450_present = false;
        sn->ld2450_moving = false;
        sn->ld2450_connected = false;
    } else if (s_fault[SENSORS_SIM_LD2450] != SENSORS_SIM_FAULT_NONE) {
        sn->ld2450_present = false;
        sn->ld2450_moving = false;
        sn->ld2450_connected = true;
    } else {
        sn->ld2450_present = present;
        sn->ld2450_moving = present;
        sn->ld2450_x_mm = (int16_t)(800 * cosf((float)t / 5.0f));
        sn->ld2450_y_mm = (int16_t)(600 * sinf((float)t / 7.0f));
        sn->ld2450_connected = true;
    }

    /* LD6003 fault modeling (ld6003.c: 3 s silent gap => disconnected,
     * no fake presence/HR; breath/distance are 0 whenever presence is
     * not reported — same semantics as the real driver's vital frame
     * handling). */
    if (s_fault[SENSORS_SIM_LD6003] == SENSORS_SIM_FAULT_DISCONNECTED ||
        fault_fired(SENSORS_SIM_LD6003)) {
        sn->ld6003_connected = false;
        sn->presence = false;
        sn->hr_valid = false;
        sn->heart_rate_bpm = 0;
        sn->breath_rpm = 0;
        sn->ld6003_dist_cm = 0;
    } else if (s_fault[SENSORS_SIM_LD6003] != SENSORS_SIM_FAULT_NONE) {
        /* watchdog window: link up but no parseable frame */
        sn->ld6003_connected = true;
        sn->presence = false;
        sn->hr_valid = false;
        sn->heart_rate_bpm = 0;
        sn->breath_rpm = 0;
        sn->ld6003_dist_cm = 0;
    } else {
        /* Route the values through the SAME codec the hw driver uses
         * (ld6003_frame.c): build a vital frame, feed it byte-by-byte,
         * publish the parsed result — the sim then can never drift
         * from the hw decode semantics. */
        static const uint8_t dev_id[6] = {0xB8, 0x5B, 0x07, 0x40, 0x07, 0x78};
        uint8_t buf[LD6003_FRAME_MAX];
        size_t n = ld6003_build_vital_frame(buf, sizeof(buf), dev_id,
                                            present ? (uint8_t)(62 + (t % 8)) : 0,
                                            present ? (uint8_t)(12 + (t % 7)) : 0,
                                            present, present ? (uint16_t)(60 + (t % 91)) : 0);
        ld6003_rx_t rx = {0};
        ld6003_vital_t v;
        bool ok = false;
        for (size_t i = 0; i < n; i++) {
            if (ld6003_feed_byte(&rx, buf[i], &v)) {
                ok = true;
                break;
            }
        }
        sn->ld6003_connected = true;
        sn->presence = ok ? v.present : present;
        sn->hr_valid = ok ? (v.present && v.hr_bpm > 0) : present;
        sn->heart_rate_bpm = ok ? v.hr_bpm : (present ? (uint8_t)(62 + (t % 8)) : 0);
        /* plausible vitals while present: breath 10-18 rpm, distance
         * 600-1500 mm (payload carries cm) — 0 when absent, like hw */
        sn->breath_rpm = ok ? v.breath_rpm : (present ? (uint8_t)(12 + (t % 7)) : 0);
        sn->ld6003_dist_cm = ok ? v.dist_cm : (present ? (uint16_t)(60 + (t % 91)) : 0);
    }

    /* ALARM mode powers the LD6003 down (brownout risk): it reports no
     * presence/HR then, leaving the LD2450 as the primary sensor. */
    if (power_modes_get() == CLOCK_MODE_ALARM && s_fault[SENSORS_SIM_LD6003] == SENSORS_SIM_FAULT_NONE) {
        sn->presence = false;
        sn->hr_valid = false;
        sn->heart_rate_bpm = 0;
        sn->breath_rpm = 0;
        sn->ld6003_dist_cm = 0;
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
    if (s_fault[SENSORS_SIM_VEML7700] != SENSORS_SIM_FAULT_NONE) {
        /* veml7700.c: ANY read error (garbage included — the chip has
         * no CRC layer) = disconnected, no data. */
        sn->veml7700_connected = false;
        sn->lux_valid = false;
        return;
    }
    if (t < 200) {
        sn->lux = sim_light_on() ? 210.0f : 0.4f;   // night
    } else if (t < 240) {
        /* S41: exercise the >1000lx AN84323 correction path (sim max
         * was ~360lx — the quartic branch was never covered). */
        sn->lux = 1200.0f + 300.0f * sinf((float)t / 5.0f);
    } else {
        sn->lux = 320.0f + 40.0f * sinf((float)t / 61.0f);
    }
    sn->lux_valid = true;
    sn->veml7700_connected = true;
}

static void sim_gps(clock_sensors_t *sn)
{
    int64_t t = esp_timer_get_time() / 1000000;
    if (s_fault[SENSORS_SIM_GPS] == SENSORS_SIM_FAULT_DISCONNECTED ||
        fault_fired(SENSORS_SIM_GPS)) {
        /* gps_nmea.c 60 s watchdog: drop fix/signal/connected; sats
         * and uncertainty pass through STALE (untouched); the epoch
         * is NOT touched (PPS still valid). */
        sn->gps_connected = false;
        sn->gps_fix = false;
        sn->gps_signal = 0;
        return;
    }
    if (s_fault[SENSORS_SIM_GPS] != SENSORS_SIM_FAULT_NONE) {
        return;   /* inside the watchdog window: last state stands */
    }
    sn->gps_fix = true;
    sn->gps_sats = (uint8_t)(6 + (t % 5));
    sn->gps_signal = sn->gps_sats >= 9 ? 4 : (sn->gps_sats >= 8 ? 3 :
                     (sn->gps_sats >= 7 ? 2 : 1));
    /* hdop×2.5 m scale like the hw GGA path (gps_nmea.c): 2-10 m */
    sn->gps_uncertainty = 2u + (uint32_t)(8.0f * fabsf(sinf((float)t / 13.0f)));
    sn->gps_connected = true;
}

/* -------- hard alarm toggle (S34) ---------------------------------------
 * Sim of the SPST on SENSOR_HAL_ALARM_SW: default ON so plain builds
 * behave exactly like before; the harness flips it via the setter.
 * ONE state for ONE physical switch — the old second static
 * (s_alarm_switch_on, default OFF) was a split-brain: the suppress
 * check read "ON" while the periodic re-fire read "OFF" in the same
 * build. Single API: sensor_hal_alarm_switch(). */
static bool s_alarm_sw = true;

bool sensor_hal_alarm_switch(void)
{
    return s_alarm_sw;
}

bool sensor_hal_alarm_switch_on(void)
{
    return s_alarm_sw;
}

void sensor_sim_alarm_switch_set(bool on)
{
    s_alarm_sw = on;
}

void sensor_hal_sim_alarm_switch_set(bool on)
{
    if (on != s_alarm_sw) {
        s_alarm_sw = on;
        ESP_LOGI(TAG, "sim hard alarm switch %s",
                 on ? "ON (closed)" : "OFF (open)");
    }
}

void sensor_hal_poll_all(void)
{
    clock_sensors_t sn = {};
    sim_scd30(&sn);
    sim_radars(&sn);
    sim_veml7700(&sn);
    sim_gps(&sn);
    clock_sensors_store(&sn);
    /* advance the per-sensor fault clocks (the sensor task polls at
     * ~1 Hz — the watchdog windows count polls) */
    for (int s = 0; s < SENSORS_SIM_SENSOR_COUNT; s++) {
        if (s_fault[s] != SENSORS_SIM_FAULT_NONE &&
            !fault_fired((sensors_sim_sensor_t)s) &&
            ++s_fault_polls[s] >= fault_window((sensors_sim_sensor_t)s) &&
            fault_window((sensors_sim_sensor_t)s) > 0 && !s_fault_logged[s]) {
            s_fault_logged[s] = true;
            static const char *names[] = { "ld2450", "scd30", "veml7700",
                                           "ld6003", "gps", "gt911" };
            ESP_LOGW(TAG, "sim %s silent %u s — disconnected (watchdog)",
                     names[s], fault_window((sensors_sim_sensor_t)s));
        }
    }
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
    /* sim: everything connected — unless a harness fault models an
     * absent chip (scd30/veml7700/gt911 are the I2C devices). */
    return s_fault[SENSORS_SIM_SCD30] != SENSORS_SIM_FAULT_DISCONNECTED &&
           s_fault[SENSORS_SIM_VEML7700] != SENSORS_SIM_FAULT_DISCONNECTED &&
           s_fault[SENSORS_SIM_GT911] != SENSORS_SIM_FAULT_DISCONNECTED;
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

/* ---- INMP441 wake-word sim queue (S54: p4q link fix) ----------------
 * Real-IDF sim builds (sdkconfig.p4q / CONFIG_CLOCK_SENSOR_SIM=y) have
 * no host stress fake to define these: inmp441.c's sim branch calls
 * inmp441_sim_pull() and the UI/CLI side calls
 * sensor_sim_wake_word_inject(). Ported verbatim from the host fake
 * (scripts/stress_s20/stress_model_fake.c) — one injection = one
 * utterance + trailing silence (the inter-word gap is what flushes
 * the live buffer between words, exactly like a continuous mic). */
#include "inmp441.h"
#include "wake_word.h"
static int16_t s_inj[16000 + 8192];
static int s_inj_len, s_inj_pos;
void sensor_sim_wake_word_inject(ww_word_t word)
{
    s_inj_len = ww_sim_word_audio(word, s_inj,
                                  (int)(sizeof(s_inj) / sizeof(s_inj[0])));
    for (int i = s_inj_len; i < (int)(sizeof(s_inj) / sizeof(s_inj[0])); i++) {
        s_inj[i] = 0;   /* trailing silence */
    }
    s_inj_len = (int)(sizeof(s_inj) / sizeof(s_inj[0]));
    s_inj_pos = 0;
}
int inmp441_sim_pull(int16_t *out, int cap)
{
    int n = 0;
    while (n < cap && s_inj_pos < s_inj_len) {
        out[n++] = s_inj[s_inj_pos++];
    }
    return n;
}
