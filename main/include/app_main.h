#pragma once
/*
 * app_main task entries (shared with the tester).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#ifdef __cplusplus
extern "C" {
#endif

void sensor_task(void *arg);
void gps_task_entry(void *arg);
void statusbar_task(void *arg);

#ifdef __cplusplus
}
#endif
void ui_tick_task(void *arg);
