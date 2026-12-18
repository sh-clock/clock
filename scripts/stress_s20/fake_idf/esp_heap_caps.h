/* esp_heap_caps.h — stress_s20 host fake: one host heap + PSRAM
 * accounting (same contract as scripts/wp_render/fake). The GLB bake
 * and RGB565 texture cache allocate through here exactly like on
 * target (MALLOC_CAP_SPIRAM).
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MALLOC_CAP_SPIRAM (1 << 12)
#define MALLOC_CAP_8BIT   (1 << 10)
#define MALLOC_CAP_DMA    (1 << 9)
#define MALLOC_CAP_INTERNAL (1 << 8)

void *heap_caps_malloc(size_t size, uint32_t caps);
void *heap_caps_calloc(size_t n, size_t size, uint32_t caps);
void *heap_caps_realloc(void *p, size_t size, uint32_t caps);
void heap_caps_free(void *p);
#define heap_caps_free(p) free(p)

size_t stress_host_psram_total(void);
size_t stress_host_psram_peak(void);

#ifdef __cplusplus
}
#endif
