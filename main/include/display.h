#pragma once
/*
 * display.h
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t display_init(void);
void display_set_backlight(uint8_t pct);
void display_power(bool on);

/* Re-apply the user brightness setting (local UI DISPLAY section) to
 * the backlight now; called at boot (after settings restore) and by
 * the screen-on power paths. */
void display_backlight_user(void);

#ifdef __cplusplus
}
#endif

/* LVGL access lock: call around any LVGL API use outside the pump task. */
void display_lock(void);
void display_unlock(void);
