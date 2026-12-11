/*
 * ld6003.c — LD6003 mmWave radar on UART3 @115200 (IO18/19). Streams
 * presence/heart-rate JSON-ish frames; we extract presence + BPM.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdlib.h>
#include <esp_log.h>
#include <driver/uart.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_model.h"
#include "clock_app.h"
#include "sensor_hal.h"

static const char *TAG = "ld6003";

#define LD6003_UART UART_NUM_3

void ld6003_init(void)
{
    const uart_config_t cfg = {
        .baud_rate = SENSOR_HAL_UART3_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    uart_driver_install(LD6003_UART, 1024, 0, 0, NULL, 0);
    uart_param_config(LD6003_UART, &cfg);
    uart_set_pin(LD6003_UART, SENSOR_HAL_UART3_TX, SENSOR_HAL_UART3_RX,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
}

/* Frames look like: {"present":1,"hr":62} or proprietary ASCII. We do a
 * tolerant scan for "present" and "hr" tokens followed by digits. */
void ld6003_poll(clock_sensors_t *sn)
{
    static char line[96];
    static size_t ln;
    uint8_t ch;
    while (uart_read_bytes(LD6003_UART, &ch, 1, 0) > 0) {
        if (ch == '\n' || ch == '}') {
            line[ln] = 0;
            ln = 0;
            char *p = strstr(line, "present");
            if (p) {
                sn->presence = atoi(p + 8) == 1;
                sn->ld6003_connected = true;
            }
            p = strstr(line, "hr");
            if (p) {
                int hr = atoi(p + 3);
                sn->heart_rate_bpm = (uint8_t)(hr > 0 && hr < 255 ? hr : 0);
                sn->hr_valid = sn->heart_rate_bpm > 0;
            }
            continue;
        }
        if (ln < sizeof(line) - 1 && ch >= ' ') {
            line[ln++] = ch;
        }
    }
}
