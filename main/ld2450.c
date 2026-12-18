/*
 * ld2450.c — LD2450 presence radar on UART1 @256000 (pin map IO32/33).
 *
 * Frame format (ported from the ESPHome LD2450 component, Apache-2.0,
 * logic kept verbatim where applicable):
 *   [AA FF 03 00] [target1 8B] [target2 8B] [target3 8B] [55 CC]
 *   Header        x(2) y(2) speed(2) res(2)   footer
 * There is NO checksum: validity = header + footer match (30 bytes).
 * Per-target: x at offset 4+i*8, y at 6+i*8, speed at 8+i*8,
 * resolution at 10+i*8. Coordinates are sign-magnitude:
 *   value = (high & 0x7F) << 8 | low;  if ((high & 0x80) == 0) value = -value
 * Speed decode is the same sign rule, x10 (mm/s).
 * A target is "resolved" when distance != 0 (ESPHome's target_count
 * logic: it counts td > 0).
 *
 * Presence gate ("light" per user: avoid false negatives): a target in
 * ANY of the two consecutive frames counts as present — i.e. leaving is
 * only declared after 2 empty frames, entering on the first sighting.
 *
 * Moving gate (walk-in wake, same light rule): a target whose speed is
 * at least LD2450_WAKE_MOVE_MM_S counts as moving — a person walking is
 * 0.5-1.5 m/s, furniture the radar keeps tracking sits at ~0, so a few
 * cm/s separate the two. Debounced like presence (1-frame hold).
 *
 * SPDX-License-Identifier: GPL-3.0 (frame logic ported from ESPHome
 * Apache-2.0 ld2450.cpp — GPL-compatible as a port with attribution).
 */

#include <string.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <driver/uart.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_model.h"
#include "clock_app.h"
#include "sensor_hal.h"

static const char *TAG = "ld2450";

#define LD2450_UART UART_NUM_1
#define FRAME_LEN 30

/* Raw frame fields (offsets per ESPHome PeriodicData enum). */
#define TGT_X_OFF    4
#define TGT_Y_OFF    6
#define TGT_SPEED_OFF 8
#define TGT_RES_OFF  10
#define TGT_STRIDE   8

/* Walk-in wake threshold (mm/s): above this a target is "moving" (a
 * person walking in); below it the tracked object is static clutter
 * (furniture) that must not wake the DAY_IDLE clock. A few cm/s keeps
 * the wake gate light — genuine motion always wakes. */
#define LD2450_WAKE_MOVE_MM_S 30

static bool s_prev_present;
static bool s_prev_moving;         /* same 1-frame hold as presence */
static int64_t s_last_frame_us;   /* esp_timer time of last valid frame */
static bool s_was_connected;      /* prev-frame connected state: edge-triggers
                                   * the disconnect ESP_LOGW below (gps_nmea.c
                                   * "no NMEA for 60 s" pattern) */

/* ESPHome decode_coordinate(): sign-magnitude int16 in mm. */
static int16_t decode_coordinate(uint8_t low, uint8_t high)
{
    int16_t v = (int16_t)(((high & 0x7F) << 8) | low);
    if ((high & 0x80) == 0) {
        v = (int16_t)-v;
    }
    return v;   // mm
}

/* ESPHome decode_speed(): same sign rule, x10 -> mm/s. */
static int16_t decode_speed(uint8_t low, uint8_t high)
{
    int16_t v = (int16_t)(((high & 0x7F) << 8) | low);
    if ((high & 0x80) == 0) {
        v = (int16_t)-v;
    }
    return (int16_t)(v * 10);
}

static bool frame_valid(const uint8_t *f)
{
    /* Header AA FF 03 00, footer 55 CC (ESPHome PERIODIC_FRAME_FOOTER). */
    return f[0] == 0xAA && f[1] == 0xFF && f[2] == 0x03 && f[3] == 0x00 &&
           f[FRAME_LEN - 2] == 0x55 && f[FRAME_LEN - 1] == 0xCC;
}

/* Any target with distance != 0 => a live target (ESPHome target_count). */
static bool any_target(const uint8_t *f)
{
    for (int i = 0; i < 3; i++) {
        int16_t x = decode_coordinate(f[TGT_X_OFF + i * TGT_STRIDE],
                                      f[TGT_X_OFF + i * TGT_STRIDE + 1]);
        int16_t y = decode_coordinate(f[TGT_Y_OFF + i * TGT_STRIDE],
                                      f[TGT_Y_OFF + i * TGT_STRIDE + 1]);
        int32_t dist_sq = (int32_t)x * x + (int32_t)y * y;
        if (dist_sq > 0) {
            return true;
        }
    }
    return false;
}

/* Any RESOLVED target moving at least LD2450_WAKE_MOVE_MM_S => a
 * walk-in (a person), not static clutter the radar keeps tracking. */
static bool any_moving_target(const uint8_t *f)
{
    for (int i = 0; i < 3; i++) {
        int16_t x = decode_coordinate(f[TGT_X_OFF + i * TGT_STRIDE],
                                      f[TGT_X_OFF + i * TGT_STRIDE + 1]);
        int16_t y = decode_coordinate(f[TGT_Y_OFF + i * TGT_STRIDE],
                                      f[TGT_Y_OFF + i * TGT_STRIDE + 1]);
        int32_t dist_sq = (int32_t)x * x + (int32_t)y * y;
        if (dist_sq == 0) {
            continue;    /* unresolved slot (ESPHome target_count rule) */
        }
        int16_t v = decode_speed(f[TGT_SPEED_OFF + i * TGT_STRIDE],
                                 f[TGT_SPEED_OFF + i * TGT_STRIDE + 1]);
        if (v >= LD2450_WAKE_MOVE_MM_S || v <= -LD2450_WAKE_MOVE_MM_S) {
            return true;
        }
    }
    return false;
}

static void parse_frame(const uint8_t *f, clock_sensors_t *sn)
{
    if (!frame_valid(f)) {
        return;
    }
    bool raw_present = any_target(f);
    bool raw_moving = raw_present && any_moving_target(f);

    /* Target 1 position for the UI/tracking. */
    sn->ld2450_x_mm = decode_coordinate(f[TGT_X_OFF], f[TGT_X_OFF + 1]);
    sn->ld2450_y_mm = decode_coordinate(f[TGT_Y_OFF], f[TGT_Y_OFF + 1]);

    /* "Light gate": enter on first sighting; leave only after 2
     * consecutive empty frames (false-negative averse per user plan).
     * Same hold for the moving flag (one frame of motion persists). */
    sn->ld2450_present = raw_present || s_prev_present;
    s_prev_present = raw_present;
    sn->ld2450_moving = raw_moving || s_prev_moving;
    s_prev_moving = raw_moving;
    sn->ld2450_connected = true;
    s_was_connected = true;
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
    /* Dead-radar watchdog (honest reporting): no valid frame for 5 s
     * means the radar is gone/unplugged. Report it disconnected and
     * drop the presence latch so a reconnect debounces from scratch. */
    if (s_last_frame_us != 0 &&
        esp_timer_get_time() - s_last_frame_us > 5000000LL) {
        /* Log the connected->disconnected EDGE only (once per dropout),
         * not on every poll while it stays gone. */
        if (s_was_connected) {
            ESP_LOGW(TAG, "radar silent 5 s — LD2450 disconnected");
        }
        s_was_connected = false;
        sn->ld2450_connected = false;
        sn->ld2450_present = false;
        sn->ld2450_moving = false;
        s_prev_present = false;
        s_prev_moving = false;
    }

    /* 512 B sizing: the LD2450 streams 30-byte frames ~10x/s =
     * ~300 B/s (the 256000-baud link could carry ~25.6 kB/s, but the
     * sensor only sends the periodic frames). At the 1 Hz sensor-task
     * poll that is ~300 bytes per poll: 512 B covers ~1.7 s of data
     * and, with the 1024-byte UART driver ring in front, absorbs
     * burst/poll jitter. The old 64-byte cap starved the drain, the
     * ring overflowed after ~3 s and frame sync was lost for good. */
    static uint8_t buf[512];
    static size_t have;

    /* Drain everything available in one pass, in <=128-byte chunks. */
    uint8_t chunk[128];
    size_t rd = 0;
    while (have + rd < sizeof(buf)) {
        size_t room = sizeof(buf) - (have + rd);
        int n = uart_read_bytes(LD2450_UART, chunk,
                                (int)(room < sizeof(chunk) ? room
                                : sizeof(chunk)), 0);
        if (n <= 0) {
            break;
        }
        memcpy(buf + have + rd, chunk, (size_t)n);
        rd += (size_t)n;
    }
    have += rd;

    /* Scan for frames; resync on bad header. */
    size_t i = 0;
    while (have - i >= FRAME_LEN) {
        if (buf[i] == 0xAA && buf[i + 1] == 0xFF) {
            if (frame_valid(buf + i)) {
                s_last_frame_us = esp_timer_get_time();
            }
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
    /* Full buffer with nothing parsed = unsynced garbage: drop it all.
     * (Normally the scan above resyncs past garbage and the memmove
     * keeps only the last 29 bytes as a possible partial frame.) */
    if (i == 0 && have == sizeof(buf)) {
        have = 0;
    }
}
