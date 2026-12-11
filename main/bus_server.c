/*
 * bus_server.c — C61 side of the §18.4 bus: framed UART at 2 Mbaud,
 * the mirror of bus_client.c on the P4.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <driver/uart.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "bus_proto.h"
#include "bus_server.h"

static const char *TAG = "bussrv";

#define BUS_UART UART_NUM_1

esp_err_t bus_server_start(void)
{
    const uart_config_t cfg = {
        .baud_rate = BUS_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(uart_driver_install(BUS_UART, 2048, 0, 0, NULL, 0), TAG, "install");
    ESP_RETURN_ON_ERROR(uart_param_config(BUS_UART, &cfg), TAG, "param");
    /* C61 mirror pins (board routing; TX/RX crossed to the P4) */
    ESP_RETURN_ON_ERROR(uart_set_pin(BUS_UART, 4, 5, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE), TAG, "pin");
    ESP_LOGI(TAG, "bus server up");
    return ESP_OK;
}

void bus_server_net_state(bool up, int8_t rssi)
{
    bus_net_state_t n = { .up = up ? 1 : 0, .rssi = rssi };
    static uint8_t out[64];
    size_t len = bus_frame_encode(BUS_T_NET_STATE, (const uint8_t *)&n, sizeof(n), out);
    uart_write_bytes(BUS_UART, out, len);
}
