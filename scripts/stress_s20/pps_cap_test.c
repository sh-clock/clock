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
 * S52 (wave-6 audit test-gap list), cases 11-14: the k=60 dropout
 * window boundary (both sides of every bound), the 500 ms glitch
 * keep/drop boundary, the 60-250 ms ISR-latency band plus the
 * >250 ms distrust fallback (via the pps_cap_distrust_count() seam),
 * and two edges inside one pump tick (the real pump on a host
 * thread, deterministically parked through vTaskDelay).
 *
 * The point of the change under test: the phase output must track the
 * HARDWARE-latched edge and not move when ISR latency varies.
 *
 * Run:  gcc -std=gnu11 -O2 -Wall -pthread \
 *         -I scripts/stress_s20/fake_idf -I main/include \
 *         scripts/stress_s20/pps_cap_test.c main/pps_time.c \
 *         scripts/stress_s20/fake_idf/driver/mcpwm_cap_host.c \
 *         -lm -o /tmp/pps_cap && /tmp/pps_cap
 * (same standalone pattern as pps_pi_test.c / gps_nmea_test.c; -pthread
 * for the S52 case-14 pump thread.)
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <pthread.h>

#include "pps_time.h"
#include "clock_app.h"
#include "sensor_hal.h"
#include "driver/mcpwm_cap.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* ---- host bodies for the fake_idf surface pps_time.c needs -------- */

/* The test OWNS esp_timer (latency injection). C11 atomic: from S52
 * case 14 on, the real second_pump_task runs on a host thread and
 * reads the wall clock concurrently with the test's fire_edge(). */
static _Atomic int64_t g_wall_us;

int64_t esp_timer_get_time(void) { return atomic_load(&g_wall_us); }

/* test seam in pps_time.c (declared there, extern here — same pattern
 * as pps_sim_mark_edge / sim_hw.c): re-anchor (capture-distrust)
 * events. The pump only logs them and never runs in cases 1..13. */
extern int32_t pps_cap_distrust_count(void);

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
 * — pps_pi_test.c pins its math; this test pins the ISR's inputs).
 * EXCEPT case 14 (S52): the real pump task runs on a host thread to
 * pin the two-edges-one-tick pairing. */
static TaskFunction_t g_task_fn[8];
static const char *g_task_name[8];
static int g_task_n;

/* trampoline: FreeRTOS TaskFunction_t -> pthread start routine */
static TaskFunction_t g_pump_fn;
static void *pump_thread(void *arg)
{
    g_pump_fn(arg);
    return NULL;
}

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

/* vTaskDelay: the pump's only sleep primitive. Cases 1..13 never run
 * the pump task (nothing calls this). S52 case 14 runs the REAL
 * second_pump_task on a host thread and needs DETERMINISTIC parking:
 * every call blocks until the test bumps g_delay_gen, and bumps a
 * monotonically increasing entry counter so the test can wait for
 * exact progress points (the pump's iteration structure is fully
 * determined by the wall clock the test owns). */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int64_t g_delay_entries;   /* total vTaskDelay entries so far */
static int64_t g_delay_gen = 1;   /* test bumps to release parked calls */

void vTaskDelay(TickType_t t)
{
    (void)t;
    pthread_mutex_lock(&g_mu);
    int64_t my_gen = g_delay_gen;
    g_delay_entries++;
    pthread_cond_broadcast(&g_cv);   /* wake the waiting test, if any */
    while (g_delay_gen == my_gen) {
        pthread_cond_wait(&g_cv, &g_mu);
    }
    pthread_mutex_unlock(&g_mu);
}

/* test side: wait until the pump has entered vTaskDelay n times */
static void pump_wait_entries(int64_t n)
{
    pthread_mutex_lock(&g_mu);
    while (g_delay_entries < n) {
        pthread_cond_wait(&g_cv, &g_mu);
    }
    pthread_mutex_unlock(&g_mu);
}

/* test side: release every currently parked vTaskDelay (once) */
static void pump_release(void)
{
    pthread_mutex_lock(&g_mu);
    g_delay_gen++;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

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
    atomic_store(&g_wall_us, true_edge_us + latency_us);
    fake_mcpwm_advance_us(cap_delta_us);
    fake_mcpwm_fire_edge();
}

/* End the current capture frame WITHOUT counting an edge: a delta far
 * beyond PPS_CAP_MAX_GAP_S is rejected and drops the frame, so every
 * case below starts from a fresh anchor. */
static void case_break(void)
{
    atomic_fetch_add(&g_wall_us, 100000000LL);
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

    /* --- case 11 (S52): the k=60 dropout-window boundary. The window
     * math is `k*1e6 ± PPS_CAP_TOL_US` (50,000), k = 1..PPS_CAP_MAX_GAP_S
     * (60), BOTH bounds inclusive — the k=60 window is exactly
     * [59,950,000, 60,050,000] us. The audit's "60.05 s matches no
     * window" is 1 us off the code's closed bound: 60,050,000 is IN,
     * 60,050,001 is out. Pin every side of the last window: outside it
     * on either flank the edge is rejected AND the frame dropped
     * (delta far past the glitch bound), so the next edge re-anchors
     * (wall phase = true edge + latency); inside it the gap is
     * measured EXACTLY (chain step = the true delta; anchor phase 0 +
     * delta mod 1 s). ------------------------------------------------ */
    {
        /* 1 us BELOW the k=60 window: no window matches (the k=59
         * window tops out at 59,050,000), frame dropped. */
        const int64_t T0a = 110000000LL;
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T0a, 0, 0);                       /* anchor, phase 0 */
        cnt++;
        CHECK("c11-anchor-a-count", pps_count() == cnt);
        fire_edge(T0a + 59949999LL, 0, 59949999LL); /* 1 us under the window */
        CHECK("c11-k60-below-window-rejected", pps_count() == cnt);
        fire_edge(T0a + 61000000LL, 7000, 1000001); /* next edge re-anchors */
        cnt++;
        CHECK("c11-k60-below-dropped-frame", pps_count() == cnt);
        CHECK("c11-k60-below-reanchor-wall-phase", pps_last_offset_us() == 7000);

        /* exactly the LOWER window edge 59,950,000: accepted k=60. */
        const int64_t T0b = 130000000LL;
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T0b, 0, 0);
        cnt++;
        fire_edge(T0b + 59950000LL, 0, 59950000LL);
        cnt++;
        CHECK("c11-k60-lower-edge-accepted", pps_count() == cnt);
        CHECK("c11-k60-lower-edge-exact", pps_last_offset_us() == 950000);

        /* the k=60 CENTER: a 60.000 s gap is VALID and measured
         * exactly (latency 40 ms must not appear anywhere). */
        const int64_t T0c = 150000000LL;
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T0c, 0, 0);
        cnt++;
        fire_edge(T0c + 60000000LL, 40000, 60000000LL);
        cnt++;
        CHECK("c11-k60-center-accepted", pps_count() == cnt);
        CHECK("c11-k60-center-exact", pps_last_offset_us() == 0);

        /* exactly the UPPER window edge 60,050,000: accepted k=60. */
        const int64_t T0d = 170000000LL;
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T0d, 0, 0);
        cnt++;
        fire_edge(T0d + 60050000LL, 0, 60050000LL);
        cnt++;
        CHECK("c11-k60-upper-edge-accepted", pps_count() == cnt);
        CHECK("c11-k60-upper-edge-exact", pps_last_offset_us() == 50000);

        /* 1 us PAST the upper edge: no window, frame dropped. */
        const int64_t T0e = 190000000LL;
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T0e, 0, 0);
        cnt++;
        fire_edge(T0e + 60050001LL, 0, 60050001LL);
        CHECK("c11-k60-past-window-rejected", pps_count() == cnt);
        fire_edge(T0e + 62000000LL, 9000, 1500000);
        cnt++;
        CHECK("c11-k60-past-dropped-frame", pps_count() == cnt);
        CHECK("c11-k60-past-reanchor-wall-phase", pps_last_offset_us() == 9000);

        /* a 61 s gap (the k=61 center): k is capped at 60, so this
         * matches NO window either — dropped, re-anchor. */
        const int64_t T0f = 210000000LL;
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T0f, 0, 0);
        cnt++;
        fire_edge(T0f + 61000000LL, 0, 61000000LL);
        CHECK("c11-k61-no-window-rejected", pps_count() == cnt);
        fire_edge(T0f + 63000000LL, 11000, 2000000);
        cnt++;
        CHECK("c11-k61-dropped-frame", pps_count() == cnt);
        CHECK("c11-k61-reanchor-wall-phase", pps_last_offset_us() == 11000);
    }

    /* --- case 12 (S52): the 500 ms glitch boundary. PPS_CAP_GLITCH_US
     * is the KEEP-FRAME bound: a no-window delta BELOW it is a
     * mid-stream glitch (sample dropped, frame KEPT — the next real
     * edge still measures exactly 1 s from the last VALID edge), a
     * no-window delta AT OR ABOVE it is an unmeasurable anomaly (frame
     * DROPPED — the next edge re-anchors with anchor semantics). Case
     * 4 pinned 200 ms (kept); pin the exact boundary, both sides. --- */
    {
        /* 499,999 us: rejected but frame KEPT. */
        const int64_t T0 = 300000000LL;
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T0, 0, 0);                       /* anchor, phase 0 */
        cnt++;
        fire_edge(T0 + 499999, 1000, 499999);      /* sub-bound glitch */
        CHECK("c12-499999-rejected", pps_count() == cnt);
        CHECK("c12-499999-no-phase-update", pps_last_offset_us() == 0);
        /* the next real edge is exactly 1 s from the last VALID edge:
         * still chain-measured (offset 0, NOT the wall phase 2000 an
         * anchor would produce) — proof the frame was kept. */
        fire_edge(T0 + 1000000, 2000, 500001);
        cnt++;
        CHECK("c12-499999-frame-kept-count", pps_count() == cnt);
        CHECK("c12-499999-frame-kept-exact", pps_last_offset_us() == 0);

        /* 500,000 us: rejected AND frame DROPPED. */
        const int64_t T1 = 320000000LL;
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T1, 0, 0);
        cnt++;
        fire_edge(T1 + 500000, 1000, 500000);      /* at the bound */
        CHECK("c12-500000-rejected", pps_count() == cnt);
        /* next edge re-anchors: wall phase (3000 = latency in — the
         * true edge is on a whole second), not the exact 0 a kept
         * frame would measure. */
        fire_edge(T1 + 2000000, 3000, 1500000);
        cnt++;
        CHECK("c12-500000-frame-dropped-count", pps_count() == cnt);
        CHECK("c12-500000-frame-dropped-reanchor", pps_last_offset_us() == 3000);
    }

    /* --- case 13 (S52): ISR latency 60..250 ms band + the trust
     * cross-check boundary. Case 1 pinned 0..60 ms; here the rest of
     * the band up to PPS_CAP_TRUST_US (250,000): phase stays
     * hardware-latched (offset 0 — the chain never sees the latency),
     * including latency EXACTLY 250,000 (the cross-check comparison
     * is strict >). One microsecond past the bound flips to DISTRUST:
     * the edge falls back to the LEGACY esp_timer ISR timestamp
     * (wall phase = true phase + latency) and the re-anchor counter
     * increments. Constant 260 ms latency then fires distrust exactly
     * ONCE (the fallback re-anchors the chain onto wall time, so the
     * latency is absorbed as a constant phase — the pre-S50 legacy
     * behavior, which is what the code guarantees on this path). --- */
    {
        const int64_t T0 = 400000000LL;
        const int64_t lat[] = { 60000, 110000, 180000, 250000 };
        const int32_t d0 = pps_cap_distrust_count();   /* cases 7/8 fired some */
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T0, 0, 0);                       /* anchor, phase 0 */
        cnt++;
        CHECK("c13-anchor-count", pps_count() == cnt);
        for (int k = 1; k <= 4; k++) {
            fire_edge(T0 + (int64_t)k * 1000000LL, lat[k - 1], 1000000LL);
            cnt++;
            printf("  band edge %d: latency %lld us, measured phase %lld\n",
                   k, (long long)lat[k - 1],
                   (long long)pps_last_offset_us());
            CHECK("c13-band-count-edge", pps_count() == cnt);
            CHECK("c13-band-phase-immune-to-latency", pps_last_offset_us() == 0);
        }
        CHECK("c13-band-no-distrust", pps_cap_distrust_count() == d0);
        /* 250,001: the first distrust. */
        fire_edge(T0 + 5000000, 250001, 1000000);
        cnt++;
        CHECK("c13-250001-edge-counted", pps_count() == cnt);
        CHECK("c13-250001-distrust-fires", pps_cap_distrust_count() == d0 + 1);
        CHECK("c13-250001-fallback-legacy-stamp", pps_last_offset_us() == 250001);

        /* constant 260 ms latency: first edge distrusts + falls back,
         * later edges are self-consistent (chain == wall), so the
         * distrust fires once and the phase carries the latency
         * exactly like the pre-S50 ISR did. */
        const int64_t T1 = 600000000LL;
        case_break();
        fake_mcpwm_set_cap(0);
        fire_edge(T1, 0, 0);
        cnt++;
        for (int k = 1; k <= 3; k++) {
            fire_edge(T1 + (int64_t)k * 1000000LL, 260000, 1000000LL);
            cnt++;
            CHECK("c13-260ms-edge-counted", pps_count() == cnt);
            CHECK("c13-260ms-legacy-phase", pps_last_offset_us() == 260000);
        }
        CHECK("c13-260ms-distrust-increments", pps_cap_distrust_count() == d0 + 2);
        CHECK("c13-260ms-distrust-fires-once", pps_cap_distrust_count() == d0 + 2);
    }

    /* --- case 14 (S52): two edges inside ONE pump tick. The pump
     * pairs the edge it finds with the boundary it just crossed via
     * (edge - boundary) mod 1 s: two valid 1 s-spaced edges arriving
     * between two pump iterations advance pps_count by 2 and hand the
     * pump the LATER edge's timestamp — the mod-1 s pairing makes the
     * whole-second mispairing harmless (the later edge is exactly
     * 1 s past the boundary it "should" pair with, which vanishes
     * mod 1 s). Run the REAL second_pump_task on a host thread; the
     * blocking vTaskDelay parks it deterministically, so both edges
     * fire with NO pump tick between them, then one release lets the
     * pump consume them. ---------------------------------------------- */
    {
        TaskFunction_t pump_fn = NULL;
        for (int i = 0; i < g_task_n; i++) {
            if (strcmp(g_task_name[i], "secpump") == 0) {
                pump_fn = g_task_fn[i];
            }
        }
        CHECK("c14-pump-task-found", pump_fn != NULL);
        if (pump_fn) {
            /* anchor at whole second 1,090,000,000 + 3 ms: the edges
             * below all carry phase 3,000 us — small enough that the
             * PI integrator stays below its ±200 us/s clamp, so the
             * pairing signature (Ki*err) is observable un-clamped */
            const int64_t B0 = 1090000000LL;
            case_break();
            fake_mcpwm_set_cap(0);
            fire_edge(B0 + 3000, 0, 0);
            cnt++;
            CHECK("c14-anchor-count", pps_count() == cnt);
            CHECK("c14-anchor-phase", pps_last_offset_us() == 3000);
            /* start the pump parked at its first sleep: it computed
             * prev_boundary = 1,090,000,000 (floor of the wall clock
             * at thread entry) and is waiting for 1,100,000,000-lead */
            g_pump_fn = pump_fn;
            pthread_t th;
            int rc = pthread_create(&th, NULL, pump_thread, NULL);
            CHECK("c14-pump-thread-started", rc == 0);
            if (rc == 0) {
                const int64_t epoch0 = clock_time_epoch();
                /* parked in the outer sleep toward boundary B0+1 s
                 * (exactly ONE vTaskDelay entry: the spin's vTaskDelay
                 * is only reached after the outer sleep returns). */
                pump_wait_entries(1);
                /* two valid 1 s-spaced edges while the pump is parked */
                fire_edge(B0 + 1000000 + 3000, 20000, 1000000);
                cnt++;
                fire_edge(B0 + 2000000 + 3000, 30000, 1000000);
                cnt++;
                CHECK("c14-two-edges-counted", pps_count() == cnt);
                CHECK("c14-later-edge-phase", pps_last_offset_us() == 3000);
                pump_release();
                /* the pump wakes past BOTH pending boundaries: it does
                 * ONE PI pairing (with the LATER edge — the only one it
                 * can see), ticks both seconds, then re-parks (entry 2). */
                pump_wait_entries(2);
                /* the pairing used the later edge's phase mod 1 s:
                 * Ki * 3,000 = 60, below the ±200 us/s integrator clamp
                 * (a raw un-wrapped pairing of the 2,003,000 us
                 * difference would clamp to 200; no pairing at all
                 * leaves 0). */
                {
                    float want_drift = 0.02f * (float)3000;
                    printf("  pump drift after one release: %lld (want %lld)\n",
                           (long long)pps_drift_usps(), (long long)want_drift);
                    CHECK("c14-pump-pairs-later-edge-mod-1s",
                          pps_drift_usps() == (int64_t)want_drift);
                }
                CHECK("c14-exactly-two-ticks",
                      clock_time_epoch() == epoch0 + 2);
                pthread_detach(th);
            }
        }
    }

    printf("\n%d/%d checks passed\n", passed, passed + failed);
    return failed ? 1 : 0;
}
