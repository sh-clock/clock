/*
 * bus_proto.c — frame encode/parse + CRC-32 (IEEE, reflected, poly
 * 0xEDB88320) for the P4<->C61 UART RPC. Pure C, no dynamic allocation,
 * runs on all three targets and in host-side unit tests.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>

#include "bus_proto.h"

uint32_t bus_crc32(const uint8_t *data, size_t len)
{
    /* Table-free bitwise implementation: short frames, cheap on all
     * targets; avoids a 1KiB table in .rodata. Same result as zlib's
     * crc32(0, data, len) with init pre/post-inverted handling. */
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

size_t bus_frame_encode(uint8_t type, const uint8_t *body, uint16_t len, uint8_t *out)
{
    /* Layout (bus_proto.h): magic(2) | ver | type | len(2) | body | crc(4).
     * Header is 6 bytes; body starts at offset 6; CRC covers header+body
     * and sits AFTER the body. BUS_FRAME_OVERHEAD = 6 header + 4 crc. */
    out[0] = BUS_MAGIC0;
    out[1] = BUS_MAGIC1;
    out[2] = BUS_VERSION;
    out[3] = type;
    out[4] = (uint8_t)(len & 0xFF);
    out[5] = (uint8_t)(len >> 8);
    if (len && body) {
        for (uint16_t i = 0; i < len; i++) {
            out[6 + i] = body[i];
        }
    }
    uint32_t crc = bus_crc32(out, 6 + (size_t)len);
    out[6 + len]     = (uint8_t)(crc & 0xFF);
    out[7 + len]     = (uint8_t)((crc >> 8) & 0xFF);
    out[8 + len]     = (uint8_t)((crc >> 16) & 0xFF);
    out[9 + len]     = (uint8_t)((crc >> 24) & 0xFF);
    return BUS_FRAME_OVERHEAD + (size_t)len;
}

int bus_frame_parse(const uint8_t *buf, size_t buf_len, bus_frame_t *out)
{
    if (buf_len < BUS_FRAME_OVERHEAD) {
        return 0;
    }
    if (buf[0] != BUS_MAGIC0 || buf[1] != BUS_MAGIC1) {
        return -1;
    }
    if (buf[2] != BUS_VERSION) {
        return -1;
    }
    uint16_t len = (uint16_t)buf[4] | ((uint16_t)buf[5] << 8);
    size_t total = BUS_FRAME_OVERHEAD + (size_t)len;
    if (buf_len < total) {
        return 0;
    }
    uint32_t want = (uint32_t)buf[6 + len]
                 | ((uint32_t)buf[7 + len] << 8)
                 | ((uint32_t)buf[8 + len] << 16)
                 | ((uint32_t)buf[9 + len] << 24);
    if (bus_crc32(buf, 6 + (size_t)len) != want) {
        return -1;
    }
    out->type = buf[3];
    out->len = len;
    out->body = buf + 6;   /* body starts right after the 6-byte header */
    return (int)total;
}

/* --- v5.3 setup TLVs (pure framing; see bus_proto.h) -------------------- */

size_t bus_setup_tlv_encode(uint8_t type, const uint8_t *value,
                            uint8_t value_len, uint8_t *out, size_t cap)
{
    /* type u8 | len u8 | value[len] — the length byte caps a TLV at 255
     * value bytes, which covers the sealed wifi blobs (max 92). */
    if (!out || cap < (size_t)value_len + 2) {
        return 0;
    }
    out[0] = type;
    out[1] = value_len;
    if (value_len) {
        memcpy(out + 2, value, value_len);
    }
    return (size_t)value_len + 2;
}

int bus_setup_tlv_next(const uint8_t *buf, size_t len, size_t *off,
                       uint8_t *type, const uint8_t **value,
                       uint8_t *value_len)
{
    if (!buf || !off || !type || !value || !value_len || *off >= len) {
        return -1;
    }
    if (len - *off < 2) {
        return -1;   /* truncated header */
    }
    uint8_t t = buf[*off];
    uint8_t vl = buf[*off + 1];
    if ((size_t)vl > len - *off - 2) {
        return -1;   /* value runs past the end of the stream */
    }
    *type = t;
    *value_len = vl;
    *value = buf + *off + 2;
    *off += 2 + (size_t)vl;
    return 0;
}
