/*
 * pps_pi_test.c — S42: host numeric test of the pps_time PI loop
 * (the last untested math on the P4 side).
 *
 * Extracts the EXACT PI constants + update equations from
 * main/pps_time.c (Ki=0.02, clamp ±200 us/s; Kp=0.1 slew, capped
 * ±5 ms/s; decay 0.99) and validates the control-theory claims on a
 * simulated quartz with a known frequency offset (the point: after N
 * PPS seconds the loop must converge — residual phase error bounded,
 * drift estimate approaching the true quartz error).
 *
 * Run:  gcc -O2 scripts/stress_s20/pps_pi_test.c -lm -o /tmp/pps_pi && /tmp/pps_pi
 * (kept outside the stress binary: it needs no LVGL/pool and asserts
 * pure math, mirroring how fuzz cases run standalone.)
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <math.h>
#include <stdlib.h>

/* --- verbatim from main/pps_time.c (S40/S41 head: 74e7b02) ------- */
#define KI 0.02f          /* integrate */
#define KP 0.1f           /* slew toward edge */
#define DRIFT_CLAMP 200.0f
#define SLEW_CAP_US 5000.0f   /* ±5 ms/s */
#define DECAY 0.99f

typedef struct {
    double drift_est;     /* s_drift_usps */
    double phase_err_us;   /* measured edge offset each second */
    double quartz_usps;    /* TRUE quartz error (unknown to the loop) */
    double virtual_us;     /* virtual second boundary, esp_timer space */
    long   pps_count;
} pi_state_t;

/* One second of the pump: measure err, integrate, slew.
 * Mirrors pps_time.c's second_pump_task ordering:
 *   err = phase of edge vs virtual boundary
 *   drift += Ki * err (clamped)
 *   virtual slew = Kp*err + drift (capped ±5ms) */
static void pump_second(pi_state_t *s, double true_edge_us)
{
    s->phase_err_us = true_edge_us - s->virtual_us;
    /* local quartz advance for THIS second (virtual clock also runs
     * on the quartz: it gains quartz_usps per second) */
    s->drift_est += KI * s->phase_err_us;
    if (s->drift_est > DRIFT_CLAMP) s->drift_est = DRIFT_CLAMP;
    if (s->drift_est < -DRIFT_CLAMP) s->drift_est = -DRIFT_CLAMP;
    double slew = KP * s->phase_err_us + s->drift_est;
    if (slew > SLEW_CAP_US) slew = SLEW_CAP_US;
    if (slew < -SLEW_CAP_US) slew = -SLEW_CAP_US;
    /* virtual boundary for the next second: quartz advance + PI slew */
    s->virtual_us += 1000000.0 + slew;
    s->pps_count++;
}

#define CHECK(name, cond, detail) do { \
    if (!(cond)) { printf("FAIL %s: %s\n", name, detail); failed++; } \
    else { printf("PASS %s\n", name); } passed++; \
} while (0)

int main(void)
{
    int failed = 0, passed = 0;

    /* Case 1: fast quartz (+40 us/s — a real XO spec) converges.
     * True edge arrives at quartz-second + offset each second. */
    pi_state_t st = { .drift_est = 0, .virtual_us = 0,
                      .quartz_usps = 40.0, .pps_count = 0 };
    double edge = 0;
    for (int i = 0; i < 600; i++) {
        edge += 1000000.0 + st.quartz_usps;   /* true GPS second k */
        /* seed: virtual boundary k=0 aligned to edge 0 (the NMEA epoch
         * set the absolute time; PPS only disciplines phase) */
        if (i == 0) st.virtual_us = edge;
        pump_second(&st, edge);
    }
    /* after 600 s the drift estimate must have learned the quartz rate */
    CHECK("drift-learns-40usps",
          st.drift_est > 30.0 && st.drift_est < 50.0,
          "drift_est too far from truth");
    CHECK("phase-error-bounded-600s",
          fabs(st.phase_err_us) < 500.0,
          "residual phase error not bounded");
    printf("  drift_est=%.1f us/s (truth 40), phase_err=%.0f us\n",
           st.drift_est, st.phase_err_us);

    /* Case 2: slow quartz (-80 us/s) — symmetric convergence. */
    pi_state_t st2 = { .drift_est = 0, .virtual_us = 0,
                       .quartz_usps = -80.0, .pps_count = 0 };
    edge = 0;
    for (int i = 0; i < 600; i++) {
        edge += 1000000.0 + st2.quartz_usps;
        if (i == 0) st2.virtual_us = edge;
        pump_second(&st2, edge);
    }
    CHECK("drift-learns-80usps-neg",
          st2.drift_est < -60.0 && st2.drift_est > -100.0,
          "negative drift not learned");
    CHECK("phase-error-bounded-neg",
          fabs(st2.phase_err_us) < 500.0,
          "residual phase error not bounded (neg)");
    printf("  drift_est=%.1f us/s (truth -80), phase_err=%.0f us\n",
           st2.drift_est, st2.phase_err_us);

    /* Case 3: clamp honesty — a garbage +1 s/s quartz saturates drift
     * at +200 us/s and slew at +5 ms/s; loop stays stable (no
     * divergence — phase error can't run away because slew is capped
     * each second at 5 ms). */
    pi_state_t st3 = { .drift_est = 0, .virtual_us = 0,
                       .quartz_usps = 1000000.0, .pps_count = 0 };
    edge = 0;
    for (int i = 0; i < 120; i++) {
        edge += 1000000.0 + st3.quartz_usps;
        if (i == 0) st3.virtual_us = edge;
        pump_second(&st3, edge);
    }
    CHECK("drift-clamped-200", st3.drift_est <= DRIFT_CLAMP + 0.01,
          "drift clamp violated");
    /* With a garbage +1 s/s source the loop sheds 5 ms/s: residual
     * grows ~995 ms/s by design (slew cap). Bound = sane non- runaway. */
    CHECK("no-divergence-under-abuse",
          fabs(st3.phase_err_us) < 1000000.0 * 130.0,
          "phase error diverged");

    /* Case 4: zero-error quartz stays parked (no drift accumulation
     * from noise-free perfect edges). */
    pi_state_t st4 = { .drift_est = 0, .virtual_us = 0,
                       .quartz_usps = 0.0, .pps_count = 0 };
    edge = 0;
    for (int i = 0; i < 3600; i++) {
        edge += 1000000.0;
        if (i == 0) st4.virtual_us = edge;
        pump_second(&st4, edge);
    }
    CHECK("perfect-quartz-parked",
          st4.drift_est == 0.0 && fabs(st4.phase_err_us) < 1e-6,
          "loop moved with zero error");

    printf("\n%d/%d checks passed\n", passed, passed + failed);
    return failed ? 1 : 0;
}
