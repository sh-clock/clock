/*
 * ld6003.c — LD6003 mmWave radar on UART3 (P4) @115200 (IO18/19). On
 * the S3 real-hw tester it is NOT WIRED (no free UART — see the
 * per-target note below); the driver compiles to honest
 * not-connected stubs there. Streams
 * presence/heart-rate frames; we extract presence + BPM with a strict
 * key:value scanner (find the key token, then the ':' after it, then
 * the integer after the ':' — the old "atoi(p+8)" style skipped the
 * colon and always parsed 0).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <ctype.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <driver/uart.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_model.h"
#include "clock_app.h"
#include "sensor_hal.h"

static const char *TAG = "ld6003";

/* UART controller is per-target (bus_client.c §18.4 pattern): the P4
 * pin map gives the LD6003 its own UART3 (IO18/19). The S3 only has
 * UART0..2 and on the real-hw tester all three are spoken for (UART0 =
 * console, UART1 = LD2450 radar, UART2 = GPS NMEA per sensor_hal.h),
 * so the LD6003 is NOT WIRED on that profile: no UART is installed
 * and init/poll compile to honest not-connected stubs. */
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

/* Silent-gap timeout: if no line completed for 3 s, the radar is
 * considered disconnected (honest disconnected reporting). */
#define LD6003_SILENT_MS 3000
static int64_t s_last_line_us;
static bool s_was_connected;      /* prev-line connected state: edge-triggers
                                   * the disconnect ESP_LOGW below (gps_nmea.c
                                   * "no NMEA for 60 s" pattern) */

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

/* Find `"key"` then the integer after the following ':'. Returns true
 * and writes the value; false when not found. */
static bool scan_key_int(const char *line, const char *key, long *out)
{
    char pat[16];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(line, pat);
    if (!p) {
        return false;
    }
    p = strchr(p + strlen(pat), ':');
    if (!p) {
        return false;
    }
    p++;
    while (*p == ' ') {
        p++;
    }
    if (!isdigit((unsigned char)*p) && *p != '-') {
        return false;
    }
    *out = strtol(p, NULL, 10);
    return true;
}

void ld6003_poll(clock_sensors_t *sn)
{
    static char line[96];
    static size_t ln;
    uint8_t rx[32];
    bool got_any = false;
    while (true) {
        int n = uart_read_bytes(LD6003_UART, rx, sizeof(rx), 0);
        if (n <= 0) {
            break;
        }
        got_any = true;
        for (int i = 0; i < n; i++) {
            char ch = (char)rx[i];
            if (ch == '\n' || ch == '}') {
                line[ln] = 0;
                ln = 0;
                long v = 0;
                if (scan_key_int(line, "present", &v)) {
                    sn->presence = v == 1;
                    sn->ld6003_connected = true;
                    s_was_connected = true;
                    s_last_line_us = esp_timer_get_time();
                }
                if (scan_key_int(line, "hr", &v)) {
                    sn->heart_rate_bpm = (uint8_t)(v > 0 && v < 255 ? v : 0);
                    sn->hr_valid = sn->heart_rate_bpm > 0;
                }
                continue;
            }
            if (ln < sizeof(line) - 1 && ch >= ' ') {
                line[ln++] = ch;
            }
        }
    }
    /* Disconnect detection: bytes arriving but no complete line for a
     * while, or nothing at all after the first-ever frame: after a 3 s
     * silent gap with no parseable line, mark disconnected. */
    (void)got_any;
    if (s_last_line_us != 0 &&
        esp_timer_get_time() - s_last_line_us > (int64_t)LD6003_SILENT_MS * 1000) {
        /* Log the connected->disconnected EDGE only (once per dropout),
         * not on every poll while it stays gone. */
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
