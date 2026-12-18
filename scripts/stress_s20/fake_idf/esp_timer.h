/* esp_timer.h — stress_s20 host fake: VIRTUAL monotonic clock.
 *
 * Unlike scripts/host_harness/fake_idf/esp_timer.h (wall-clock inline)
 * this harness drives time: the driver owns the microsecond counter
 * (stress_virt_us in stress_model_fake.c), so a 24 h day is
 * speed-compressed and every ramp/orbit arithmetic reads an exact
 * scripted instant. Same contract as scripts/wp_render's fake (the
 * render harness also virtualizes esp_timer_get_time).
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int64_t esp_timer_time_t;
extern int64_t esp_timer_get_time(void);   /* virtual us (driver-owned) */

#ifdef __cplusplus
}
#endif
