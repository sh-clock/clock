/*
 * pps_cap_test.c — S50: host test of the hardware-latched PPS capture
 * path (the wave-5 cap_value-delta measurement).
 *
 * Unlike pps_pi_test.c (pure extracted math), this compiles the REAL
 * main/pps_time.c against the stress_s20 fake_idf — including the new
 * MCPWM capture shim (fake_idf/driver/mcpwm_cap.h + _host.c) — and
 * drives the REAL pps_cap_isr through it: the test owns esp_timer
 * (so it can inject arbitrary ISR latencies) and fires synthetic
 * cap_value sequences (nominal 1 Hz, u32 counter wrap mid-stream,
 * 200 ms glitch pulses, EMI bursts, k-second dropouts, a capture
 * clock inconsistent with wall time, and a >71.6 min gap whose u32
 * wrap aliases into a valid k-window). Asserted through the public
 * accessors: pps_count() and pps_last_offset_us() (the edge phase in
 * esp_timer space — exactly the quantity the PI disciplines on, via
 * the pump's (edge - boundary) mod 1 s).
 *
 * The point of the change under test: the phase output must track the
 * HARDWARE-latched edge and not move when ISR latency varies.
 *
 * Run:  gcc -std=gnu11 -O2 -Wall \
 *         -I scripts/stress_s20/fake_idf -I main/include \
 *         scripts/stress_s20/pps_cap_test.c main/pps_time.c \
 *         scripts/stress_s20/fake_idf/driver/mcpwm_cap_host.c \
 *         -lm -o /tmp/pps_cap && /tmp/pps_cap
 * (same standalone pattern as pps_pi_test.c / gps_nmea_test.c.)
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "pps_time.h"
#include "clock_app.h"
#include "sensor_hal.h"
#include "driver/mcpwm_cap.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* ---- host bodies for the fake_idf surface pps_time.c needs -------- */

static int64_t g_wall_us;   /* the test OWNS esp_timer (latency injection) */

int64_t esp_timer_get_time(void) { return g_wall_us; }

void stress_log_capture(char level, const char *tag, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("%c %s: ", level, tag);
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

void clock_sensors_load(clock_sensors_t *out) { memset(out, 0, sizeof(*out)); }

/* task registry: recorded, never run (the pump is not under test here
 * — pps_pi_test.c pins its math; this test pins the ISR's inputs). */
static TaskFunction_t g_task_fn[8];
static const char *g_task_name[8];
static int g_task_n;

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name,
                       uint32_t stack_words, void *arg,
                       UBaseType_t prio, TaskHandle_t *out)
{
    (void)arg; (void)stack_words; (void)prio;
    if (g_task_n >= 8) { return pdFAIL; }
    g_task_fn[g_task_n] = fn;
    g_task_name[g_task_n] = name;
    g_task_n++;
    if (out) { *out = (TaskHandle_t)(intptr_t)(0x100 + g_task_n); }
    return pdPASS;
}

void vTaskDelay(TickType_t t) { (void)t; }
void xTaskNotifyGive(TaskHandle_t t) { (void)t; }
uint32_t ulTaskNotifyTake(BaseType_t c, TickType_t t) { (void)c; (void)t; return 1; }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (TaskHandle_t)1; }

/* ---- edge driving --------------------------------------------------- */

/* One capture edge: the hardware latches the counter advanced by
 * cap_delta_us (the test's true inter-edge time), while the ISR reads
 * esp_timer at (true_edge_us + latency_us) — latency models ISR entry
 * delay. The entire S50 claim: the measured phase must follow
 * true_edge_us, never latency_us. */
static void fire_edge(int64_t true_edge_us, int64_t latency_us,
                      int64_t cap_delta_us)
{
    g_wall_us = true_edge_us + latency_us;
    fake_mcpwm_advance_us(cap_delta_us);
    fake_mcpwm_fire_edge();
}

/* End the current capture frame WITHOUT counting an edge: a delta far
 * beyond PPS_CAP_MAX_GAP_S is rejected and drops the frame, so every
 * case below starts from a fresh anchor. */
static void case_break(void)
{
    g_wall_us += 100000000LL;
    fake_mcpwm_advance_us(100000000LL);   /* 100 s: no k<=60 window */
    fake_mcpwm_fire_edge();
}

/* ---- checks ---------------------------------------------------------- */

static int failed = 0, passed = 0;

#define CHECK(name, cond) do { \
    if (!(cond)) { printf("FAIL %s\n", name); failed++; } \
    else { printf("PASS %s\n", name); } passed++; \
} while (0)

static uint32_t cnt;   /* running pps_count() expectation */

int main(void)
{
    fake_mcpwm_reset();
    g_wall_us = 5000000LL;
    CHECK("init-ok", pps_time_init() == ESP_OK);

    /* --- capture configuration pinned (wave-1 audit shape) -------- */
    CHECK("cfg-resolution-1mhz", fake_mcpwm_resolution_hz() == 1000000);
    CHECK("cfg-prescale-1", fake_mcpwm_prescale() == 1);
    CHECK("cfg-pos-edge", fake_mcpwm_pos_edge() && !fake_mcpwm_neg_edge());
    CHECK("cfg-gpio-20", fake_mcpwm_gpio() == SENSOR_HAL_PPS_GPIO);
    CHECK("cfg-pulldown-enabled", fake_gpio_pulldown(SENSOR_HAL_PPS_GPIO) == 2);
    {
        int pump = 0;
        for (int i = 0; i < g_task_n; i++) {
            if (strcmp(g_task_name[i], "secpump") == 0) { pump = 1; }
        }
        CHECK("cfg-secpump-task-spawned", pump);
    }
    cnt = 0;

    /* --- case 1: nominal 1 Hz, ISR latency 0..60 ms — the phase
     * must NOT move (the whole point of S50). True edges land on
     * whole esp_timer seconds; the cap origin is arbitrary. -------- */
    {
        const int64_t T0 = 10000000LL;          /* phase 0 */
        const int64_t lat[] = { 350, 12000, 45000, 250, 8000, 30000, 60000 };
        fake_mcpwm_set_cap(123456);             /* arbitrary origin */
        fire_edge(T0, 0, 0);                    /* anchor (latency 0) */
        cnt++;
        CHECK("c1-anchor-count", pps_count() == cnt);
        CHECK("c1-anchor-offset", pps_last_offset_us() == 0);
        for (int k = 1; k <= 7; k++) {
            fire_edge(T0 + (int64_t)k * 1000000LL, lat[k - 1], 1000000LL);
            cnt++;
            printf("  edge %d: latency %lld us, wall phase %lld, measured phase %lld\n",
                   k, (long long)lat[k - 1],
                   (long long)(g_wall_us % 1000000LL),
                   (long long)pps_last_offset_us());
            CHECK("c1-count-edge", pps_count() == cnt);
            CHECK("c1-phase-immune-to-latency", pps_last_offset_us() == 0);
        }
        /* regression guard: the old ISR would have returned the ISR
         * entry phase (the last edge's latency), i.e. 60000 here. */
        CHECK("c1-not-echoing-isr-entry", pps_last_offset_us() != 60000);
    }

    /* --- case 2: the anchor's one-time latency becomes a CONSTANT
     * offset; later latencies still never enter. -------------------- */
    {
        const int64_t T0 = 20000000LL, L0 = 5000;
        const int64_t lat[] = { 20000, 0, 45000, 1200 };
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T0, L0, 0);                   /* anchor at T0 + 5000 */
        cnt++;
        CHECK("c2-anchor-count", pps_count() == cnt);
        CHECK("c2-anchor-offset-carries-l0", pps_last_offset_us() == L0);
        for (int k = 1; k <= 4; k++) {
            fire_edge(T0 + (int64_t)k * 1000000LL, lat[k - 1], 1000000LL);
            cnt++;
            CHECK("c2-count-edge", pps_count() == cnt);
            CHECK("c2-offset-constant", pps_last_offset_us() == L0);
        }
    }

    /* --- case 3: u32 counter wrap mid-stream (300 ms after the
     * anchor) — wrap-safe subtraction, measurement unaffected. ------ */
    {
        const int64_t T0 = 30250000LL;          /* phase 250000 */
        const int64_t lat[] = { 1000, 25000, 7000, 40000, 0 };
        case_break();
        fake_mcpwm_set_cap((uint32_t)(-300000));   /* wraps in 300 ms */
        fire_edge(T0, 0, 0);
        cnt++;
        CHECK("c3-anchor-offset", pps_last_offset_us() == 250000);
        for (int k = 1; k <= 5; k++) {
            /* k=1 crosses 2^32: cap 0xFFFFB6E0 + 1e6 -> 700000 */
            fire_edge(T0 + (int64_t)k * 1000000LL, lat[k - 1], 1000000LL);
            cnt++;
            CHECK("c3-count-edge", pps_count() == cnt);
            CHECK("c3-phase-across-wrap", pps_last_offset_us() == 250000);
        }
    }

    /* --- case 4: 200 ms glitch pulse rejected, EMI burst rejected,
     * frame kept — the next real edge still measures exactly. -------- */
    {
        const int64_t T0 = 40000000LL;
        case_break();
        fake_mcpwm_set_cap(7000000);
        fire_edge(T0, 0, 0);
        cnt++;
        fire_edge(T0 + 200000, 1000, 200000);   /* the 200 ms glitch */
        CHECK("c4-glitch-200ms-rejected", pps_count() == cnt);
        CHECK("c4-glitch-no-phase", pps_last_offset_us() == 0);
        fire_edge(T0 + 300000, 500, 100000);    /* EMI burst 100 us later */
        CHECK("c4-emi-burst-rejected", pps_count() == cnt);
        fire_edge(T0 + 1000000, 25000, 700000); /* real edge: 1e6 from last VALID */
        cnt++;
        CHECK("c4-real-edge-after-glitch", pps_count() == cnt);
        CHECK("c4-real-edge-exact", pps_last_offset_us() == 0);
        fire_edge(T0 + 1200000, 0, 200000);     /* another glitch */
        CHECK("c4-second-glitch-rejected", pps_count() == cnt);
        fire_edge(T0 + 2000000, 0, 800000);     /* real edge, still exact */
        cnt++;
        CHECK("c4-recovery-count", pps_count() == cnt);
        CHECK("c4-recovery-exact", pps_last_offset_us() == 0);
    }

    /* --- case 5: quartz drift signature — hardware-consistent deltas
     * of 1 s + 40 us with wildly varying latency: the measured phase
     * advances by exactly 40 us/edge (this is what the PI integrates
     * into s_drift_usps), latency never shows up. ------------------- */
    {
        const int64_t T0 = 50000000LL, q = 40;
        const int64_t lat[] = { 60000, 0, 33000, 9000, 51000, 12000 };
        case_break();
        fake_mcpwm_set_cap(999000000);
        fire_edge(T0, 0, 0);
        cnt++;
        for (int k = 1; k <= 6; k++) {
            fire_edge(T0 + (int64_t)k * (1000000LL + q), lat[k - 1],
                      1000000LL + q);
            cnt++;
            printf("  drift edge %d: measured phase %lld (want %lld)\n",
                   k, (long long)pps_last_offset_us(), (long long)(k * q));
            CHECK("c5-count-edge", pps_count() == cnt);
            CHECK("c5-drift-signature-exact", pps_last_offset_us() == k * q);
        }
    }

    /* --- case 6: 3-second GPS dropout — delta 3,000,120 accepted as
     * k=3, measured exactly (no re-anchor). -------------------------- */
    {
        const int64_t T0 = 60000000LL, q = 40;
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T0, 0, 0);
        cnt++;
        fire_edge(T0 + 3 * (1000000LL + q), 30000, 3 * (1000000LL + q));
        cnt++;
        CHECK("c6-dropout-count", pps_count() == cnt);
        CHECK("c6-dropout-exact", pps_last_offset_us() == 3 * q);
    }

    /* --- case 7: capture clock inconsistent with wall time (cap says
     * 1 s/edge, esp_timer advances 1.6 s/edge) — beyond the 250 ms
     * trust bound the edge FALLS BACK to the legacy esp_timer
     * timestamp (distrust), keeping the clock running. --------------- */
    {
        const int64_t T0 = 70000000LL;
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T0, 0, 0);
        cnt++;
        fire_edge(T0 + 1600000, 7000, 1000000);
        cnt++;
        printf("  distrust edge 1: measured %lld (fallback wall phase %lld)\n",
               (long long)pps_last_offset_us(), 607000LL);
        CHECK("c7-edge1-counted", pps_count() == cnt);
        CHECK("c7-edge1-fallback-to-wall", pps_last_offset_us() == 607000);
        fire_edge(T0 + 3200000, 13000, 1000000);
        cnt++;
        CHECK("c7-edge2-counted", pps_count() == cnt);
        CHECK("c7-edge2-fallback-to-wall", pps_last_offset_us() == 213000);
    }

    /* --- case 8: gap > 2^32 us (71.6 min) whose u32 wrap ALIASES
     * into the k=30 window — accepted by the window math, then caught
     * by the wall-time cross-check and re-anchored. ------------------ */
    {
        const int64_t T0 = 80000000LL;
        const int64_t gap = 4324967296LL;       /* 2^32 + 30e6 us */
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T0, 0, 0);
        cnt++;
        fire_edge(T0 + gap, 2000, gap);         /* counter reads +30e6 */
        cnt++;
        printf("  aliased wrap edge: measured %lld (want wall phase 969296)\n",
               (long long)pps_last_offset_us());
        CHECK("c8-alias-counted", pps_count() == cnt);
        CHECK("c8-alias-caught-by-crosscheck", pps_last_offset_us() == 969296);
    }

    /* --- case 9: 5000 s gap — wrapped delta (705,032,704) matches no
     * k<=60 window: rejected, frame dropped, next edge re-anchors. --- */
    {
        const int64_t T0 = 90000000LL;
        const int64_t gap = 5000000000LL;
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T0, 0, 0);
        cnt++;
        fire_edge(T0 + gap, 3000, gap);
        CHECK("c9-long-gap-rejected", pps_count() == cnt);
        fire_edge(T0 + gap + 500000, 10000, 500000);
        cnt++;
        CHECK("c9-reanchor-count", pps_count() == cnt);
        CHECK("c9-reanchor-offset", pps_last_offset_us() == 510000);
    }

    /* --- case 10: window edges — +30 ms and exactly -50 ms deltas
     * accepted with exact math; a 820 ms anomaly (past the glitch
     * bound) rejects AND drops the frame; the next edge re-anchors. -- */
    {
        const int64_t T0 = 100000000LL;
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T0, 0, 0);
        cnt++;
        fire_edge(T0 + 1030000, 0, 1030000);    /* +30 ms: inside */
        cnt++;
        CHECK("c10-plus30ms-accepted", pps_count() == cnt);
        CHECK("c10-plus30ms-exact", pps_last_offset_us() == 30000);
        fire_edge(T0 + 1980000, 0, 950000);     /* exactly -50 ms: window edge */
        cnt++;
        CHECK("c10-minus50ms-accepted", pps_count() == cnt);
        CHECK("c10-minus50ms-exact", pps_last_offset_us() == 980000);
        fire_edge(T0 + 2800000, 0, 820000);     /* 820 ms: anomaly, drop frame */
        CHECK("c10-820ms-rejected", pps_count() == cnt);
        fire_edge(T0 + 3000000, 4000, 200000);  /* re-anchor */
        cnt++;
        CHECK("c10-reanchor-count", pps_count() == cnt);
        CHECK("c10-reanchor-offset", pps_last_offset_us() == 4000);
    }

    printf("\n%d/%d checks passed\n", passed, passed + failed);
    return failed ? 1 : 0;
}
