#pragma once
/*
 * fake/lvgl.h — host harness shim for <lvgl.h>.
 *
 * NOT a mini-LVGL: only what main/gltf_wallpaper.c (and its header)
 * touch, with the EXACT lv_image_dsc_t / lv_image_header_t layout of
 * LVGL 9.6.0 (see lv_image_dsc.h / lv_color.h of that version — layout
 * re-verified against the 9.6.0 sources when this harness was rebuilt):
 * the descriptor the renderer fills must be byte-compatible with the
 * one the real UI's lv_image reads on target.
 *
 * SPDX-License-Identifier: GPL-3.0
 */
#include <stdint.h>
#include <stddef.h>

/* lv_color_format_t — only the values the wallpaper uses (9.6.0: 0x12). */
typedef enum {
    LV_COLOR_FORMAT_RGB565 = 0x12,
} lv_color_format_t;

#define LV_IMAGE_HEADER_MAGIC (0x19)   /* "9 means lvgl version 9" */

/* Little-endian layout of LVGL 9.6.0 (LV_BIG_ENDIAN_SYSTEM == 0). */
typedef struct {
    uint32_t magic: 8;          /**< Must be LV_IMAGE_HEADER_MAGIC */
    uint32_t cf : 8;            /**< Color format: LV_COLOR_FORMAT_... */
    uint32_t flags: 16;         /**< Image flags, see lv_image_flags_t */
    uint32_t w: 16;
    uint32_t h: 16;
    uint32_t stride: 16;        /**< Number of bytes in a row */
    uint32_t reserved_2: 16;    /**< Reserved to be used later */
} lv_image_header_t;

typedef struct {
    lv_image_header_t header;   /**< A header describing the basics of the image */
    uint32_t data_size;         /**< Size of the image in bytes */
    const uint8_t *data;        /**< Pointer to the data of the image */
    const void *reserved;       /**< Same size as lv_draw_buf_t */
    const void *reserved_2;     /**< Same size as lv_draw_buf_t */
} lv_image_dsc_t;

/* Layout proof (LP64 host; on the 32-bit target only the pointer
 * members shrink, the header itself is identical). */
_Static_assert(sizeof(lv_image_header_t) == 12, "lv_image_header_t is 12 bytes");
_Static_assert(sizeof(lv_image_dsc_t) == 40, "lv_image_dsc_t is 40 bytes on LP64");
_Static_assert(offsetof(lv_image_dsc_t, header) == 0, "header first");
_Static_assert(offsetof(lv_image_dsc_t, data_size) == 12, "data_size at 12");
_Static_assert(offsetof(lv_image_dsc_t, data) == 16, "data at 16");

/* Opaque object; the harness passes a sentinel address through
 * gltf_wallpaper_attach() exactly like ui_clock_face.c passes its
 * lv_image widget pointer. */
typedef struct _lv_obj_t lv_obj_t;

/* lv_obj_invalidate() is the ONLY LVGL call the render task makes
 * (under display_lock()); the stub records it so the harness can
 * assert the gating: exactly one invalidate per rendered frame and
 * none while detached / not in ACTIVE. */
void lv_obj_invalidate(lv_obj_t *obj);
extern int wp_host_invalidate_count;       /* calls so far */
extern lv_obj_t *wp_host_invalidate_last;  /* last invalidated object */
