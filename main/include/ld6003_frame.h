/*
 * ld6003_frame.h — LD6003 0x55AA frame codec, pure (no UART/IDF deps):
 * the driver (ld6003.c), the sim (sensors_sim.c), the stress harness
 * and the host unit test all call this one parser.
 *
 * SPDX-License-Identifier: GPL-3.0
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LD6003_VITAL_TYPE  0x30
#define LD6003_PAYLOAD_MIN 32    /* vital payload size (owner's capture) */
#define LD6003_FRAME_MAX   128

typedef struct {
    uint8_t  hr_bpm;       /* payload[6] */
    uint8_t  breath_rpm;   /* payload[7] — no clock_sensors_t field: unused */
    bool     present;      /* payload[8] != 0 */
    uint16_t dist_cm;      /* payload[10..11], big-endian */
} ld6003_vital_t;

/* Byte-accumulate state (the owner example's frame[]/idx). */
typedef struct {
    uint8_t buf[LD6003_FRAME_MAX];
    size_t  idx;
} ld6003_rx_t;

/* Big-endian sum16 checksum (owner's calc_checksum). */
uint16_t ld6003_sum16(const uint8_t *buf, size_t len);

/* Parse one complete frame; false = not a valid vital frame. */
bool ld6003_parse_frame(const uint8_t *frame, size_t len, ld6003_vital_t *out);

/* Build a vital frame (returns total length, 0 on no room). */
size_t ld6003_build_vital_frame(uint8_t *out, size_t cap, const uint8_t dev_id[6],
                                uint8_t hr_bpm, uint8_t breath_rpm,
                                bool present, uint16_t dist_cm);

/* Feed one UART byte; true when a valid vital frame just completed.
 * Resync: 0x55 at idx 1 restarts the header (owner's edge case). */
bool ld6003_feed_byte(ld6003_rx_t *rx, uint8_t b, ld6003_vital_t *out);
