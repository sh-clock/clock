#pragma once
#include <stdint.h>
#include <stddef.h>
/* esp_timer shim — VIRTUAL monotonic microseconds once the test calls
 * fake_time_enable() (fake_time.h): the net_task loop test drives 60 s
 * wait timeouts, the 300 s sync cadence and the 7-day SNTP duty
 * without any real sleeping. Before that it is real CLOCK_MONOTONIC
 * (no other path in this selftest reads a clock). Implemented in
 * fake_impl.c. */
int64_t esp_timer_get_time(void);
