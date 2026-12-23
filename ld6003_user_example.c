#include <stdio.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"

static const char *TAG = "RADAR";

#define TPS_EN_PIN      GPIO_NUM_10
#define LD6003_UART_NUM UART_NUM_1
#define LD6003_TX_PIN   GPIO_NUM_17
#define LD6003_RX_PIN   GPIO_NUM_18
#define LD6003_BAUD     115200
#define RX_BUF_SIZE     512

static void radar_power_on(void)
{
    gpio_reset_pin(TPS_EN_PIN);
    gpio_set_direction(TPS_EN_PIN, GPIO_MODE_OUTPUT);

    gpio_set_level(TPS_EN_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(100));

    gpio_set_level(TPS_EN_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(1500));
}

static void radar_uart_init(void)
{
    const uart_config_t uart_config = {
        .baud_rate  = LD6003_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    ESP_ERROR_CHECK(uart_driver_install(LD6003_UART_NUM, RX_BUF_SIZE * 2, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(LD6003_UART_NUM, &uart_config));
    ESP_ERROR_CHECK(uart_set_pin(LD6003_UART_NUM, LD6003_TX_PIN, LD6003_RX_PIN,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
}

static uint16_t calc_checksum(const uint8_t *buf, size_t len)
{
    uint16_t sum = 0;
    for (size_t i = 0; i < len; i++) {
        sum += buf[i];
    }
    return sum;
}

static void handle_vital_frame(const uint8_t *payload, uint8_t len)
{
    if (len < 32) {
        return;
    }

    // Bytes 0..5: 6-byte Device ID (B8 5B 07 40 07 78)
    uint8_t hr_bpm   = payload[6];   // Was 0x49 (73 BPM) in your capture
    uint8_t br_rpm   = payload[7];   // Was 0x0C (12 breaths/min) in your capture
    bool present     = (payload[8] != 0x00);
    uint16_t dist_cm = ((uint16_t)payload[10] << 8) | payload[11];

    if (!present) {
        ESP_LOGI(TAG, "Presence: NO  | HR: -- BPM | Breath: --/min");
    } else {
        ESP_LOGI(TAG, "Presence: YES | HR: %u BPM | Breath: %u/min | Dist: %u cm",
                 hr_bpm, br_rpm, dist_cm);
    }
}

void app_main(void)
{
    radar_uart_init();
    radar_power_on();
    uart_flush_input(LD6003_UART_NUM);

    uint8_t frame[128];
    size_t idx = 0;
    uint8_t byte = 0;

    while (1) {
        if (uart_read_bytes(LD6003_UART_NUM, &byte, 1, pdMS_TO_TICKS(100)) != 1) {
            continue;
        }

        if (idx == 0 && byte != 0x55) continue;
        if (idx == 1 && byte != 0xAA) {
            idx = (byte == 0x55) ? 1 : 0;
            continue;
        }

        frame[idx++] = byte;

        if (idx >= 4) {
            uint8_t payload_len = frame[3];
            size_t total_len = 4 + payload_len + 2;

            if (total_len > sizeof(frame)) {
                idx = 0;
                continue;
            }

            if (idx == total_len) {
                uint16_t rx_sum = ((uint16_t)frame[total_len - 2] << 8) | frame[total_len - 1];
                if (rx_sum == calc_checksum(frame, total_len - 2) && frame[2] == 0x30) {
                    handle_vital_frame(&frame[4], payload_len);
                }
                idx = 0;
            }
        }
    }
}
