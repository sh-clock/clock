#pragma once
/*
 * ws_frame.h — WS frame helpers (§10).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t kind;
    uint32_t ts;
    uint8_t pt[512];
    size_t pt_len;
} ws_frame_t;

size_t ws_frame_build(uint8_t kind, uint32_t ts, const uint8_t *pt, size_t pt_len,
                      uint8_t *out, size_t cap);
int ws_frame_parse(const uint8_t *buf, size_t len, ws_frame_t *out);

#ifdef __cplusplus
}
#endif
