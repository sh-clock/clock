/* driver/gpio.h — stress_s20 host fake: records gpio_config() calls so
 * the PPS host test can assert the pin's pull configuration (the MCPWM
 * capture API carries no pull config; the pin's pull belongs to the
 * GPIO layer — see pps_time.c's PPS pull-down note). Self-contained
 * static-inline fake; the pps_cap_test build is its only consumer.
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { GPIO_MODE_DISABLE = 0, GPIO_MODE_INPUT = 1, GPIO_MODE_OUTPUT = 2 } gpio_mode_t;
typedef enum { GPIO_PULLUP_DISABLE = 0, GPIO_PULLUP_ENABLE = 1 } gpio_pullup_t;
typedef enum { GPIO_PULLDOWN_DISABLE = 0, GPIO_PULLDOWN_ENABLE = 1 } gpio_pulldown_t;

typedef struct {
    uint64_t pin_bit_mask;
    gpio_mode_t mode;
    gpio_pullup_t pull_up_en;
    gpio_pulldown_t pull_down_en;
} gpio_config_t;

/* host-fake state: the last gpio_config() per pin (0 = never
 * configured, 1 = pull-down off, 2 = pull-down on). Bodies live in
 * driver/mcpwm_cap_host.c — the pps host test is this shim's only
 * consumer, and the recording state must be shared across TUs (the
 * gpio_config() call happens inside main/pps_time.c). */
#define FAKE_GPIO_MAX 64

esp_err_t gpio_config(const gpio_config_t *c);
int fake_gpio_pulldown(int pin);   /* 0/1/2, see above */

#ifdef __cplusplus
}
#endif
