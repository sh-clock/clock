/*
 * ld6003_frame.c — LD6003 0x55AA frame codec, pure (no UART/IDF deps).
 * Protocol per the owner's working example: 55 AA | type | payload_len |
 * payload | sum16 big-endian over every byte before the checksum.
 * Vital (type 0x30): payload[0..5]=dev id, [6]=HR bpm, [7]=breath/min,
 * [8]=presence, [10..11]=dist cm big-endian.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>

#include "ld6003_frame.h"

uint16_t ld6003_sum16(const uint8_t *buf, size_t len)
{
    uint16_t sum = 0;
    for (size_t i = 0; i < len; i++) {
        sum += buf[i];
    }
    return sum;
}

bool ld6003_parse_frame(const uint8_t *frame, size_t len, ld6003_vital_t *out)
{
    if (!frame || !out || len < 4) {
        return false;
    }
    if (frame[0] != 0x55 || frame[1] != 0xAA ||
        frame[2] != LD6003_VITAL_TYPE) {
        return false;
    }
    uint8_t payload_len = frame[3];
    size_t total = 4u + payload_len + 2u;
    if (len != total || total > LD6003_FRAME_MAX ||
        payload_len < LD6003_PAYLOAD_MIN) {
        return false;
    }
    uint16_t want = ((uint16_t)frame[total - 2] << 8) | frame[total - 1];
    if (want != ld6003_sum16(frame, total - 2)) {
        return false;
    }
    out->hr_bpm = frame[4 + 6];
    out->breath_rpm = frame[4 + 7];
    out->present = frame[4 + 8] != 0;
    out->dist_cm = ((uint16_t)frame[4 + 10] << 8) | frame[4 + 11];
    return true;
}

size_t ld6003_build_vital_frame(uint8_t *out, size_t cap, const uint8_t dev_id[6],
                                uint8_t hr_bpm, uint8_t breath_rpm,
                                bool present, uint16_t dist_cm)
{
    const size_t total = 4u + LD6003_PAYLOAD_MIN + 2u;   /* 38 */
    if (!out || cap < total) {
        return 0;
    }
    out[0] = 0x55;
    out[1] = 0xAA;
    out[2] = LD6003_VITAL_TYPE;
    out[3] = LD6003_PAYLOAD_MIN;
    memset(out + 4, 0, LD6003_PAYLOAD_MIN);
    if (dev_id) {
        memcpy(out + 4, dev_id, 6);
    }
    out[4 + 6] = hr_bpm;
    out[4 + 7] = breath_rpm;
    out[4 + 8] = present ? 1 : 0;
    out[4 + 10] = (uint8_t)(dist_cm >> 8);
    out[4 + 11] = (uint8_t)dist_cm;
    uint16_t sum = ld6003_sum16(out, total - 2);
    out[total - 2] = (uint8_t)(sum >> 8);
    out[total - 1] = (uint8_t)sum;
    return total;
}

/* The owner example's frame[]/idx loop, including the resync edge:
 * a byte that is not 0xAA at idx 1 restarts (0x55 keeps idx=1). */
bool ld6003_feed_byte(ld6003_rx_t *rx, uint8_t b, ld6003_vital_t *out)
{
    if (!rx || !out) {
        return false;
    }
    if (rx->idx == 0 && b != 0x55) {
        return false;
    }
    if (rx->idx == 1 && b != 0xAA) {
        rx->idx = (b == 0x55) ? 1 : 0;
        return false;
    }
    rx->buf[rx->idx++] = b;
    if (rx->idx < 4) {
        return false;
    }
    size_t total = 4u + rx->buf[3] + 2u;
    if (total > sizeof(rx->buf)) {
        rx->idx = 0;    /* impossible length: restart */
        return false;
    }
    if (rx->idx != total) {
        return false;
    }
    rx->idx = 0;
    return ld6003_parse_frame(rx->buf, total, out);
}
