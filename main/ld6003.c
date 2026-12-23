/*
 * ld6003.c — LD6003 60 GHz vital radar on UART3 (P4) @115200 (IO18/19).
 * Binary protocol: 55 AA | type | payload_len | payload | sum16 BE —
 * decoded by the pure codec in ld6003_frame.c (driver, sim, host tests
 * share it). Breath (payload[7]) has no clock_sensors_t field: decoded
 * but unused. On the S3 real-hw tester the module is NOT WIRED (no free
 * UART, see sensor_hal.h): honest not-connected stubs there.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdbool.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <driver/uart.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_model.h"
#include "clock_app.h"
#include "sensor_hal.h"
#include "ld6003_frame.h"

static const char *TAG = "ld6003";

/* UART controller is per-target (bus_client.c §18.4 pattern): the P4
 * pin map gives the LD6003 its own UART3 (IO18/19). The S3 only has
 * UART0..2 and on the real-hw tester all three are spoken for (UART0 =
 * console, UART1 = LD2450 radar, UART2 = GPS NMEA per sensor_hal.h),
 * so the LD6003 is NOT WIRED on that profile. */
#if CONFIG_IDF_TARGET_ESP32S3 && !CONFIG_CLOCK_SENSOR_SIM

void ld6003_init(void)
{
    ESP_LOGI(TAG, "LD6003 not wired on this profile (no free UART)");
}

void ld6003_poll(clock_sensors_t *sn)
{
    /* not wired: report disconnected, never a fake presence/HR */
    sn->ld6003_connected = false;
    sn->presence = false;
    sn->hr_valid = false;
}

#else /* P4: real driver on UART3 */

#define LD6003_UART UART_NUM_3

/* No valid frame for 3 s -> radar considered disconnected. */
#define LD6003_SILENT_MS 3000
static int64_t s_last_frame_us;
static bool s_was_connected;      /* prev-frame connected state: edge-triggers
                                   * the disconnect ESP_LOGW below (gps_nmea.c
                                   * "no NMEA for 60 s" pattern) */
static ld6003_rx_t s_rx;

void ld6003_reset(void)
{
    /* TPS EN power-on (owner's example): low 100 ms, high, boot wait.
     * INIT ONLY — power_modes.c toggles EN at arbitrary times and must
     * not run this. */
    sensor_hal_ld6003_power(false);
    vTaskDelay(pdMS_TO_TICKS(100));
    sensor_hal_ld6003_power(true);
    vTaskDelay(pdMS_TO_TICKS(1500));
}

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
    ld6003_reset();
}

void ld6003_poll(clock_sensors_t *sn)
{
    uint8_t rx[32];
    ld6003_vital_t v;
    while (true) {
        int n = uart_read_bytes(LD6003_UART, rx, sizeof(rx), 0);
        if (n <= 0) {
            break;
        }
        for (int i = 0; i < n; i++) {
            if (!ld6003_feed_byte(&s_rx, rx[i], &v)) {
                continue;
            }
            sn->presence = v.present;
            sn->heart_rate_bpm = v.hr_bpm;
            sn->hr_valid = v.present && v.hr_bpm > 0;
            sn->ld6003_connected = true;
            s_was_connected = true;
            s_last_frame_us = esp_timer_get_time();
        }
    }
    /* Disconnect detection: after a 3 s silent gap with no valid
     * frame, mark disconnected. */
    if (s_last_frame_us != 0 &&
        esp_timer_get_time() - s_last_frame_us > (int64_t)LD6003_SILENT_MS * 1000) {
        /* Log the connected->disconnected EDGE only (once per dropout). */
        if (s_was_connected) {
            ESP_LOGW(TAG, "no frame for 3 s — LD6003 disconnected");
        }
        s_was_connected = false;
        sn->ld6003_connected = false;
        sn->presence = false;
        sn->hr_valid = false;
    }
}

#endif /* P4: real LD6003 driver */
