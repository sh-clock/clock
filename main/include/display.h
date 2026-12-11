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

#ifdef __cplusplus
}
#endif
