/*
 * pps_time.c — PPS discipline + time distribution.
 *
 * MCPWM captures the 1PPS edge on IO20 (GPS AN3126 1PPS out). NMEA
 * UART2 (IO45/46) sets the initial epoch. A software PI disciplines the
 * internal quartz between PPS edges: each second, second_pump_task
 * measures the edge phase in esp_timer space, integrates the quartz
 * rate estimate s_drift_usps (Ki = 0.02, clamped ±200 us/s) and slews
 * the virtual second boundary toward the edge (Kp = 0.1, slew capped
 * at ±5 ms/s — it never steps; absolute steps come from NMEA via
 * clock_time_set_epoch). The UI tick is issued
 * CLOCK_1PPS_TICK_LEAD_MS before the true edge so the rendered second
 * lands on the real one.
 *
 * This file is the P4-side authority. In sim builds, the same code
 * runs against a simulated PPS (esp_timer based) — see sensors_sim.c.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdatomic.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/mcpwm_cap.h>
#include <driver/gpio.h>
#include <esp_rom_sys.h>

#include "pps_time.h"
#include "clock_app.h"
#include "sensor_hal.h"

static const char *TAG = "pps";

/* Virtual clock: epoch_seconds kept in atomics; microphase from
 * esp_timer. PPS edges correct it. */
static atomic_uint_fast32_t s_epoch;
static atomic_int_fast32_t s_tz_offset_s = 8 * 3600;   // home TZ; set from settings
static atomic_int s_pps_seen;
static atomic_int_fast64_t s_last_offset_us;
static atomic_uint_fast32_t s_pps_count;
static atomic_int_fast64_t s_last_edge_us;   // esp_timer ts of last edge

/* Drift estimate (us per second), PI-integrated by second_pump_task.
 * Positive = local quartz gains on GPS. Plain float: single writer (the
 * pump task) and aligned 32-bit reads are atomic on the target. */
static float s_drift_usps = 0.0f;

/* Boundary re-phase on epoch set (clock_time_set_epoch): the pump's
 * chained boundary is anchored to the epoch write, not to the stale
 * phase. seq is bumped on every set; the pump adopts the reset once. */
static atomic_int_fast32_t s_boundary_seq = 0;
static atomic_int_fast64_t s_boundary_reset_us;

/* Subscribers waiting for the next second tick. */
static TaskHandle_t s_tick_waiters[8];

time_t clock_time_epoch(void)
{
    return (time_t)atomic_load(&s_epoch);
}

int32_t clock_time_tz_offset(void)
{
    return (int32_t)atomic_load(&s_tz_offset_s);
}

uint8_t clock_time_gps_signal(void)
{
    clock_sensors_t sn;
    clock_sensors_load(&sn);
    return sn.gps_signal;
}

uint32_t clock_time_gps_uncertainty(void)
{
    clock_sensors_t sn;
    clock_sensors_load(&sn);
    return sn.gps_uncertainty;
}

uint32_t pps_count(void)
{
    return (uint32_t)atomic_load(&s_pps_count);
}

int64_t pps_last_offset_us(void)
{
    return atomic_load(&s_last_offset_us);
}

int64_t pps_drift_usps(void)
{
    /* PI integrator (quartz rate estimate, us per second); written only
     * by second_pump_task, read here — aligned 32-bit float read. */
    return (int64_t)s_drift_usps;
}

/* --- MCPWM capture of 1PPS on IO20 ------------------------------------ */

static mcpwm_cap_timer_handle_t s_cap_timer;
static mcpwm_cap_channel_handle_t s_cap_chan;
static volatile uint32_t s_cap_count;

/* 1 MHz resolution => cap_value counts == microseconds directly. */
#define PPS_CAP_RESOLUTION_HZ 1000000

static bool IRAM_ATTR pps_cap_isr(mcpwm_cap_channel_handle_t ch,
                                   const mcpwm_capture_event_data_t *edata,
                                   void *arg)
{
    /* cap_value ticks at 1MHz == us; keep the last phase offset for the
     * drift estimator. The discipline itself runs on the esp_timer
     * timestamp of the edge (cap_value's timer origin is unrelated to
     * esp_timer, so phase is measured in esp_timer space). */
    atomic_store(&s_last_edge_us, esp_timer_get_time());
    /* esp_timer phase of the edge. The capture counter's origin is
     * unrelated to esp_timer, so the old cap_value % 1e6 was a value
     * in a meaningless time frame (nothing consumed it; keep the
     * statusbar accessor honest). */
    atomic_store(&s_last_offset_us, esp_timer_get_time() % 1000000LL);
    atomic_fetch_add(&s_pps_count, 1);
    atomic_store(&s_pps_seen, 1);
    return false;   // no wake from ISR; the pump polls
}

static void pps_capture_start(void)
{
    const mcpwm_capture_timer_config_t tcfg = {
        .group_id = 0,
        .clk_src = MCPWM_CAPTURE_CLK_SRC_DEFAULT,
        .resolution_hz = PPS_CAP_RESOLUTION_HZ,
    };
    ESP_ERROR_CHECK(mcpwm_new_capture_timer(&tcfg, &s_cap_timer));

    const mcpwm_capture_channel_config_t ccfg = {
        .gpio_num = SENSOR_HAL_PPS_GPIO,
        .prescale = 1,
        .flags = { .pos_edge = true, .neg_edge = false,
                   .invert_cap_signal = false },
    };
    /* The MCPWM capture API (v6.1.1 header) carries no pull config;
     * the pin's pull belongs to the GPIO layer. PPS idles LOW, pulses
     * HIGH: a pull-down keeps the input defined when the GPS is
     * unplugged — a floating pin feeds phantom edges into the PI and
     * fakes 'D' status. */
    gpio_config_t pps_io = {
        .pin_bit_mask = 1ULL << SENSOR_HAL_PPS_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
    };
    gpio_config(&pps_io);
    ESP_ERROR_CHECK(mcpwm_new_capture_channel(s_cap_timer, &ccfg, &s_cap_chan));

    const mcpwm_capture_event_callbacks_t cbs = { .on_cap = pps_cap_isr };
    ESP_ERROR_CHECK(mcpwm_capture_channel_register_event_callbacks(s_cap_chan, &cbs, NULL));
    ESP_ERROR_CHECK(mcpwm_capture_channel_enable(s_cap_chan));
    ESP_ERROR_CHECK(mcpwm_capture_timer_enable(s_cap_timer));
    ESP_ERROR_CHECK(mcpwm_capture_timer_start(s_cap_timer));
}

/* --- second-tick pump ---------------------------------------------------
 * Wakes all waiters at (top of second - lead). The virtual second
 * boundary is chained (previous boundary + 1 s) and PPS-disciplined:
 * each boundary the PI compares the last edge against the boundary it
 * should coincide with, integrates the rate estimate s_drift_usps
 * (Ki = 0.02, clamped to ±200 us/s) and slews the NEXT boundary toward
 * the edge (Kp = 0.1 + integrator, slewing at most ±5 ms/s — never a
 * step; absolute steps go through clock_time_set_epoch). Between edges
 * we freerun on esp_timer with the drift estimate; with no PPS for
 * 10 s the estimate decays (x0.99 / s) and the clock freeruns.
 * ---------------------------------------------------------------------- */

static void second_pump_task(void *arg)
{
    int64_t prev_boundary_us = (esp_timer_get_time() / 1000000LL) * 1000000LL;
    uint32_t prev_count = (uint32_t)atomic_load(&s_pps_count);
    int holdover_s = 0;   // consecutive seconds without a PPS edge

    while (1) {
        int64_t now_us = esp_timer_get_time();
        int64_t next_boundary_us = prev_boundary_us + 1000000LL;

        /* Epoch was set (first fix / resync): adopt the re-phased
         * boundary exactly once — step, not slew (absolute steps are
         * set_epoch's job; the PI keeps refining phase afterwards). */
        static uint_fast32_t s_adopted_seq;
        uint_fast32_t seq = (uint_fast32_t)atomic_load(&s_boundary_seq);
        if (seq != s_adopted_seq) {
            s_adopted_seq = seq;
            int64_t reset = atomic_load(&s_boundary_reset_us);
            if (reset > now_us) {
                next_boundary_us = reset;
                prev_boundary_us = reset - 1000000LL;
            }
        }

        /* --- PPS discipline (PI, once per boundary) ------------------- */
        uint32_t cnt = (uint32_t)atomic_load(&s_pps_count);
        if (cnt != prev_count) {
            /* New edge, paired with the boundary just crossed. Phase
             * error of the edge vs that boundary wrapped into
             * [-500 ms, +500 ms): err > 0 = edge after boundary = our
             * clock runs fast, so the next boundary moves later. */
            int64_t edge_us = atomic_load(&s_last_edge_us);
            int64_t err_us = (edge_us - prev_boundary_us) % 1000000LL;
            if (err_us < 0) {
                err_us += 1000000LL;
            }
            if (err_us >= 500000LL) {
                err_us -= 1000000LL;   /* [-500 ms, +500 ms) */
            }
            s_drift_usps += 0.02f * (float)err_us;   /* Ki: integrate */
            if (s_drift_usps > 200.0f) {
                s_drift_usps = 200.0f;   /* quartz plausibility */
            } else if (s_drift_usps < -200.0f) {
                s_drift_usps = -200.0f;
            }
            int64_t slew_us = (int64_t)(0.1f * (float)err_us)   /* Kp */
                            + (int64_t)s_drift_usps;
            if (slew_us > 5000LL) {
                slew_us = 5000LL;   /* slew only, never step */
            } else if (slew_us < -5000LL) {
                slew_us = -5000LL;
            }
            next_boundary_us += slew_us;
            holdover_s = 0;
        } else {
            /* No edge this second: holdover on the standing rate
             * estimate; after 10 s, decay it toward freerun. */
            if (++holdover_s > 10) {
                s_drift_usps *= 0.99f;
            }
            next_boundary_us += (int64_t)s_drift_usps;
        }
        prev_count = cnt;
        prev_boundary_us = next_boundary_us;

        int64_t lead_us = (int64_t)CONFIG_CLOCK_1PPS_TICK_LEAD_MS * 1000LL;
        int64_t wait_us = next_boundary_us - lead_us - now_us;
        if (wait_us > 2500) {
            /* sleep all but the last 2 ms; spin only that */
            vTaskDelay(pdMS_TO_TICKS((wait_us - 2000) / 1000));
        }
        while (esp_timer_get_time() < next_boundary_us - lead_us) {
            if ((next_boundary_us - lead_us - esp_timer_get_time()) > 2500) {
                vTaskDelay(1);   /* 1 tick sleep, not a hard spin */
            }
        }
        /* one epoch tick per completed second; large absolute steps
         * (first GPS fix / resync) arrive via clock_time_set_epoch */
        atomic_fetch_add(&s_epoch, 1);
        for (int i = 0; i < 8; i++) {
            if (s_tick_waiters[i]) {
                xTaskNotifyGive(s_tick_waiters[i]);
            }
        }
    }
}

void clock_time_wait_second(void)
{
    /* Slot registration is per-caller: keyed by the current task. */
    TaskHandle_t me = xTaskGetCurrentTaskHandle();
    int slot = -1;
    for (int i = 0; i < 8; i++) {
        if (s_tick_waiters[i] == me) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        /* claim a free slot under the port mux (multi-task safe) */
        static portMUX_TYPE s_reg_mux = portMUX_INITIALIZER_UNLOCKED;
        portENTER_CRITICAL(&s_reg_mux);
        for (int i = 0; i < 8; i++) {
            if (s_tick_waiters[i] == NULL) {
                s_tick_waiters[i] = me;
                slot = i;
                break;
            }
        }
        portEXIT_CRITICAL(&s_reg_mux);
    }
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1500));
}

void clock_time_set_epoch(time_t t, int32_t tz_off)
{
    atomic_store(&s_epoch, (uint_fast32_t)t);
    if (tz_off) {
        atomic_store(&s_tz_offset_s, tz_off);
    }
    /* Re-align the virtual second boundary to the esp_timer phase of
     * the just-set epoch: NMEA arrives mid-second (up to several
     * hundred ms late — gpsd), so without this the boundary phase is
     * off by up to ±500 ms and the tick would flip the second at the
     * wrong instant until the PI slews it out at 5 ms/s (~100 s).
     * Step the boundary, keep the rate; the PPS PI re-fine-tunes. */
    {
        int64_t now_us = esp_timer_get_time();
        s_boundary_reset_us = (now_us / 1000000LL + 1) * 1000000LL;
        atomic_store(&s_boundary_seq, atomic_load(&s_boundary_seq) + 1);
    }
    ESP_LOGI(TAG, "epoch set: %lld tz %d", (long long)t, tz_off);
}

esp_err_t pps_time_init(void)
{
    /* Initial epoch: 0 (1970) until GPS NMEA or the C61 TIME frame
     * supplies the real value. UI shows unsynced state. */
    atomic_store(&s_epoch, 0);
    pps_capture_start();
    if (xTaskCreate(second_pump_task, "secpump", 3072, NULL, 12, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "pps time initialised (capture on IO%d)", SENSOR_HAL_PPS_GPIO);
    return ESP_OK;
}

/* Sim-build hook: the fake GPS task calls this once per second; it
 * mirrors what the MCPWM ISR records on real hardware. */
void pps_sim_mark_edge(void)
{
    atomic_store(&s_pps_seen, 1);
    atomic_fetch_add(&s_pps_count, 1);
    atomic_store(&s_last_edge_us, esp_timer_get_time());
    atomic_store(&s_last_offset_us, esp_timer_get_time() % 1000000LL);
}
