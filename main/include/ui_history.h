#pragma once
/*
 * ui_history.h — sensor history graph view (user requirement: "a
 * historical graph of the sensor readings"). Own screen, hidden until
 * ui_history_show(); reachable from the settings list (OPEN button)
 * and the swipe view cycle (ui_clock_face.c ui_view_next).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#ifdef __cplusplus
extern "C" {
#endif

void ui_history_init(void);
void ui_history_show(void);

/* Select sensor + window from code (sensor_idx order: CO2, HR,
 * TMP, HUM, LUX; hours 24 or 48). The widget callbacks route
 * through the same path; the host harness drives its history
 * snapshots this way. */
void ui_history_select(int sensor_idx, int hours);

#ifdef __cplusplus
}
#endif
