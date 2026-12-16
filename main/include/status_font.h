#pragma once
/*
 * status_font.h — 5x8 ASCII font, SSD1306 page-byte layout (bit0 = top).
 * Classic public-domain 5x7 LCD glyph columns, 8th row blank.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns 5 column bytes for ASCII c (0x20..0x7E; other -> '?'). */
const uint8_t *status_font_glyph(char c);

#ifdef __cplusplus
}
#endif
