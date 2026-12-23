/*
 * ld6003.c — LD6003 mmWave radar on UART3 (P4) @115200 (IO18/19). On
 * the S3 real-hw tester it is NOT WIRED (no free UART — see the
 * per-target note below); the driver compiles to honest
 * not-connected stubs there.
 *
 * Frame format (BINARY, per the owner's verified working capture — the
 * module runs the BASE heart-rate firmware, it does NOT speak JSON):
 *   [0x55 0xAA] header · [type byte at frame[2], 0x30 = vital frame] ·
 *   [payload_len at frame[3]] · payload · 16-bit additive checksum
 *   (sum of ALL bytes from the 0x55 header through the payload,
 *   big-endian in the last two bytes of the frame).
 * Vital payload (len >= 32): payload[0..5] = 6-byte device id,
 * payload[6] = HR bpm, payload[7] = breath rpm, payload[8] != 0 =
 * presence, payload[10..11] big-endian = distance cm.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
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
    sn->breath_rpm = 0;
    sn->ld6003_dist_cm = 0;
}

#else /* P4: real driver on UART3 */

#define LD6003_UART UART_NUM_3

/* Silent-gap timeout: if no complete valid frame for 3 s, the radar is
 * considered disconnected (honest disconnected reporting). */
#define LD6003_SILENT_MS 3000
static int64_t s_last_line_us;
static bool s_was_connected;      /* prev-frame connected state: edge-triggers
                                   * the disconnect ESP_LOGW below (gps_nmea.c
                                   * "no NMEA for 60 s" pattern) */

/* Frame accumulator (the owner's working example, structure verbatim):
 * a frame may span several 1 Hz polls, so the buffer and index are
 * static and survive across ld6003_poll() calls. 128-byte frame buf —
 * the owner's size; a hostile over-length payload_len (up to 255 =>
 * 261 total) resets sync instead of overflowing. */
#define LD6003_FRAME_MAX 128
static uint8_t s_frame[LD6003_FRAME_MAX];
static size_t s_idx;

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

/* Additive checksum: sum of buf[0..len-1] (the owner's
 * calc_checksum — every byte from the 0x55 header through the
 * payload). */
static uint16_t calc_checksum(const uint8_t *buf, size_t len)
{
    uint16_t sum = 0;
    for (size_t i = 0; i < len; i++) {
        sum += buf[i];
    }
    return sum;
}

/* Vital payload fields (the owner's handle_vital_frame, mapped onto
 * the snapshot instead of a log line): [6] HR bpm, [7] breath rpm,
 * [8] != 0 presence, [10..11] big-endian distance cm. Breath and
 * distance only mean something while present, so they zero out on
 * absence (the sim mirrors this semantics). */
static void handle_vital_frame(clock_sensors_t *sn,
                               const uint8_t *payload, uint8_t len)
{
    if (len < 32) {
        return;
    }
    uint8_t hr_bpm = payload[6];
    uint8_t br_rpm = payload[7];
    bool present = payload[8] != 0x00;
    uint16_t dist_cm = ((uint16_t)payload[10] << 8) | payload[11];

    sn->presence = present;
    sn->heart_rate_bpm = hr_bpm;
    sn->hr_valid = hr_bpm > 0;
    sn->breath_rpm = present ? br_rpm : 0;
    sn->ld6003_dist_cm = present ? dist_cm : 0;
}

/* Feed one byte into the frame state machine (the owner's byte loop,
 * lifted verbatim in structure): header 0x55 0xAA with resync on a
 * stray second byte, type at [2], payload_len at [3], additive
 * checksum verified in the last two bytes of the frame. */
static void ld6003_feed(clock_sensors_t *sn, uint8_t byte)
{
    if (s_idx == 0 && byte != 0x55) {
        return;
    }
    if (s_idx == 1 && byte != 0xAA) {
        /* resync: a 0x55 in the broken slot is a new header candidate */
        s_idx = (byte == 0x55) ? 1 : 0;
        return;
    }

    s_frame[s_idx++] = byte;

    if (s_idx >= 4) {
        uint8_t payload_len = s_frame[3];
        size_t total_len = 4 + payload_len + 2;

        if (total_len > sizeof(s_frame)) {
            s_idx = 0;      /* hostile over-length: drop sync */
            return;
        }

        if (s_idx == total_len) {
            uint16_t rx_sum =
                ((uint16_t)s_frame[total_len - 2] << 8) | s_frame[total_len - 1];
            if (rx_sum == calc_checksum(s_frame, total_len - 2)) {
                /* complete VALID frame: the link is alive — feed the
                 * watchdog; vitals only from the 0x30 frame type. */
                sn->ld6003_connected = true;
                s_was_connected = true;
                s_last_line_us = esp_timer_get_time();
                if (s_frame[2] == 0x30) {
                    handle_vital_frame(sn, &s_frame[4], payload_len);
                }
            }
            s_idx = 0;
        }
    }
}

void ld6003_poll(clock_sensors_t *sn)
{
    uint8_t rx[32];
    while (true) {
        int n = uart_read_bytes(LD6003_UART, rx, sizeof(rx), 0);
        if (n <= 0) {
            break;
        }
        for (int i = 0; i < n; i++) {
            ld6003_feed(sn, rx[i]);
        }
    }
    /* Disconnect detection: after a 3 s silent gap with no complete
     * valid frame, mark disconnected. */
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
        sn->breath_rpm = 0;
        sn->ld6003_dist_cm = 0;
    }
}

#endif /* P4: real LD6003 driver */
