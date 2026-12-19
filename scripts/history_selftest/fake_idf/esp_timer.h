/* Fake esp_timer.h for the history selftest host build: the test
 * drives the uptime clock directly (g_hist_uptime_us). */
#pragma once
#include <stdint.h>
extern int64_t g_hist_uptime_us;
static inline int64_t esp_timer_get_time(void) { return g_hist_uptime_us; }
