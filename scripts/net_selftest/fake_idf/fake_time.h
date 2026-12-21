#pragma once
/* fake_time.h — harness-only virtual-clock control for the net_task
 * loop test (scripts/net_selftest). After fake_time_enable():
 *   - esp_timer_get_time() returns the virtual monotonic clock (us);
 *   - vTaskDelay(t) advances it by t (pdMS_TO_TICKS is identity);
 *   - a timed-out xEventGroupWaitBits advances it by the timeout and
 *     returns immediately (no real blocking).
 * Not in any real IDF header — selftest-local, like fake_http_*. */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Switch the shims to the virtual clock (one-way; enable right before
 * the section under test). */
void fake_time_enable(void);
/* Advance the virtual clock (ms). */
void fake_time_advance_ms(uint32_t ms);
/* Virtual clock now (us); also works pre-enable (0). */
uint64_t fake_time_now_us(void);

/* vTaskDelay bookkeeping: how many delays the code under test took,
 * and the tick count of the most recent one (pdMS_TO_TICKS is
 * identity, so ticks == ms). */
extern uint32_t fake_delay_calls;
extern uint32_t fake_last_delay_ticks;

/* SNTP duty counters (the fake sntp_* stubs below count calls). */
extern int fake_sntp_init_calls;
extern int fake_sntp_stop_calls;

#ifdef __cplusplus
}
#endif
