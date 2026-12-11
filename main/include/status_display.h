#pragma once
/*
 * status_display.h — SSD1306 statusbar renderer.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include "clock_model.h"

#ifdef __cplusplus
extern "C" {
#endif

void status_display_render(const clock_status_t *st, const clock_sensors_t *sn);

#ifdef __cplusplus
}
#endif
/* Set the GDDRAM target (driver/sim/harness provides the buffer). */
void status_display_target_gddram_set(uint8_t *g);
