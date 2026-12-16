#pragma once
/*
 * fake/esp_heap_caps.h — host harness shim for <esp_heap_caps.h>:
 * heap_caps_malloc(size, MALLOC_CAP_SPIRAM) is plain malloc + PSRAM
 * accounting (bytes requested / peak), so the harness can report the
 * same allocation profile the on-target bake performs in PSRAM.
 *
 * SPDX-License-Identifier: GPL-3.0
 */
#include <stddef.h>
#include <stdint.h>

#define MALLOC_CAP_SPIRAM (1 << 0)   /* host: any heap */
#define MALLOC_CAP_INTERNAL (1 << 1)
#define MALLOC_CAP_8BIT (1 << 2)     /* byte-addressable (PSRAM always) */
#define MALLOC_CAP_DEFAULT MALLOC_CAP_INTERNAL

/* Host accounting (implemented in wp_render_harness.c). */
size_t wp_host_psram_total(void);    /* cumulative SPIRAM-capped bytes */
size_t wp_host_psram_peak(void);     /* peak live bytes */

/* Fake IDF API. */
void *heap_caps_malloc(size_t size, uint32_t caps);
