#pragma once
/*
 * gltf_tex.h — private API of the glTF wallpaper texture cache (PNG ->
 * RGB565 decode via vendored stb_image.h, see main/gltf_tex.c).
 *
 * A wp_tex_t owns one decoded image: an RGB565 texel array (PSRAM-first
 * allocation, see wp_tex_decode) plus its dimensions. The wallpaper baker
 * (main/gltf_wallpaper.c) decodes each unique GLB image ONCE at bake time
 * and binds primitives to cache entries through their material's
 * baseColorTexture; the rasterizer samples the cache nearest-neighbor.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stddef.h>
#include <stdint.h>

/* One decoded texture: RGB565 texels (row-major, top-left origin as in
 * glTF TEXCOORD semantics). px == NULL when the entry is unused. */
typedef struct {
    uint16_t *px;       /* PSRAM-first, w*h entries */
    int w, h;
    int reduced;        /* 1 = box-averaged down at decode (see below) */
    int src_w, src_h;   /* pre-reduction dimensions (== w,h when !reduced) */
} wp_tex_t;

/* Decode an embedded PNG (the exact bufferView bytes of the GLB) into an
 * RGB565 cache entry. RGBA is requested internally; the ALPHA channel is
 * read but IGNORED by the conversion (the wallpaper pass is opaque — glTF
 * alphaMode BLEND materials render their RGB, a documented simplification).
 * Textures whose decoded RGBA would exceed WP_TEX_MAX_RGBA bytes are
 * box-averaged down (integer factor, <= 256 per side) and the reduction is
 * logged; out->reduced/src_w/src_h record it.
 * Memory policy: every allocation (stb's working buffers included) is
 * PSRAM-first, internal-RAM fallback; failures return -1 and the caller
 * falls back to the flat color chain.
 * Returns 0 on success (caller owns out->px — wp_tex_free it).
 */
int wp_tex_decode(const uint8_t *data, size_t len, wp_tex_t *out);

/* Release a cache entry (no-op for a zeroed/failed one). */
void wp_tex_free(wp_tex_t *t);
