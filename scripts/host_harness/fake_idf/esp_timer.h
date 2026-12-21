#pragma once
#include <stdint.h>
#include <time.h>
/* Deterministic-uptime override for the host harness: when >= 0,
 * esp_timer_get_time() returns this frozen value instead of the real
 * CLOCK_MONOTONIC read. The REAL main/sensors_sim.c (compiled into the
 * harness) derives its whole scripted timeline (presence, lux day curve,
 * GPS, radar choreography) from esp_timer_get_time(); the fault-scenario
 * renders must be byte-reproducible, so ui_visual_harness.c freezes the
 * clock around them. Default -1 = real monotonic clock (identical to
 * the previous behavior). Defined in ui_visual_harness.c (the only TU
 * that steers it); declared here so every TU sees the same value. */
extern int64_t g_host_uptime_us;

static inline int64_t esp_timer_get_time(void)
{
    if (g_host_uptime_us >= 0) {
        return g_host_uptime_us;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}
