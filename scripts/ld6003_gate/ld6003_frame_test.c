/*
 * ld6003_frame_test.c — host unit test for the REAL main/ld6003_frame.c
 * codec, pinned to the owner's WORKING example (ld6003_user_example.c,
 * originally upload/main.c, session 34): every vector below transcribes
 * that example — frame layout 55 AA | type | payload_len | payload |
 * sum16 big-endian, vital type 0x30, and the capture values named in its
 * comments (device ID B8 5B 07 40 07 78, HR 0x49 = 73 BPM,
 * breath 0x0C = 12/min). Session 34's 10-case functional proof lived in
 * scratch /tmp only; this commits it with the owner's real bytes.
 *
 * Checksum constants below are hand-computed (sum of the pre-checksum
 * bytes), NOT derived by calling the codec — an arithmetic regression in
 * ld6003_sum16 cannot hide behind a tautology.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ld6003_frame.h"

static int fails;
#define CHECK(cond) do { \
    if (!(cond)) { \
        fails++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* Owner's capture, present, 100 cm: 55 AA 30 20 | B8 5B 07 40 07 78 |
 * 49 0C 01 00 00 64 | 20 zero pad | sum16 03 E2 (hand-summed 0x03E2). */
static const uint8_t owner_present[38] = {
    0x55,0xAA,0x30,0x20, 0xB8,0x5B,0x07,0x40,0x07,0x78,
    0x49,0x0C,0x01,0x00,0x00,0x64,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0x03,0xE2,
};
/* Same capture, absent (payload[8]=0): sum16 03 E1. */
static const uint8_t owner_absent[38] = {
    0x55,0xAA,0x30,0x20, 0xB8,0x5B,0x07,0x40,0x07,0x78,
    0x49,0x0C,0x00,0x00,0x00,0x64,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0x03,0xE1,
};
/* Valid-checksum NON-vital frame (type 0x21): the example consumes it
 * silently (its `frame[2] == 0x30` gate) — no vital output. */
static const uint8_t other_type[38] = {
    0x55,0xAA,0x21,0x20, 0xB8,0x5B,0x07,0x40,0x07,0x78,
    0x49,0x0C,0x01,0x00,0x00,0x64,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0x03,0xD3,
};
/* Valid-checksum vital frame with payload_len 31 (< 32): the example's
 * handle_vital_frame returns early — ignored. */
static const uint8_t short_payload[37] = {
    0x55,0xAA,0x30,0x1F, 0xB8,0x5B,0x07,0x40,0x07,0x78,
    0x49,0x0C,0x01,0x00,0x00,0x64,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0x03,0xE1,
};

static bool feed_all(const uint8_t *b, size_t n, ld6003_vital_t *v)
{
    ld6003_rx_t rx = {0};
    bool got = false;
    for (size_t i = 0; i < n; i++) {
        if (ld6003_feed_byte(&rx, b[i], v)) {
            got = true;
        }
    }
    return got;
}

static size_t count_trues(const uint8_t *b, size_t n, ld6003_vital_t *v,
                          ld6003_rx_t *rx)
{
    size_t trues = 0;
    for (size_t i = 0; i < n; i++) {
        if (ld6003_feed_byte(rx, b[i], v)) {
            trues++;
        }
    }
    return trues;
}

int main(void)
{
    /* 1) owner's capture frame: one vital, values at the example's
     * offsets — HR bpm, breath/min, presence, dist cm big-endian. */
    ld6003_vital_t v;
    CHECK(feed_all(owner_present, sizeof(owner_present), &v));
    CHECK(v.hr_bpm == 73);
    CHECK(v.breath_rpm == 12);
    CHECK(v.present);
    CHECK(v.dist_cm == 100);

    /* 2) whole-frame parse + INDEPENDENT checksum constant. */
    CHECK(ld6003_parse_frame(owner_present, sizeof(owner_present), &v));
    CHECK(v.hr_bpm == 73 && v.breath_rpm == 12 && v.present && v.dist_cm == 100);
    CHECK(ld6003_sum16(owner_present, 36) == 0x03E2);

    /* 3) absent person: payload[8]==0 -> present=false (the example's
     * "Presence: NO | HR: --" branch). */
    CHECK(feed_all(owner_absent, sizeof(owner_absent), &v));
    CHECK(!v.present);
    CHECK(v.hr_bpm == 73);   /* byte still decoded; display gating is
                              * the driver's hr_valid, per the example
                              * showing "--" only in its print. */

    /* 4) corrupt checksum -> the frame is dropped (all bytes false). */
    uint8_t bad[38];
    memcpy(bad, owner_present, sizeof(bad));
    bad[37] ^= 0xFF;
    CHECK(!feed_all(bad, sizeof(bad), &v));

    /* 5) non-0x30 type with a VALID checksum: consumed, no vital. */
    CHECK(!feed_all(other_type, sizeof(other_type), &v));

    /* 6) short payload (31 < 32) with a valid checksum: ignored. */
    CHECK(!feed_all(short_payload, sizeof(short_payload), &v));

    /* 7) the owner's resync edge: 0x55 as the SECOND byte keeps the
     * header alive (example: idx = (byte == 0x55) ? 1 : 0). */
    {
        ld6003_rx_t rx = {0};
        uint8_t pre[3] = { 0x55, 0x55, 0xAA };
        CHECK(count_trues(pre, sizeof(pre), &v, &rx) == 0);
        CHECK(rx.idx == 2);
        CHECK(count_trues(owner_present + 2, sizeof(owner_present) - 2,
                          &v, &rx) == 1);
        CHECK(v.hr_bpm == 73 && v.present);
    }

    /* 8) leading garbage before a clean header: ignored. */
    {
        ld6003_rx_t rx = {0};
        uint8_t junk[4] = { 0x12, 0x34, 0xAA, 0x00 };
        CHECK(count_trues(junk, sizeof(junk), &v, &rx) == 0);
        CHECK(count_trues(owner_present, sizeof(owner_present), &v, &rx) == 1);
    }

    /* 9) over-length (total 134 > 128): codec resets, next frame lives
     * (example: total_len > sizeof(frame) -> idx = 0). */
    {
        ld6003_rx_t rx = {0};
        uint8_t over[4] = { 0x55, 0xAA, 0x30, 0x80 };
        CHECK(count_trues(over, sizeof(over), &v, &rx) == 0);
        CHECK(rx.idx == 0);
        CHECK(count_trues(owner_present, sizeof(owner_present), &v, &rx) == 1);
    }

    /* 10) mid-frame desync swallows the next complete frame — the
     * OWNER's exact semantics (session 34 kept verbatim): the truncated
     * frame accumulates the follow-up frame's bytes as payload, fails
     * its checksum, and the follow-up's tail is not a header. The frame
     * AFTER that recovers. */
    {
        ld6003_rx_t rx = {0};
        CHECK(count_trues(owner_present, 16, &v, &rx) == 0);   /* header + 12 payload */
        CHECK(count_trues(owner_present, sizeof(owner_present), &v, &rx) == 0);
        CHECK(count_trues(owner_present, sizeof(owner_present), &v, &rx) == 1);
        CHECK(v.hr_bpm == 73 && v.present && v.dist_cm == 100);
    }

    /* 11) builder parity with the owner's wire format: the built frame
     * is byte-for-byte the capture vector (not merely self-consistent). */
    {
        uint8_t out[64];
        size_t n = ld6003_build_vital_frame(out, sizeof(out),
                                            owner_present + 4,
                                            73, 12, true, 100);
        CHECK(n == 38);
        CHECK(memcmp(out, owner_present, 38) == 0);
        /* no room -> 0 */
        CHECK(ld6003_build_vital_frame(out, 37, owner_present + 4,
                                       73, 12, true, 100) == 0);
    }

    /* 12) parse robustness: NULL/short/garbage rejected. */
    CHECK(!ld6003_parse_frame(NULL, 38, &v));
    CHECK(!ld6003_parse_frame(owner_present, 3, &v));
    CHECK(!ld6003_parse_frame(owner_present, 37, &v));   /* len != total */

    printf("ld6003 frame test: %s (%d failure%s)\n",
           fails ? "FAIL" : "PASS", fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
