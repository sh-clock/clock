/*
 * pps_time.c — PPS discipline + time distribution.
 *
 * MCPWM captures the 1PPS edge on IO20 (GPS AN3126 1PPS out). NMEA
 * UART2 (IO45/46) sets the initial epoch. A software PI disciplines the
 * internal quartz between PPS edges: each second, second_pump_task
 * measures the edge phase and integrates the quartz rate estimate
 * s_drift_usps (Ki = 0.02, clamped ±200 us/s) and slews the virtual
 * second boundary toward the edge (Kp = 0.1, slew capped at ±5 ms/s —
 * it never steps; absolute steps come from NMEA via
 * clock_time_set_epoch). The UI tick is issued
 * CLOCK_1PPS_TICK_LEAD_MS before the true edge so the rendered second
 * lands on the real one.
 *
 * S50: the phase/rate fed to the PI is HARDWARE-LATCHED. The capture
 * ISR derives both from wrap-safe DELTAS of consecutive
 * edata->cap_value readings (the counter the MCPWM latches at the
 * edge itself), so ISR latency never enters the discipline; see the
 * measurement model above pps_cap_isr. esp_timer survives only as the
 * chain's one-time anchor and a coarse cross-check.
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

/* --- hardware-latched edge measurement (S50) ---------------------------
 * The wave-1 audit vs real GPSDO projects: the old ISR timestamped
 * each edge with esp_timer_get_time() at ISR ENTRY, so every phase
 * sample carried the ISR latency (µs .. ms under load) straight into
 * the PI. edata->cap_value is the one timestamp on this path with no
 * latency in it — the MCPWM latches the counter AT the edge.
 *
 * Measurement model (origin-free — only DELTAS are used, so the
 * capture counter's arbitrary origin cancels):
 *   delta_k    = (cap_k - cap_{k-1}) mod 2^32   [wrap-safe u32 sub;
 *                the 1 MHz counter wraps every ~71.6 min]
 *   edge_est_k = edge_est_{k-1} + delta_k      [esp_timer-space chain]
 * A valid PPS edge sits within ±PPS_CAP_TOL_US of a whole-second
 * multiple of the last VALID edge (GPS 1PPS jitter is ns..µs and the
 * quartz error is clamped at ±200 us/s, so genuine deltas are four
 * orders inside the window; anything else is EMI, a fix-search
 * squarwave, or a partial glitch). k up to PPS_CAP_MAX_GAP_S keeps
 * the measurement exact across short GPS dropouts.
 *
 * The phase the PI disciplines on is the FRACTIONAL part of the
 * accumulated delta chain: the pump wraps (edge_est - boundary) into
 * [-500 ms, +500 ms), and the whole-second parts cancel against the
 * chained boundary — so the discipline input is hardware-latched end
 * to end. esp_timer_get_time() at ISR entry survives ONLY as (a) the
 * chain's one-time anchor (first edge / re-anchor) and (b) a coarse
 * cross-check: if the reconstruction disagrees with wall time by more
 * than PPS_CAP_TRUST_US, the capture clock is distrusted and the edge
 * falls back to the legacy esp_timer timestamp. The trust bound also
 * disambiguates u32 wrap aliasing for gaps beyond 2^32 µs. */
#define PPS_CAP_TOL_US    50000LL   /* ±50 ms validity window around k s */
#define PPS_CAP_MAX_GAP_S 60        /* longest dropout still measured exactly */
#define PPS_CAP_GLITCH_US 500000LL  /* sub-half-second delta = glitch, keep frame */
#define PPS_CAP_TRUST_US  250000LL  /* wall-vs-chain cross-check bound (¼ wrap) */

/* ISR-private capture frame (single writer: the ISR). */
static uint32_t s_cap_prev;         /* cap_value of the last VALID edge */
static uint8_t  s_cap_have_prev;    /* 0 until the first valid edge */
static int64_t  s_edge_est_us;      /* edge time chain, esp_timer space */
static atomic_int_fast32_t s_cap_distrust;   /* re-anchor events (pump logs) */

static bool IRAM_ATTR pps_cap_isr(mcpwm_cap_channel_handle_t ch,
                                   const mcpwm_capture_event_data_t *edata,
                                   void *arg)
{
    (void)ch; (void)arg;
    const uint32_t cap = edata->cap_value;          /* latched AT the edge */
    const int64_t wall_us = esp_timer_get_time();   /* edge + ISR latency */

    if (s_cap_have_prev) {
        /* wrap-safe delta: plain u32 subtraction is mod 2^32; valid
         * gaps are < 60 s, far inside the 71.6 min wrap period. */
        const int64_t delta_us = (int64_t)(uint32_t)(cap - s_cap_prev);
        int gap_s = 0;
        for (int k = 1; k <= PPS_CAP_MAX_GAP_S; k++) {
            const int64_t center = (int64_t)k * 1000000LL;
            if (delta_us >= center - PPS_CAP_TOL_US &&
                delta_us <= center + PPS_CAP_TOL_US) {
                gap_s = k;
                break;
            }
        }
        if (gap_s == 0) {
            /* Not a whole-second multiple of the last VALID edge.
             * Sub-half-second deltas are mid-stream glitches: drop
             * this sample, KEEP the frame — the next real edge still
             * measures a whole second from the last valid one.
             * Anything longer is a dropout we cannot measure exactly
             * (or the anchor itself was a glitch, or the u32 counter
             * wrapped ambiguously): drop the frame; the next edge
             * re-anchors. */
            if (delta_us >= PPS_CAP_GLITCH_US) {
                s_cap_have_prev = 0;
            }
            return false;   /* rejected: no count, no phase update */
        }
        s_cap_prev = cap;
        s_edge_est_us += delta_us;   /* hardware-latched chain step */
        /* Coarse cross-check vs wall time: ISR latency plus cap/esp
         * clock skew stay orders below this bound in a sane system;
         * a breach means the deltas are wildly inconsistent with
         * esp_timer — distrust the capture clock and fall back to the
         * legacy ISR timestamp for this edge. */
        if (wall_us - s_edge_est_us > PPS_CAP_TRUST_US ||
            s_edge_est_us - wall_us > PPS_CAP_TRUST_US) {
            s_edge_est_us = wall_us;
            atomic_fetch_add(&s_cap_distrust, 1);
        }
    } else {
        /* First edge after boot / frame drop: anchor the chain's
         * origin coarsely (a one-time latency error; every later edge
         * is pure cap-delta math). */
        s_cap_have_prev = 1;
        s_cap_prev = cap;
        s_edge_est_us = wall_us;
    }
    /* Commit the edge: the pump pairs this with the boundary it just
     * crossed — (edge_est - boundary) mod 1 s is the fractional part
     * of the accumulated cap deltas, i.e. the hardware-latched phase. */
    atomic_store(&s_last_edge_us, s_edge_est_us);
    atomic_store(&s_last_offset_us, s_edge_est_us % 1000000LL);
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

        /* Surface capture-clock distrust events here (never from the
         * ISR): each one means an edge fell back to the legacy
         * esp_timer timestamp — worth a log line in the field. */
        static int32_t s_logged_distrust;
        int32_t distrust = (int32_t)atomic_load(&s_cap_distrust);
        if (distrust != s_logged_distrust) {
            s_logged_distrust = distrust;
            ESP_LOGW(TAG, "cap deltas vs esp_timer inconsistent: re-anchored (total %ld)",
                     (long)distrust);
        }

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

/* Test/diagnostics seam (same pattern as pps_sim_mark_edge below:
 * declared extern by the consumer, not in pps_time.h). Number of
 * capture-distrust events so far — edges whose cap-delta chain
 * disagreed with wall time by more than PPS_CAP_TRUST_US and fell
 * back to the legacy esp_timer ISR timestamp. The pump only LOGS
 * these; the S52 host test asserts the counter itself, because the
 * pump task never runs there. */
int32_t pps_cap_distrust_count(void)
{
    return (int32_t)atomic_load(&s_cap_distrust);
}

/* Sim-build hook: the fake GPS task calls this once per second; it
 * mirrors what the MCPWM ISR records on real hardware — except the
 * timestamp: sim edges are BORN in esp_timer space (the virtual clock
 * drives them), so there is no ISR latency to cancel and no cap-delta
 * chain to maintain. Invalidate any capture frame so a stray hardware
 * capture re-anchors instead of mixing frames. */
void pps_sim_mark_edge(void)
{
    s_cap_have_prev = 0;
    atomic_store(&s_pps_seen, 1);
    atomic_fetch_add(&s_pps_count, 1);
    atomic_store(&s_last_edge_us, esp_timer_get_time());
    atomic_store(&s_last_offset_us, esp_timer_get_time() % 1000000LL);
}
