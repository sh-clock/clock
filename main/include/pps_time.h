#pragma once
/*
 * pps_time.h — PPS-disciplined clock time source.
 *
 * The GPS 1PPS is captured by MCPWM (IO20); NMEA sets the initial
 * epoch; a PI PLL disciplines the internal quartz between PPS edges:
 * the integrator tracks the quartz rate estimate and the pump slews
 * the virtual second boundary onto the observed edge (±5 ms/s, never
 * steps). UI/rendering subscribes to top-of-second ticks that fire
 * CLOCK_1PPS_TICK_LEAD_MS early so drawing lands on the real second.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t pps_time_init(void);

/* Coarse epoch (seconds, UTC). If GPS is absent, falls back to the
 * build-time epoch + uptime; the UI displays sync state separately. */
time_t clock_time_epoch(void);
int32_t clock_time_tz_offset(void);   // seconds east of UTC (home TZ)

/* Blocks until the next second boundary (lead applied). */
void clock_time_wait_second(void);

/* GPS quality surfaced to the status bar. */
uint8_t clock_time_gps_signal(void);
uint32_t clock_time_gps_uncertainty(void);

/* Raw PPS statistics (for the status bar "estimated uncertainty"). */
uint32_t pps_count(void);
int64_t pps_last_offset_us(void);

/* PI integrator: quartz rate estimate (us per second, positive = local
 * clock gains on GPS); ±200 us/s clamp. */
int64_t pps_drift_usps(void);

#ifdef __cplusplus
}
#endif

/* Engine/sim: set the epoch + TZ (NMEA or bus TIME frame). */
void clock_time_set_epoch(time_t t, int32_t tz_off);
