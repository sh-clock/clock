/*
 * ws2812_hw.c — 10x WS2812B on IO10 via the RMT led_strip component.
 * Alarm LIGHT: flash white full brightness (all GRB 0xFF).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>
#include <led_strip.h>

#include "sensor_hal.h"

static const char *TAG = "ws2812";

static led_strip_handle_t s_strip;

esp_err_t sensor_hal_ws2812_init(void)
{
    led_strip_config_t cfg = {
        .strip_gpio_num = SENSOR_HAL_WS2812_DIN,
        .max_leds = 10,
        .color_component_format =
            LED_STRIP_COLOR_COMPONENT_FMT_GRB,   // WS2812B = GRB
        .led_model = LED_MODEL_WS2812,           // explicit (0-enum was accidental)
        .flags = { .invert_out = false },
    };
    led_strip_rmt_config_t rmt = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,   // 10MHz tick => 800kHz bit
    };
    return led_strip_new_rmt_device(&cfg, &rmt, &s_strip);
}

void sensor_hal_ws2812_flash(bool on)
{
    if (!s_strip) {
        return;
    }
    for (int i = 0; i < 10; i++) {
        uint8_t v = on ? 0xFF : 0x00;
        led_strip_set_pixel(s_strip, i, v, v, v);
    }
    led_strip_refresh(s_strip);
}

void ws2812_hw_set(int i, uint8_t r, uint8_t g, uint8_t b)
{
    if (s_strip && i >= 0 && i < 10) {
        led_strip_set_pixel(s_strip, i, r, g, b);
        led_strip_refresh(s_strip);
    }
}

/* Hardware build: the WS2812 strip has no power gate (always on,
 * dark when pixels are zero) — the sim gate is a no-op here. */
void sensor_hal_ws2812_power(bool on)
{
    (void)on;
}
