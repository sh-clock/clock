#pragma once
/*
 * fake/esp_timer.h — host harness shim for <esp_timer.h>: a fully
 * CONTROLLABLE esp_timer_get_time(). The harness driver sets the fake
 * clock (wp_host_set_time_us) so each rendered frame lands on an exact
 * point of the 20 s camera orbit — no wall-clock jitter, no threads.
 *
 * SPDX-License-Identifier: GPL-3.0
 */
#include <stdint.h>

/* Harness-only: set the fake monotonic clock (microseconds). */
void wp_host_set_time_us(int64_t t_us);

/* Fake IDF API (implemented once in wp_render_harness.c). */
int64_t esp_timer_get_time(void);
