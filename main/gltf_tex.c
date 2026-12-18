/*
 * gltf_tex.c — stb_image implementation unit + PNG -> RGB565 texture
 * cache for the glTF wallpaper (main/gltf_wallpaper.c).
 *
 * This is the ONLY compilation unit that defines STB_IMAGE_IMPLEMENTATION.
 * stb_image.h is vendored VERBATIM in third_party/stb/ (public domain /
 * MIT; exact upstream commit + sha256 documented in
 * third_party/stb/license.txt and main/CMakeLists.txt).
 *
 * Config (all documented stb knobs, no source edits):
 *   STBI_ONLY_PNG        the wallpaper only ever feeds GLB bufferView
 *                        bytes with mimeType image/png to the decoder;
 *                        every other format's code is compiled out to keep
 *                        the app image small (a non-PNG or corrupt image
 *                        fails the decode and the caller falls back to the
 *                        flat color chain).
 *   STBI_MALLOC /        routed through the wallpaper's PSRAM-first
 *   STBI_REALLOC_SIZED / policy (heap_caps_malloc MALLOC_CAP_SPIRAM |
 *   STBI_FREE            MALLOC_CAP_8BIT, malloc fallback) so even stb's
 *                        transient inflate window / row buffers stay out
 *                        of internal RAM; all of it is freed before the
 *                        bake returns.
 *
 * Decode contract (documented in private/gltf_tex.h): RGBA is requested
 * (alpha read but ignored — opaque pass), converted once to RGB565 with
 * the renderer's own quantization ((r&0xF8)<<8 | (g&0xFC)<<3 | b>>3), and
 * textures whose decoded RGBA would exceed 2 MB are box-averaged down by
 * an integer factor to <= 256 per side, with the reduction logged. The
 * factor is clamped to the SHORTER side (an extreme-aspect cap hit is
 * served with its long side at natural size instead of a zero-side
 * cache), and a degenerate zero-side result is refused outright.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>

#include <esp_log.h>
#include <esp_heap_caps.h>

#include "gltf_tex.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_MALLOC(sz)                 wp_tex_malloc(sz)
#define STBI_REALLOC_SIZED(p, old, n)   wp_tex_realloc_sized(p, old, n)
#define STBI_FREE(p)                    free(p)

/* Forward declarations: the STBI_* macros above are expanded inside
 * stb_image.h, so the allocators must be known before the include.
 * Definitions below, right after the allocator-policy section. */
static void *wp_tex_malloc(size_t n);
static void *wp_tex_realloc_sized(void *p, size_t old_n, size_t new_n);

#include "stb_image.h"

static const char *TAG = "gltf_wp";

/* Decoded-RGBA budget above which the bake downsample engages (2 MB ==
 * 524288 texels). Matches the documented texture policy: all four
 * SU0303 textures decode to <= 256x256x4 = 256 KB and are untouched. */
#define WP_TEX_MAX_RGBA   (2u * 1024u * 1024u)
/* Downsampled cap: <= 256 per side (65,536 texels = 128 KB RGB565). */
#define WP_TEX_MAX_SIDE   256

/* ---- PSRAM-first allocator, shared by stb and the cache itself ------- */

static void *wp_tex_malloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        p = malloc(n);
    }
    return p;
}

/* stb realloc semantics: keep the old block untouched and return NULL
 * on failure (stb then aborts the decode gracefully). stb also uses
 * this as its FIRST allocation (p == NULL, old_n == 0) — memcpy(NULL)
 * is UB even for size 0 (UBSan flags it), so the copy is guarded. */
static void *wp_tex_realloc_sized(void *p, size_t old_n, size_t new_n)
{
    void *q = wp_tex_malloc(new_n);
    if (q) {
        if (old_n != 0) {
            memcpy(q, p, old_n < new_n ? old_n : new_n);
        }
        free(p);
    }
    return q;
}

/* ---- decode + RGB565 cache -------------------------------------------- */

void wp_tex_free(wp_tex_t *t)
{
    if (t) {
        free(t->px);
        memset(t, 0, sizeof(*t));
    }
}

int wp_tex_decode(const uint8_t *data, size_t len, wp_tex_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!data || len == 0) {
        return -1;
    }

    int w = 0, h = 0, comp = 0;
    /* desired_channels = 4: forces RGBA (PNGs without alpha get 255);
     * the alpha byte is dropped by the RGB565 conversion below. */
    stbi_uc *rgba = stbi_load_from_memory(data, (int)len, &w, &h, &comp, 4);
    if (!rgba) {
        ESP_LOGE(TAG, "stb_image decode failed (%u bytes): %s",
                 (unsigned)len, stbi_failure_reason());
        return -1;
    }
    if (w <= 0 || h <= 0) {
        STBI_FREE(rgba);
        return -1;
    }

    /* Downsample cap: a texture whose DECODED RGBA exceeds 2 MB is
     * box-averaged down by an integer factor so both sides are <= 256.
     * The average rounds half-up per channel. (All current assets decode
     * under the cap; the path exists so a large uploaded texture can
     * still be served instead of falling back to flat color.) */
    int f = 1;
    if ((unsigned)w * (unsigned)h * 4u > WP_TEX_MAX_RGBA) {
        f = (w + WP_TEX_MAX_SIDE - 1) / WP_TEX_MAX_SIDE;
        {
            int fh = (h + WP_TEX_MAX_SIDE - 1) / WP_TEX_MAX_SIDE;
            if (fh > f) {
                f = fh;
            }
        }
        /* D1 (mutation-audit crash class): an extreme-aspect cap hit
         * (e.g. a valid 524289x1 PNG — 2097156 bytes RGBA) drives f
         * past the SHORT side; w/f or h/f then integer-divides to 0,
         * the cache allocates ZERO bytes, the decode still reports
         * success, and the fill's wp_texel() hands back n-1 = -1 for
         * the zero side -> tex->px reads far out of bounds (ASan
         * heap-buffer-overflow). A reduction factor can never exceed
         * the shorter side: box-averaging by more would fold that side
         * below one texel. Clamp so BOTH output sides stay >= 1; the
         * long side then keeps its natural size (the 524289x1 cap hit
         * is served as a 1-pixel-tall cache). No-op for every
         * non-extreme aspect (f <= min(w,h) there already). */
        if (f > w) {
            f = w;
        }
        if (f > h) {
            f = h;
        }
        ESP_LOGW(TAG, "texture %dx%d exceeds the %u-byte RGBA cap: "
                 "box-averaging down by %dx%d -> %dx%d",
                 w, h, WP_TEX_MAX_RGBA, f, f, w / f, h / f);
    }
    const int ow = w / f, oh = h / f;

    /* D1 belt-and-suspenders: with the clamp above, ow and oh are both
     * >= 1 for any w,h >= 1 — but a degenerate zero-side cache must
     * never reach the renderer. Refuse the texture (the caller falls
     * back to the flat color chain), same style as the decode failure
     * above. */
    if (ow <= 0 || oh <= 0) {
        ESP_LOGE(TAG, "texture %dx%d reduces to a degenerate %dx%d "
                 "cache; refusing", w, h, ow, oh);
        STBI_FREE(rgba);
        return -1;
    }

    out->px = wp_tex_malloc((size_t)ow * (size_t)oh * sizeof(uint16_t));
    if (!out->px) {
        ESP_LOGE(TAG, "texture cache (%dx%d RGB565): no mem", ow, oh);
        STBI_FREE(rgba);
        return -1;
    }

    for (int oy = 0; oy < oh; oy++) {
        for (int ox = 0; ox < ow; ox++) {
            unsigned sr = 0, sg = 0, sb = 0;
            unsigned cnt = 0;
            for (int iy = 0; iy < f; iy++) {
                const int sy = oy * f + iy;
                if (sy >= h) {
                    break;
                }
                for (int ix = 0; ix < f; ix++) {
                    const int sx = ox * f + ix;
                    if (sx >= w) {
                        break;
                    }
                    const stbi_uc *p = &rgba[((size_t)sy * w + sx) * 4];
                    sr += p[0];
                    sg += p[1];
                    sb += p[2];
                    cnt++;
                }
            }
            unsigned r = (sr + cnt / 2) / cnt;
            unsigned g = (sg + cnt / 2) / cnt;
            unsigned b = (sb + cnt / 2) / cnt;
            out->px[(size_t)oy * ow + ox] = (uint16_t)(
                ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
        }
    }

    out->w = ow;
    out->h = oh;
    out->src_w = w;
    out->src_h = h;
    out->reduced = f > 1 ? 1 : 0;
    STBI_FREE(rgba);
    return 0;
}
