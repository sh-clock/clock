#pragma once
/*
 * power_modes.h — clock power-mode state machine API.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include "clock_model.h"

#ifdef __cplusplus
extern "C" {
#endif

void power_modes_set(clock_mode_t m);
clock_mode_t power_modes_get(void);
void power_modes_tick(void);
void power_modes_alarm_set(bool active);
bool power_modes_radios_off(void);

#ifdef __cplusplus
}
#endif
