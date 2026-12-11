/*
 * ld2450.c — LD2450 presence radar on UART1 @256000 (pin map IO32/33).
 * Frames: header 0xAA 0xFF 0x03 0x00, 30 bytes, checksum of bytes 4..27.
 * Target 1 fields carry presence + mm coordinates. "Light gate":
 * presence needs 2 consecutive frames (avoid false negatives — user:
 * "The gate will be light to avoid false positives (I.e person not
 * detected but they are actually in the room)").
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>
#include <driver/uart.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_model.h"
#include "clock_app.h"
#include "sensor_hal.h"

static const char *TAG = "ld2450";

#define LD2450_UART UART_NUM_1
#define FRAME_LEN 30

static bool s_prev_present;

static bool checksum_ok(const uint8_t *f)
{
    uint16_t sum = 0;
    for (int i = 4; i <= 28; i++) {
        sum += f[i];
    }
    uint16_t want = f[28] | (f[29] << 8);
    return sum == want;
}

static void parse_frame(const uint8_t *f, clock_sensors_t *sn)
{
    if (!(f[0] == 0xAA && f[1] == 0xFF && f[2] == 0x03)) {
        return;
    }
    if (!checksum_ok(f)) {
        ESP_LOGD(TAG, "bad checksum");
        return;
    }
    bool raw_present = f[8] == 0x01 || f[10] == 0x01 ||
                       f[12] == 0x01;   // any target resolved
    /* mm coordinates: little-endian int16 at offset 4..7 for target 1 */
    int16_t x = (int16_t)(f[6] | (f[7] << 8));
    int16_t y = (int16_t)(f[8] | (f[9] << 8));
    sn->ld2450_x_mm = x;
    sn->ld2450_y_mm = y;
    /* Light gate: 2 consecutive present frames */
    sn->ld2450_present = raw_present && s_prev_present;
    s_prev_present = raw_present;
    sn->ld2450_connected = true;
}

void ld2450_init(void)
{
    const uart_config_t cfg = {
        .baud_rate = SENSOR_HAL_UART1_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    uart_driver_install(LD2450_UART, 1024, 0, 0, NULL, 0);
    uart_param_config(LD2450_UART, &cfg);
    uart_set_pin(LD2450_UART, SENSOR_HAL_UART1_TX, SENSOR_HAL_UART1_RX,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
}

void ld2450_poll(clock_sensors_t *sn)
{
    static uint8_t buf[64];
    static size_t have;
    uint8_t ch;
    while (uart_read_bytes(LD2450_UART, &ch, 1, 0) > 0) {
        if (have < sizeof(buf)) {
            buf[have++] = ch;
        }
    }
    /* scan for frames */
    size_t i = 0;
    while (have - i >= FRAME_LEN) {
        if (buf[i] == 0xAA && buf[i + 1] == 0xFF && buf[i + 2] == 0x03 &&
            buf[i + 3] == 0x00) {
            parse_frame(buf + i, sn);
            i += FRAME_LEN;
        } else {
            i++;
        }
    }
    if (i > 0) {
        memmove(buf, buf + i, have - i);
        have -= i;
    }
}
