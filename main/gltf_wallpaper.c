/*
 * gltf_wallpaper.c — live software-rendered glTF game-room wallpaper
 * (ACTIVE power mode only; every other mode keeps the pure black
 * background, see ui_clock_face.c).
 *
 * Pipeline:
 *   boot/build_face()  -> gltf_wallpaper_init(): parse the GLB embedded
 *                         via CMake EMBED_FILES (_binary_*_glb_*; the
 *                         room scene or the SU0303 test asset, selected
 *                         by CLOCK_GLT_ASSET) with cgltf into PSRAM
 *                         arrays (positions, colors, UVs, flattened
 *                         indices), decode every material's
 *                         baseColorTexture PNG ONCE into an RGB565
 *                         texture cache (stb_image via main/gltf_tex.c),
 *                         compute per-face normals and resolve flat
 *                         lambert shading ONCE per triangle (static
 *                         scene + static light), then spawn the
 *                         low-priority 2 fps "gltf_wp" task.
 *   gltf_wp_task       -> while an lv_image is attached and the mode is
 *                         CLOCK_MODE_ACTIVE: gltf_wallpaper_step() into
 *                         the 200x120 RGB565 PSRAM framebuffer, then
 *                         display_lock(); lv_obj_invalidate(img);
 *                         display_unlock(). Otherwise idle.
 *
 * Renderer (validated against a Python port of the same math):
 *   camera  orbits (r = 1.25 m, y = 1.6 m) around the room, looking at
 *            (0, 0.62, 0); angle = esp_timer_get_time() % 20 s, 68 deg
 *            vertical perspective.
 *   culling  backface by the signed screen-space area (glTF CCW fronts
 *            give a negative area in y-down screen space here), plus a
 *            near-plane CLIP: triangles straddling z = WP_NEAR are
 *            Sutherland–Hodgman clipped in view space (the camera
 *            orbits INSIDE the room, so wall triangles routinely cross
 *            the near plane) — never dropped whole.
 *   order    painter's sort, far -> near by mean view depth.
 *   fill     pure integer fixed-point (16.16) edge stepping with int64
 *            accumulators — no per-pixel float math for the geometry;
 *            sample points are integer pixel coords, shared edges may
 *            double-draw (opaque, harmless) but never gap. TEXTURED
 *            triangles interpolate u,v per pixel from the SAME exact
 *            int64 edge accumulators (barycentric weights, recomputed
 *            fresh each pixel — no incremental drift), wrap them per
 *            the glTF sampler (default REPEAT), and sample the RGB565
 *            cache nearest-neighbor (the SU0303 samplers themselves
 *            declare NEAREST); the texel is multiplied by the flat
 *            lambert shade of its triangle. NO bilinear filtering (CPU
 *            budget) and NO perspective correction (affine mapping —
 *            PSX-style; UVs are exact per pixel, the interpolation is
 *            screen-affine). Alpha is ignored (opaque wallpaper pass).
 *
 * Asset tolerance (needed by the SU0303 test asset; every rule below
 * is a NO-OP for room.glb, whose frames are bit-identical before and
 * after — verified by the scripts/wp_render host harness):
 *   nodes   mesh nodes nested under group nodes are walked depth-first
 *           (parents before children, document order). room.glb is a
 *           flat scene, so the order is unchanged.
 *   colors  glTF 2.0 §3.7.2.1 chain: baseColorFactor x COLOR_0 (per
 *           vertex; glTF default factor [1,1,1] makes it a pure
 *           COLOR_0); absent COLOR_0 the factor alone; absent both,
 *           white.
 *   tex     when the material has a pbrMetallicRoughness.
 *           baseColorTexture with TEXCOORD_0 (set index 0), the PNG is
 *           decoded at bake into an RGB565 cache (PSRAM-first, 2 MB
 *           RGBA cap with integer box downsample) and the primitive
 *           renders per-pixel texels x (lambert shade x baseColorFactor
 *           x COLOR_0) — the glTF base color formula. A texture that
 *           cannot be bound (mismatched mimeType, texcoord set != 0,
 *           decode failure) falls back to the color chain above and
 *           logs the reason.
 *   cap     over WP_MAX_TRIS baked triangles, keep the LARGEST by
 *           world-space area (area descending, face index ascending on
 *           ties — deterministic), logged with the kept-area coverage.
 *   frame   the camera is authored for room.glb; an asset whose bounds
 *           sit farther than the orbit radius from the look-at point
 *           (SU0303 is ~190 m away in its own world frame) would be
 *           entirely off-frustum, so it is recentered on the look-at
 *           point and uniformly scaled to a 1 m largest half-extent.
 *           room.glb's bounds contain the look-at point: no fit.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdlib.h>
#include <string.h>
#include <math.h>

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>
/* S29: the display-size pre-scale calls LVGL's SW transform directly.
 * Only the real LVGL component tree exposes these headers (its root is
 * on the include path of the product + stress builds); the wp_render
 * host harness compiles this file against a minimal fake lvgl.h that
 * has no src/ tree and never attaches an lv_image, so the pre-scale
 * compiles out there (WP_PRESCALE below). */
#if __has_include("src/draw/lv_draw_image_private.h")
#define WP_PRESCALE 1
/* lv_draw_sw_transform() lives in lv_draw_sw.h — LVGL 9.6.0 has NO
 * src/draw/sw/lv_draw_sw_transform.h (only the .c); the session-30
 * commit named the nonexistent header, which broke EVERY real-LVGL
 * compile of this file (P4 CI `idf.py build`, stress build) the moment
 * WP_PRESCALE activated — only the fake-LVGL host harnesses (GLT off,
 * guard never opens) still built. */
#include "src/draw/sw/lv_draw_sw.h"
#include "src/draw/lv_draw_image_private.h"
#endif

#include "gltf_wallpaper.h"
#include "gltf_tex.h"
#include "power_modes.h"
#include "display.h"

#if CONFIG_CLOCK_GLT_WALLPAPER

#define CGLTF_IMPLEMENTATION
#include "cgltf.h"

/* Embedded GLB (CMake EMBED_FILES assets/<asset>.glb): the SCFEFF
 * brighter test asset (default), the SU0303 test asset or the room
 * scene, per CLOCK_GLT_ASSET. */
#if CONFIG_CLOCK_GLT_ASSET_SCFEFF
extern const uint8_t wp_glb_start[] asm("_binary_scfeff_glb_start");
extern const uint8_t wp_glb_end[]   asm("_binary_scfeff_glb_end");
#elif CONFIG_CLOCK_GLT_ASSET_SU0303
extern const uint8_t wp_glb_start[] asm("_binary_su0303_glb_start");
extern const uint8_t wp_glb_end[]   asm("_binary_su0303_glb_end");
#else
extern const uint8_t wp_glb_start[] asm("_binary_room_glb_start");
extern const uint8_t wp_glb_end[]   asm("_binary_room_glb_end");
#endif

static const char *TAG = "gltf_wp";

/* ---- framebuffer + scene constants ----------------------------------- */

#define WP_W            200
#define WP_H            120
#define WP_MAX_TRIS     512     /* per-frame cap */
#define WP_MAX_TEX      16      /* unique decoded texture cache entries */
#define WP_NEAR         0.05f   /* m; near-plane clip distance */
#define WP_CAM_R        1.25f   /* orbit radius, m */
#define WP_CAM_Y        1.60f   /* eye height, m */
#define WP_TGT_Y        0.62f   /* look-at height, m */
/* Scene-fit also engages for absurd scene EXTENTS (not just when the
 * look-at point is outside the bounds): the rasterizer's 16.16 int64
 * products are audited safe for screen sizes up to ~9000 px; a scene
 * half-extent > 8 m projects focal*(8 m)/0.05 m ~ 24000 px from the
 * near plane and overflows the edge accumulators (fuzz case b6:
 * +-1e20 vertices with the look-at INSIDE the bounds — the old d2-only
 * trigger never fired). Post-fit the extent is 1 m, well inside. */
#define WP_FIT_MAX_EXTENT 8.0f
#define WP_FOV_DEG      68.0f   /* vertical FOV */
#define WP_ORBIT_US     20000000LL   /* one revolution per 20 s */
#define WP_AMBIENT      0.45f
#define WP_DIFFUSE      0.55f
/* Static light: overhead, slightly front-right (normalized in bake). */
#define WP_LIGHT_X      0.30f
#define WP_LIGHT_Y      0.85f
#define WP_LIGHT_Z      0.42f

/* 16.16 fixed point for the edge stepping. With the near-plane clip,
 * vertices ON the plane can project to ~±9000 px (~2^29.1 in 16.16);
 * worst-case products inside the edge functions reach ~2^60.3 — still
 * inside int64 range (audit-verified, scripts/audit_clock_verify.py). */
#define WP_FX_SHIFT     16
#define WP_FX_ONE       (1LL << WP_FX_SHIFT)

/* Texture wrap modes (glTF sampler wrapS/wrapT; the glTF DEFAULT is
 * REPEAT — cgltf fills it in when the sampler omits the field). */
enum {
    WP_WRAP_REPEAT = 0,     /* frac(t) — tiles */
    WP_WRAP_CLAMP  = 1,     /* clamp to edge */
    WP_WRAP_MIRROR = 2,     /* mirrored repeat */
};

/* Per-face texture binding byte: 0xFF = none, else
 *   bits 0..3  texture cache index (WP_MAX_TEX <= 16)
 *   bits 4..5  wrap mode of u (wrapS)
 *   bits 6..7  wrap mode of v (wrapT) */
#define WP_TB_NONE      0xFFu

/* Baked triangle: world-space verts + flat color + texture binding. */
typedef struct {
    float v[9];         /* x0,y0,z0, x1,y1,z1, x2,y2,z2 (world) */
    float uv[6];       /* u0,v0, u1,v1, u2,v2 (zeroed when untextured) */
    float shade[3];     /* per-channel lambert shade x baseColorFactor */
    uint16_t color;    /* flat RGB565 (untextured) / fallback color */
    uint16_t tex;      /* texture cache index or WP_TB_NONE */
    uint8_t wrap;      /* WP_WRAP_* of u | (of v << 2) */
} wp_tri_t;

/* Per-frame projected triangle (screen space, 16.16) for sorting/fill. */
typedef struct {
    int64_t x[3];
    int64_t y[3];
    float z;            /* mean view depth for the painter's sort */
    uint16_t color;     /* flat color (untextured triangles) */
    int16_t tex;        /* texture cache index or -1 */
    uint8_t wrap;       /* WP_WRAP_* of u | (of v << 2) */
    float u[3];         /* vertex UVs (clip-lerped when the tri crossed
                         * the near plane) */
    float v[3];
    float sh[3];        /* per-channel shade (lambert x factor) */
} wp_draw_t;

static bool s_inited;               /* init ran (idempotence latch) */
static bool s_ready;                /* parse + alloc + task succeeded */
static int s_tri_count;
static wp_tri_t *s_tris;            /* PSRAM, s_tri_count entries */
static wp_draw_t *s_draw;           /* PSRAM scratch, <= WP_MAX_TRIS */
static uint16_t *s_fb;             /* PSRAM framebuffer WP_W x WP_H */
static TaskHandle_t s_task;
static lv_obj_t *volatile s_img;    /* lv_image to invalidate (or NULL) */

/* Texture cache: decoded PNGs (RGB565, PSRAM-first), one entry per
 * unique GLB image bound through a material's baseColorTexture.
 * s_tex_img[i] is the GLB image index the entry was decoded from. */
static wp_tex_t s_tex[WP_MAX_TEX];
static int s_tex_img[WP_MAX_TEX];
static int s_tex_n;

/* Public descriptor (data filled in by init): src for the UI's lv_image. */
lv_image_dsc_t gltf_wallpaper_image_dsc;

/* ---- helpers ---------------------------------------------------------- */

/* PSRAM first, internal RAM fallback (S3 tester without PSRAM). */
static void *wp_alloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    if (!p) {
        p = malloc(n);
    }
    return p;
}

/* [0,1] clamp with NaN -> 0 (see wp_rgb565 for why the cast is guarded). */
static float wp_clamp01(float x)
{
    if (!(x >= 0.0f)) { return 0.0f; }
    if (x > 1.0f) { return 1.0f; }
    return x;
}

static uint16_t wp_rgb565(float r, float g, float b)
{
    /* Clamp to [0,1] first (NaN -> 0): a malformed COLOR_0 /
     * baseColorFactor value (NaN or 1e30) would otherwise hit the
     * (int)(x*255+0.5) cast out of int range — UB (UBSan
     * float-cast-overflow, fuzz cases b3/b4). Value-identical for
     * every legal input: in-range colors unchanged, >1 clamps to the
     * same 255 the old post-cast clamp produced, negatives to 0. */
    if (!(r >= 0.0f)) { r = 0.0f; }
    if (!(g >= 0.0f)) { g = 0.0f; }
    if (!(b >= 0.0f)) { b = 0.0f; }
    if (r > 1.0f) { r = 1.0f; }
    if (g > 1.0f) { g = 1.0f; }
    if (b > 1.0f) { b = 1.0f; }
    int ri = (int)(r * 255.0f + 0.5f);
    int gi = (int)(g * 255.0f + 0.5f);
    int bi = (int)(b * 255.0f + 0.5f);
    if (ri > 255) { ri = 255; }
    if (gi > 255) { gi = 255; }
    if (bi > 255) { bi = 255; }
    if (ri < 0) { ri = 0; }
    if (gi < 0) { gi = 0; }
    if (bi < 0) { bi = 0; }
    return (uint16_t)(((ri & 0xF8) << 8) | ((gi & 0xFC) << 3) | (bi >> 3));
}

static const cgltf_accessor *wp_find_attr(const cgltf_primitive *pr,
                                          cgltf_attribute_type type)
{
    for (cgltf_size i = 0; i < pr->attributes_count; i++) {
        if (pr->attributes[i].type == type) {
            return pr->attributes[i].data;
        }
    }
    return NULL;
}

/* ---- texture sampling (fill-time; the cache is baked by wp_bake_scene) */

/* Nearest texel coordinate for interpolated UV coordinate t under the
 * given wrap mode. REPEAT (the glTF default) and MIRROR map t into
 * [0,1) first; CLAMP clamps the raw texel index. The final clamp
 * guards the float edge where frac() rounds to exactly 1.0 (a t within
 * one float-ulp of an integer boundary maps to the neighboring texel
 * instead of wrapping — invisible, and it can never index OOB). */
static int wp_texel(float t, int n, int mode)
{
    /* Degenerate side (n <= 0): the caller guards the fill against
     * zero-side cache entries (see the rasterizer's tex check — decode
     * refuses them), but this function's contract is that the returned
     * index can NEVER be out of range; with n == 0 the i = n - 1 clamp
     * below would hand back -1 (D1's crash path). Index 0 keeps the
     * contract for any caller. */
    if (n <= 0) {
        return 0;
    }
    /* Clamp the texel-index product into int range BEFORE the cast: a
     * huge-but-finite UV (1e30 parses fine, isfinite passes) would hit
     * (int)(t*n) out of int range — UB (UBSan float-cast-overflow,
     * fuzz case b5). REPEAT/MIRROR wrap first (bounded math), then the
     * shared product clamp; CLAMP goes straight to the clamp. The final
     * index clamps below are unchanged. */
    float tt;
    switch (mode) {
    case WP_WRAP_CLAMP:
        tt = t;
        break;
    case WP_WRAP_MIRROR:
        tt = t - 2.0f * floorf(t * 0.5f);       /* -> [0, 2) */
        if (tt > 1.0f) {
            tt = 2.0f - tt;                     /* -> [0, 1] */
        }
        break;
    default:                                    /* REPEAT */
        tt = t - floorf(t);
        break;
    }
    float x = tt * (float)n;
    if (!(x >= -2147483000.0f)) {               /* NaN or very negative */
        x = -2147483000.0f;
    }
    if (x > 2147483000.0f) {
        x = 2147483000.0f;
    }
    int i = (int)x;
    if (i < 0) {
        i = 0;
    }
    if (i >= n) {
        i = n - 1;
    }
    return i;
}

/* Resolve a primitive's material -> pbrMetallicRoughness.
 * baseColorTexture -> texture -> source image into a texture-cache
 * index plus wrap bits (WP_TB_NONE when the primitive is not
 * textured, or the binding cannot be satisfied — the caller then uses
 * the color fallback chain). The PNG of every NEW unique image is
 * decoded once (PSRAM-first; see main/gltf_tex.c); images already in
 * the cache are reused. magFilter/minFilter are NEAREST by design (no
 * bilinear on this CPU — the SU0303 samplers declare NEAREST too). */
static uint8_t wp_bind_texture(const cgltf_data *g, const cgltf_primitive *pr,
                              const cgltf_accessor *ua)
{
    if (!pr->material) {
        return WP_TB_NONE;
    }
    const cgltf_texture_view *tv =
        &pr->material->pbr_metallic_roughness.base_color_texture;
    const cgltf_texture *tx = tv->texture;
    if (!tx || !tx->image) {
        return WP_TB_NONE;
    }
    /* We sample TEXCOORD_0 only; a texture pinned to another UV set
     * (rare) falls back to the color chain. */
    if (tv->texcoord != 0 || !ua) {
        ESP_LOGW(TAG, "prim: texture texcoord set %d unsupported "
                 "(TEXCOORD_0 only); flat color fallback", (int)tv->texcoord);
        return WP_TB_NONE;
    }
    const cgltf_image *im = tx->image;
    if (im->mime_type && strcmp(im->mime_type, "image/png") != 0) {
        ESP_LOGW(TAG, "prim: texture mimeType %s != image/png; "
                 "flat color fallback", im->mime_type);
        return WP_TB_NONE;
    }
    if (!im->buffer_view || !im->buffer_view->buffer ||
        !im->buffer_view->buffer->data) {
        ESP_LOGW(TAG, "prim: texture image has no embedded bufferView; "
                 "flat color fallback");
        return WP_TB_NONE;
    }
    const int img_i = (int)(im - g->images);

    /* Cache lookup (images are deduplicated by index). */
    int ti = -1;
    for (int k = 0; k < s_tex_n; k++) {
        if (s_tex_img[k] == img_i) {
            ti = k;
            break;
        }
    }
    if (ti < 0) {
        if (s_tex_n >= WP_MAX_TEX) {
            ESP_LOGW(TAG, "over %d unique textures: flat color fallback",
                     WP_MAX_TEX);
            return WP_TB_NONE;
        }
        const cgltf_buffer_view *bv = im->buffer_view;
        const uint8_t *png =
            (const uint8_t *)bv->buffer->data + bv->offset;
        if (wp_tex_decode(png, bv->size, &s_tex[s_tex_n]) != 0) {
            return WP_TB_NONE;   /* logged by wp_tex_decode */
        }
        ti = s_tex_n;
        s_tex_img[s_tex_n++] = img_i;
        ESP_LOGI(TAG, "texture %d (image %d): %dx%d%s -> RGB565 cache, "
                 "%u bytes PSRAM", ti, img_i, s_tex[ti].w, s_tex[ti].h,
                 s_tex[ti].reduced ? " (box-downsampled)" : "",
                 (unsigned)(s_tex[ti].w * s_tex[ti].h * 2));
    }

    int ws = WP_WRAP_REPEAT, wt = WP_WRAP_REPEAT;  /* glTF defaults */
    if (tx->sampler) {
        if (tx->sampler->wrap_s == cgltf_wrap_mode_clamp_to_edge) {
            ws = WP_WRAP_CLAMP;
        } else if (tx->sampler->wrap_s == cgltf_wrap_mode_mirrored_repeat) {
            ws = WP_WRAP_MIRROR;
        }
        if (tx->sampler->wrap_t == cgltf_wrap_mode_clamp_to_edge) {
            wt = WP_WRAP_CLAMP;
        } else if (tx->sampler->wrap_t == cgltf_wrap_mode_mirrored_repeat) {
            wt = WP_WRAP_MIRROR;
        }
    }
    return (uint8_t)(ti | (ws << 4) | (wt << 6));
}

/* Depth-first scene flattening: glTF scenes may nest mesh nodes under
 * group nodes (the SU0303 asset has 40 empty root nodes with every mesh
 * on a child). Mesh-bearing nodes are collected parents-before-
 * children in document order; for a flat scene like room.glb the list
 * is exactly the old sc->nodes iteration order. */
typedef struct {
    const cgltf_node **v;   /* PSRAM, cap entries */
    cgltf_size n, cap;
} wp_nodes_t;

/* Cycle guard: cgltf rejects multi-parent sharing but NOT cyclic
 * hierarchies (A->B->A parses fine) — an unguarded DFS would recurse
 * forever on a malformed asset (boot crash loop). Revisiting a seen
 * node stops that branch. The fixed cap only bounds the guard's own
 * storage: past it, new nodes are treated as seen (safe stop). */
#define WP_SEEN_MAX 1024
static const cgltf_node *s_dfs_seen[WP_SEEN_MAX];
static int s_dfs_n;

static bool wp_seen(const cgltf_node *node)
{
    for (int i = 0; i < s_dfs_n; i++) {
        if (s_dfs_seen[i] == node) { return true; }
    }
    if (s_dfs_n < WP_SEEN_MAX) {
        s_dfs_seen[s_dfs_n++] = node;
    } else {
        /* Past the cap the node can no longer be deduped: treat it as
         * seen (the documented "safe stop"), NOT as new. Returning
         * false here made the traversal continue without protection —
         * a cycle or a re-shared subtree past the 1024th node then
         * recursed forever (fuzz case c2: watchdog hang) or revisited
         * nodes exponentially. */
        return true;
    }
    return false;
}

static void wp_collect_nodes(wp_nodes_t *l, const cgltf_node *node)
{
    if (wp_seen(node)) { return; }
    if (node->mesh && l->n < l->cap) {
        l->v[l->n++] = node;
    }
    for (cgltf_size i = 0; i < node->children_count; i++) {
        wp_collect_nodes(l, node->children[i]);
    }
}

/* qsort comparators for the deterministic over-cap triangle selection
 * (largest area first; face index ascending on exact ties). */
typedef struct { float area; uint32_t idx; } wp_sel_t;

static int wp_sel_cmp(const void *a, const void *b)
{
    const wp_sel_t *x = a, *y = b;
    if (x->area > y->area) { return -1; }
    if (x->area < y->area) { return 1; }
    return (x->idx > y->idx) - (x->idx < y->idx);
}

static int wp_u32_cmp(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* ---- one-time bake: GLB -> flat-shaded triangles in PSRAM -------------- */

static bool wp_bake_scene(void)
{
    cgltf_options opts;
    cgltf_data *g = NULL;
    const size_t glb_len = (size_t)(wp_glb_end - wp_glb_start);

    memset(&opts, 0, sizeof(opts));
    opts.type = cgltf_file_type_glb;
    if (cgltf_parse(&opts, wp_glb_start, glb_len, &g) != cgltf_result_success || !g) {
        ESP_LOGE(TAG, "cgltf_parse failed (%u bytes)", (unsigned)glb_len);
        cgltf_free(g);
        return false;
    }
    /* GLB: wires the BIN chunk into buffers[0] (no files involved). */
    if (cgltf_load_buffers(&opts, g, NULL) != cgltf_result_success) {
        ESP_LOGE(TAG, "cgltf_load_buffers failed");
        cgltf_free(g);
        return false;
    }

    /* Hostile-asset gate (fuzz cases g1-g3, h2, l1): cgltf only hands
     * out RAW pointers into the BIN chunk (bufferView->buffer->data +
     * offset); nothing below cgltf_validate checks that a bufferView,
     * accessor, or image view actually fits its buffer. Without this
     * gate every out-of-range offset is an OOB read (ASan
     * global-buffer-overflow). The bufferView pre-check runs BEFORE
     * cgltf_validate because validate's sparse/index scans read
     * bufferView CONTENTS, so the views must be proven in-buffer
     * first. */
    for (cgltf_size i = 0; i < g->buffer_views_count; i++) {
        const cgltf_buffer_view *bv = &g->buffer_views[i];
        if (bv->buffer &&
            (bv->offset > bv->buffer->size ||
             bv->size > bv->buffer->size - bv->offset)) {
            ESP_LOGE(TAG, "bufferView %u out of range of its buffer",
                     (unsigned)i);
            cgltf_free(g);
            return false;
        }
    }
    if (cgltf_validate(g) != cgltf_result_success) {
        ESP_LOGE(TAG, "cgltf_validate failed (malformed GLB)");
        cgltf_free(g);
        return false;
    }

    const cgltf_scene *sc = g->scene ? g->scene
                          : (g->scenes_count ? &g->scenes[0] : NULL);
    if (!sc) {
        ESP_LOGE(TAG, "glb has no scene");
        cgltf_free(g);
        return false;
    }

    /* Flatten the scene (nested mesh nodes included, see
     * wp_collect_nodes). cap = all nodes: always enough for the mesh
     * nodes reachable from the scene. */
    wp_nodes_t nodes = { NULL, 0, g->nodes_count };
    nodes.v = wp_alloc(g->nodes_count * sizeof(cgltf_node *));
    if (!nodes.v) {
        ESP_LOGE(TAG, "node list: no mem");
        cgltf_free(g);
        return false;
    }
    s_dfs_n = 0; /* fresh visited set per bake */
    for (cgltf_size ri = 0; ri < sc->nodes_count; ri++) {
        wp_collect_nodes(&nodes, sc->nodes[ri]);
    }
    if (nodes.n == 0) {
        ESP_LOGE(TAG, "scene has no mesh nodes");
        free(nodes.v);
        cgltf_free(g);
        return false;
    }

    /* Pass 1: count vertices / flattened indices over all triangles. */
    size_t nverts = 0, nidx = 0;
    for (cgltf_size ni = 0; ni < nodes.n; ni++) {
        const cgltf_mesh *m = nodes.v[ni]->mesh;
        if (!m) {
            continue;
        }
        for (cgltf_size pi = 0; pi < m->primitives_count; pi++) {
            const cgltf_primitive *pr = &m->primitives[pi];
            if (pr->type != cgltf_primitive_type_triangles) {
                continue;
            }
            const cgltf_accessor *pa =
                wp_find_attr(pr, cgltf_attribute_type_position);
            /* glTF: POSITION is VEC3; anything else cannot be read
             * into 3 floats (cgltf would leave components
             * uninitialized). Skip the primitive like a missing one. */
            if (!pa || pa->type != cgltf_type_vec3) {
                continue;
            }
            nverts += pa->count;
            /* Non-indexed triangles: the vertex stream IS the index
             * stream — pa->count vertices == pa->count implicit indices
             * (0..count-1), NOT 3*count. The old 3*count over-count made
             * the per-index bounds check below reject EVERY non-indexed
             * primitive ("index N >= N vertices", fuzz case k512) — and
             * before session 16 it OOB-read the arrays instead. */
            nidx += pr->indices ? pr->indices->count : pa->count;
        }
    }
    if (nidx == 0 || nverts == 0) {
        ESP_LOGE(TAG, "empty scene");
        free(nodes.v);
        cgltf_free(g);
        return false;
    }
    const size_t nfaces = nidx / 3;

    /* PSRAM working arrays: positions, per-vertex colors, per-vertex
     * UVs (TEXCOORD_0, zero when untextured), flattened indices,
     * per-face normals, per-face emissive flags, per-face texture
     * bindings, and
     * per-face areas (for the deterministic over-cap selection below). */
    float *pos = wp_alloc(nverts * 3 * sizeof(float));
    float *col = wp_alloc(nverts * 3 * sizeof(float));
    float *uv = wp_alloc(nverts * 2 * sizeof(float));
    uint32_t *idx = wp_alloc(nidx * sizeof(uint32_t));
    float *nrm = wp_alloc(nfaces * 3 * sizeof(float));
    uint8_t *emis = wp_alloc(nfaces);
    uint8_t *tb = wp_alloc(nfaces);
    float *area = wp_alloc(nfaces * sizeof(float));
    if (!pos || !col || !uv || !idx || !nrm || !emis || !tb ||
        !area) {
        ESP_LOGE(TAG, "parse arrays: no mem");
        free(pos); free(col); free(uv); free(idx); free(nrm); free(emis);
        free(tb); free(area);
        free(nodes.v);
        cgltf_free(g);
        return false;
    }

    /* Pass 2: read positions/colors/UVs (node world transforms
     * applied), flatten indices, bind textures. */
    size_t vi = 0, ii = 0, fi = 0;
    unsigned tex_bound = 0, tex_failed = 0;   /* per-primitive counts */
    for (cgltf_size ni = 0; ni < nodes.n; ni++) {
        const cgltf_node *node = nodes.v[ni];
        if (!node->mesh) {
            continue;
        }
            cgltf_float m[16];
            cgltf_node_transform_world(node, m);   /* identity for room.glb */
            for (cgltf_size pi = 0; pi < node->mesh->primitives_count; pi++) {
                const cgltf_primitive *pr = &node->mesh->primitives[pi];
                if (pr->type != cgltf_primitive_type_triangles) {
                    continue;
                }
                const cgltf_accessor *pa =
                    wp_find_attr(pr, cgltf_attribute_type_position);
                const cgltf_accessor *ca =
                    wp_find_attr(pr, cgltf_attribute_type_color);
                const cgltf_accessor *ua =
                    wp_find_attr(pr, cgltf_attribute_type_texcoord);
                /* POSITION must be VEC3 (see pass 1); a COLOR_0 that is
                 * not VEC3/VEC4 cannot fill 3 floats (uninitialized
                 * channel otherwise, fuzz case l4) — use the flat
                 * fallback; a TEXCOORD_0 that is not VEC2 likewise
                 * (fuzz case l3) — wp_bind_texture falls back below. */
                if (!pa || pa->type != cgltf_type_vec3) {
                    continue;
                }
                if (ca && ca->type != cgltf_type_vec3 &&
                    ca->type != cgltf_type_vec4) {
                    ca = NULL;
                }
                /* VEC4 COLOR_0 (the glTF 2.0 default encoding —
                 * Blender exports it) must be read with
                 * element_size 4: cgltf_accessor_read_float returns
                 * 0 when element_size < component count, so a vec4
                 * accessor read with 3 would silently fall into the
                 * flat baseColorFactor branch and drop per-vertex
                 * colors entirely. Read into a 4-wide temp and keep
                 * RGB (alpha is not used by the wallpaper path). */
                bool ca_vec4 = ca && ca->type == cgltf_type_vec4;
                if (ua && ua->type != cgltf_type_vec2) {
                    ua = NULL;
                }
                bool em = pr->material &&
                    (pr->material->emissive_factor[0] > 0.01f ||
                     pr->material->emissive_factor[1] > 0.01f ||
                     pr->material->emissive_factor[2] > 0.01f);
                /* Color source order: per-vertex COLOR_0, then the
                 * material's baseColorFactor (glTF default [1,1,1]),
                 * then white. When the material's color lives in
                 * baseColorTexture instead (decoded + bound below),
                 * the rasterizer samples per-pixel texels and this
                 * chain only provides the fallback flat color. */
                float base[3] = {1.0f, 1.0f, 1.0f};
                /* Documented color-source order: per-vertex COLOR_0,
                 * then the material's baseColorFactor, then white. The
                 * factor must therefore seed the fallback WHETEHR OR
                 * NOT a COLOR_0 accessor exists — an accessor that is
                 * present-but-unreadable (old VEC4 read bug; corrupt
                 * data) must fall to baseColorFactor, not jump straight
                 * to white (the mutation test caught the pre-fix code
                 * painting gray, silently skipping the material). */
                if (pr->material) {
                    base[0] = pr->material->pbr_metallic_roughness.base_color_factor[0];
                    base[1] = pr->material->pbr_metallic_roughness.base_color_factor[1];
                    base[2] = pr->material->pbr_metallic_roughness.base_color_factor[2];
                }
                /* glTF material -> pbrMetallicRoughness.baseColorTexture
                 * -> texture -> source image: decode (once) + wrap
                 * bits, or the color-chain fallback. */
                uint8_t tbind = wp_bind_texture(g, pr, ua);
                if (pr->material &&
                    pr->material->pbr_metallic_roughness.base_color_texture.texture) {
                    if (tbind == WP_TB_NONE) {
                        tex_failed++;
                    } else {
                        tex_bound++;
                    }
                }

            size_t vbase = vi;
            for (cgltf_size v = 0; v < pa->count; v++) {
                cgltf_float p[3];
                if (!cgltf_accessor_read_float(pa, v, p, 3)) {
                    goto read_fail;
                }
                /* Non-finite POSITION (NaN/Inf parses fine as float
                 * bits): reject the asset. Downstream it poisons the
                 * clip lerp's int64 math (llrintf(NaN) -> LLONG_MIN ->
                 * signed overflow, UBSan, fuzz case b1/b2) and the
                 * qsort comparator's strict weak ordering (NaN areas).
                 * Same policy as unreadable positions: clean refusal. */
                if (!isfinite(p[0]) || !isfinite(p[1]) ||
                    !isfinite(p[2])) {
                    ESP_LOGE(TAG, "corrupt GLB: non-finite POSITION at "
                             "vertex %u", (unsigned)v);
                    goto read_fail;
                }
                /* column-major world matrix (cgltf) */
                pos[vi * 3 + 0] = m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12];
                pos[vi * 3 + 1] = m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13];
                pos[vi * 3 + 2] = m[2] * p[0] + m[6] * p[1] + m[10] * p[2] + m[14];
                if (ca) {
                    if (ca_vec4) {
                        cgltf_float c4[4];
                        if (cgltf_accessor_read_float(ca, v, c4, 4)) {
                            /* glTF 2.0 §3.7.2.1: the base color is
                             * baseColorFactor x COLOR_0 (multiply, not
                             * replace — S57 spec fix; a no-op when the
                             * factor is the default [1,1,1]). */
                            col[vi * 3 + 0] = c4[0] * base[0];
                            col[vi * 3 + 1] = c4[1] * base[1];
                            col[vi * 3 + 2] = c4[2] * base[2];
                        } else {
                            col[vi * 3 + 0] = base[0];
                            col[vi * 3 + 1] = base[1];
                            col[vi * 3 + 2] = base[2];
                        }
                    } else if (cgltf_accessor_read_float(ca, v, &col[vi * 3], 3)) {
                        /* got per-vertex color: multiply by the factor
                         * (spec chain, see the vec4 branch above) */
                        col[vi * 3 + 0] *= base[0];
                        col[vi * 3 + 1] *= base[1];
                        col[vi * 3 + 2] *= base[2];
                    } else {
                        col[vi * 3 + 0] = base[0];
                        col[vi * 3 + 1] = base[1];
                        col[vi * 3 + 2] = base[2];
                    }
                } else {
                    col[vi * 3 + 0] = base[0];
                    col[vi * 3 + 1] = base[1];
                    col[vi * 3 + 2] = base[2];
                }
                /* TEXCOORD_0 for textured prims (0 when untextured). A
                 * bound prim with unreadable UVs is rejected with the
                 * whole asset: positions that cannot be read already
                 * abort, and half-textured wallpaper output would be
                 * worse than a clean failure. */
                if (tbind != WP_TB_NONE) {
                    if (!ua || !cgltf_accessor_read_float(ua, v, &uv[vi * 2], 2)) {
                        goto read_fail;
                    }
                } else {
                    uv[vi * 2 + 0] = 0.0f;
                    uv[vi * 2 + 1] = 0.0f;
                }
                vi++;
            }

            /* glTF: non-indexed = the implicit index stream 0..count-1
             * (see the pass-1 comment). */
            size_t n = pr->indices ? pr->indices->count : pa->count;
            for (size_t k = 0; k < n; k++) {
                uint32_t local = pr->indices
                    ? (uint32_t)cgltf_accessor_read_index(pr->indices, k)
                    : (uint32_t)k;
                /* Bounds-check EVERY index against this primitive's
                 * vertex count before it reaches the pos[]/col[] reads
                 * in passes 3/4 — a corrupt GLB must not OOB-read the
                 * PSRAM arrays; reject the whole asset instead. */
                if (local >= (uint32_t)pa->count) {
                    ESP_LOGE(TAG, "corrupt GLB: index %u >= %u vertices",
                             local, (uint32_t)pa->count);
                    goto read_fail;
                }
                idx[ii++] = vbase + local;
            }
            for (size_t f = 0; f < n / 3; f++) {
                emis[fi] = em ? 1 : 0;
                tb[fi] = tbind;
                fi++;
            }
        }
    }

    /* Scene fit (no-op for room.glb): the fixed camera — orbit
     * r = WP_CAM_R at eye height WP_CAM_Y around the look-at point
     * (0, WP_TGT_Y, 0) — is authored for the room, whose bounds
     * SURROUND the orbit circle. An asset authored in its own world
     * frame (the SU0303 house sits ~190 m away) would be entirely
     * off-frustum: every triangle culled, nothing but black frames.
     * When the look-at point is farther than the orbit radius from
     * the asset bounds, recenter the geometry on the look-at point
     * and scale it uniformly so the largest half-extent is 1 m — the
     * object then sits inside the orbit circle, centered where the
     * camera looks. Normals are unaffected (uniform scale +
     * translation); room.glb's bounds contain the look-at point, so
     * its geometry is untouched, bit for bit. */
    {
        float bmin[3], bmax[3];
        for (int a = 0; a < 3; a++) {
            bmin[a] = bmax[a] = pos[a];
        }
        for (size_t v = 1; v < nverts; v++) {
            for (int a = 0; a < 3; a++) {
                float x = pos[v * 3 + a];
                if (x < bmin[a]) { bmin[a] = x; }
                if (x > bmax[a]) { bmax[a] = x; }
            }
        }
        float look[3] = {0.0f, WP_TGT_Y, 0.0f};
        float d2 = 0.0f;
        for (int a = 0; a < 3; a++) {
            float d = 0.0f;
            if (look[a] < bmin[a]) { d = bmin[a] - look[a]; }
            else if (look[a] > bmax[a]) { d = look[a] - bmax[a]; }
            d2 += d * d;
        }
        /* Largest half-extent (drives both fit triggers below). */
        float half = bmax[0] - bmin[0];
        for (int a = 1; a < 3; a++) {
            if (bmax[a] - bmin[a] > half) { half = bmax[a] - bmin[a]; }
        }
        half *= 0.5f;
        if (d2 > WP_CAM_R * WP_CAM_R || half > WP_FIT_MAX_EXTENT) {
            if (half > 1e-9f) {
                float s = 1.0f / half;
                for (size_t v = 0; v < nverts; v++) {
                    pos[v * 3 + 0] =
                        (pos[v * 3 + 0] - (bmin[0] + bmax[0]) * 0.5f) * s;
                    pos[v * 3 + 1] =
                        (pos[v * 3 + 1] - (bmin[1] + bmax[1]) * 0.5f) * s
                        + WP_TGT_Y;
                    pos[v * 3 + 2] =
                        (pos[v * 3 + 2] - (bmin[2] + bmax[2]) * 0.5f) * s;
                }
                ESP_LOGI(TAG, "scene fit: asset %.1f m off the room camera "
                         "frame; centered on the look-at point, scale %.5f",
                         sqrtf(d2), s);
            }
        }
    }
    /* Texture-cache summary (the live PSRAM budget at render time is
     * this cache + the baked s_tris/s_draw arrays + the framebuffer). */
    if (tex_bound || tex_failed) {
        size_t tex_bytes = 0;
        for (int k = 0; k < s_tex_n; k++) {
            tex_bytes += (size_t)s_tex[k].w * s_tex[k].h * sizeof(uint16_t);
        }
        ESP_LOGI(TAG, "textures: %u prims bound, %d decoded PNG(s), "
                 "%u bytes RGB565 PSRAM cache%s",
                 tex_bound, s_tex_n, (unsigned)tex_bytes,
                 tex_failed ? "; FLAT COLOR FALLBACK for prims with "
                              "unusable texture refs (logged above)" : "");
    }

    /* Pass 3: per-face normals (computed once, at parse time). The
     * cross-product length is 2x the triangle area — also recorded for
     * the deterministic over-cap selection below. */
    for (size_t f = 0; f < nfaces; f++) {
        const float *a = &pos[idx[3 * f] * 3];
        const float *b = &pos[idx[3 * f + 1] * 3];
        const float *c = &pos[idx[3 * f + 2] * 3];
        float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        float e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
        float nx = e1[1] * e2[2] - e1[2] * e2[1];
        float ny = e1[2] * e2[0] - e1[0] * e2[2];
        float nz = e1[0] * e2[1] - e1[1] * e2[0];
        float len = sqrtf(nx * nx + ny * ny + nz * nz);
        area[f] = 0.5f * len;
        if (len > 1e-12f) {
            nrm[3 * f + 0] = nx / len;
            nrm[3 * f + 1] = ny / len;
            nrm[3 * f + 2] = nz / len;
        } else {
            nrm[3 * f + 0] = nrm[3 * f + 1] = nrm[3 * f + 2] = 0.0f;
        }
    }

    /* Triangle cap: when the scene has MORE than WP_MAX_TRIS faces,
     * keep the largest by world-space area (deterministic: area
     * descending, face index ascending on ties) — big faces carry the
     * silhouette, small faces are detail — and bake the kept faces in
     * original order. Under the cap every face is kept in original
     * order, exactly the previous behavior (room.glb: 108 of 512). */
    uint32_t *sel = NULL;
    size_t sel_n = nfaces;
    if (nfaces > (size_t)WP_MAX_TRIS) {
        wp_sel_t *by = wp_alloc(nfaces * sizeof(wp_sel_t));
        sel = wp_alloc((size_t)WP_MAX_TRIS * sizeof(uint32_t));
        if (!by || !sel) {
            ESP_LOGE(TAG, "cap selection: no mem");
            free(by); free(sel);
            free(pos); free(col); free(uv); free(idx); free(nrm); free(emis);
            free(tb); free(area); free(nodes.v);
            cgltf_free(g);
            return false;
        }
        for (size_t f = 0; f < nfaces; f++) {
            by[f].area = area[f];
            by[f].idx = (uint32_t)f;
        }
        qsort(by, nfaces, sizeof(wp_sel_t), wp_sel_cmp);
        float kept = 0.0f, total = 0.0f;
        for (size_t f = 0; f < nfaces; f++) {
            total += area[f];
        }
        for (int k = 0; k < WP_MAX_TRIS; k++) {
            sel[k] = by[k].idx;
            kept += area[by[k].idx];
        }
        qsort(sel, (size_t)WP_MAX_TRIS, sizeof(uint32_t), wp_u32_cmp);
        sel_n = (size_t)WP_MAX_TRIS;
        ESP_LOGW(TAG, "over cap: kept the %d largest of %u tris "
                 "(%.1f%% of the total world area)", WP_MAX_TRIS,
                 (unsigned)nfaces, total > 0.0f ? 100.0f * kept / total : 0.0f);
        free(by);
    }

    /* Pass 4: flat lambert resolved ONCE per triangle (static scene +
     * static light): color = vertex color * (ambient + diffuse * N.L);
     * emissive tris (lamp shade) skip shading entirely. */
    float L[3] = {WP_LIGHT_X, WP_LIGHT_Y, WP_LIGHT_Z};
    float llen = sqrtf(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
    L[0] /= llen; L[1] /= llen; L[2] /= llen;

    s_tris = wp_alloc(WP_MAX_TRIS * sizeof(wp_tri_t));
    s_draw = wp_alloc(WP_MAX_TRIS * sizeof(wp_draw_t));
    if (!s_tris || !s_draw) {
        ESP_LOGE(TAG, "bake arrays: no mem");
        free(s_tris); free(s_draw);
        s_tris = NULL; s_draw = NULL;
        free(pos); free(col); free(uv); free(idx); free(nrm); free(emis);
        free(tb); free(area); free(sel); free(nodes.v);
        cgltf_free(g);
        return false;
    }
    s_tri_count = 0;
    for (size_t k = 0; k < sel_n && s_tri_count < WP_MAX_TRIS; k++) {
        size_t f = sel ? sel[k] : k;   /* selection only when over cap */
        uint32_t i0 = idx[3 * f], i1 = idx[3 * f + 1], i2 = idx[3 * f + 2];
        wp_tri_t *t = &s_tris[s_tri_count++];
        memcpy(t->v, &pos[i0 * 3], 3 * sizeof(float));
        memcpy(t->v + 3, &pos[i1 * 3], 3 * sizeof(float));
        memcpy(t->v + 6, &pos[i2 * 3], 3 * sizeof(float));
        /* Texture binding: vertex UVs + per-channel shade (lambert x
         * baseColorFactor). A face whose bound UVs turned out to be
         * non-finite (corrupt GLB values the accessor still parses)
         * falls back to the flat color rather than poisoning the fill
         * with NaN interpolation. */
        memset(t->uv, 0, sizeof(t->uv));
        if (tb[f] != WP_TB_NONE) {
            float u0 = uv[i0 * 2], v0 = uv[i0 * 2 + 1];
            float u1 = uv[i1 * 2], v1 = uv[i1 * 2 + 1];
            float u2 = uv[i2 * 2], v2 = uv[i2 * 2 + 1];
            if (isfinite(u0) && isfinite(v0) && isfinite(u1) &&
                isfinite(v1) && isfinite(u2) && isfinite(v2)) {
                t->tex = (uint16_t)(tb[f] & 0x0F);
                t->wrap = (uint8_t)(tb[f] >> 4);
                t->uv[0] = u0; t->uv[1] = v0;
                t->uv[2] = u1; t->uv[3] = v1;
                t->uv[4] = u2; t->uv[5] = v2;
            } else {
                t->tex = WP_TB_NONE;
                t->wrap = 0;
                ESP_LOGW(TAG, "face %u: non-finite UVs; flat color",
                         (unsigned)f);
            }
        } else {
            t->tex = WP_TB_NONE;
            t->wrap = 0;
        }
        /* Flat color (the untextured output; the textured fallback). */
        float r = col[i0 * 3 + 0], gc = col[i0 * 3 + 1], b = col[i0 * 3 + 2];
        float sh = 1.0f;                   /* emissive: unshaded */
        if (!emis[f]) {
            float lam = nrm[3 * f + 0] * L[0] + nrm[3 * f + 1] * L[1] +
                        nrm[3 * f + 2] * L[2];
            if (lam < 0.0f) {
                lam = 0.0f;
            }
            sh = WP_AMBIENT + WP_DIFFUSE * lam;
            r *= sh; gc *= sh; b *= sh;
        }
        t->color = wp_rgb565(r, gc, b);
        if (t->tex != WP_TB_NONE) {
            /* glTF base color: texel ⊗ baseColorFactor ⊗ COLOR_0,
             * lambert-shaded. col[i0] already holds COLOR_0 x factor
             * (or just the factor when no COLOR_0) — so the shade
             * chain is sh x col, identical to the old sh x fac when
             * COLOR_0 is absent (spec fix, S57). Clamp to [0,1] with
             * NaN->0: a malformed COLOR_0/factor must not reach the
             * fill loop's (int) cast (UB on inf/NaN; the old fac was
             * clamp01'd at extraction for exactly this). */
            t->shade[0] = wp_clamp01(sh * col[i0 * 3 + 0]);
            t->shade[1] = wp_clamp01(sh * col[i0 * 3 + 1]);
            t->shade[2] = wp_clamp01(sh * col[i0 * 3 + 2]);
        } else {
            t->shade[0] = t->shade[1] = t->shade[2] = 1.0f;
        }
    }

    free(pos); free(col); free(uv); free(idx); free(nrm); free(emis);
    free(tb); free(area); free(sel); free(nodes.v);
    cgltf_free(g);
    ESP_LOGI(TAG, "baked %d tris (%u skipped over cap %d), %d texture(s)",
             s_tri_count, (unsigned)(nfaces > WP_MAX_TRIS ? nfaces - WP_MAX_TRIS : 0),
             WP_MAX_TRIS, s_tex_n);
    return true;

read_fail:
    ESP_LOGE(TAG, "accessor read failed");
    free(pos); free(col); free(uv); free(idx); free(nrm); free(emis);
    free(tb); free(area); free(nodes.v);
    cgltf_free(g);
    return false;
}

/* ---- per-frame software rasterizer ------------------------------------- */

bool gltf_wallpaper_step(uint16_t *out, int w, int h)
{
    if (!out || w <= 0 || h <= 0 || !s_tris || s_tri_count <= 0) {
        return false;
    }

    /* Camera: orbit r=1.25 m at eye height 1.6 m, looking at the table
     * height (0, 0.62, 0), one revolution per 20 s. */
    const float ang =
        (float)(esp_timer_get_time() % WP_ORBIT_US) *
        (6.28318530718f / (float)WP_ORBIT_US);
    const float ex = WP_CAM_R * cosf(ang);
    const float ey = WP_CAM_Y;
    const float ez = WP_CAM_R * sinf(ang);

    /* Right-handed look-at basis: forward into the scene, up +Y. */
    float fwd[3] = {-ex, WP_TGT_Y - ey, -ez};
    float fl = sqrtf(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
    fwd[0] /= fl; fwd[1] /= fl; fwd[2] /= fl;
    float rgt[3] = {-fwd[2], 0.0f, fwd[0]};      /* cross(fwd, worldUp) */
    float rl = sqrtf(rgt[0] * rgt[0] + rgt[1] * rgt[1] + rgt[2] * rgt[2]);
    rgt[0] /= rl; rgt[1] /= rl; rgt[2] /= rl;
    float upv[3] = {                          /* cross(rgt, fwd) */
        rgt[1] * fwd[2] - rgt[2] * fwd[1],
        rgt[2] * fwd[0] - rgt[0] * fwd[2],
        rgt[0] * fwd[1] - rgt[1] * fwd[0],
    };
    const float focal = (h * 0.5f) / tanf(WP_FOV_DEG * 0.5f * 0.01745329252f);

    memset(out, 0, (size_t)w * h * sizeof(uint16_t));  /* black bg */

    /* Project + clip + cull into s_draw[].
     *
     * Near-plane CLIP (not skip): the camera orbits INSIDE the room
     * (r = 1.25 m, walls at +/-1.5 m), so wall triangles routinely
     * straddle the near plane; dropping them whole punched recurring
     * black holes into the back wall. Each triangle is clipped in view
     * space against z >= WP_NEAR with Sutherland–Hodgman (single
     * plane) BEFORE the perspective divide. The clip runs on 16.16
     * fixed-point view coordinates (the same WP_FX_ONE units the
     * rasterizer uses for screen space; the ~4 m room extent stays
     * below 2^19 in 16.16, so all products fit int64). Positions are
     * lerped along each clipped edge with the exact t used for z
     * (integer fixed-point), so the edge stays straight through the
     * divide; the color/shading is flat per triangle, so clipped
     * fragments simply keep the whole triangle's color. UVs (textured
     * tris) lerp along the same edges with the exact rational
     * t = t_num/dz evaluated in float — the attribute is float data,
     * so no truncation is wanted. Output polygon:
     * 0, 3 or 4 vertices -> 0, 1 or 2 rasterized triangles (fan). */
    const int64_t near_fx = (int64_t)llrintf(WP_NEAR * (float)WP_FX_ONE);
    int n = 0;
    for (int t = 0; t < s_tri_count && n < WP_MAX_TRIS; t++) {
        const wp_tri_t *tri = &s_tris[t];
        int64_t cvx[3], cvy[3], cvz[3];       /* view space, 16.16 */
        for (int k = 0; k < 3; k++) {
            float dx = tri->v[3 * k + 0] - ex;
            float dy = tri->v[3 * k + 1] - ey;
            float dz = tri->v[3 * k + 2] - ez;
            cvx[k] = (int64_t)llrintf((dx * rgt[0] + dy * rgt[1] + dz * rgt[2])
                                      * (float)WP_FX_ONE);
            cvy[k] = (int64_t)llrintf((dx * upv[0] + dy * upv[1] + dz * upv[2])
                                      * (float)WP_FX_ONE);
            cvz[k] = (int64_t)llrintf((dx * fwd[0] + dy * fwd[1] + dz * fwd[2])
                                      * (float)WP_FX_ONE);
        }

        /* Sutherland–Hodgman against the single plane z >= near_fx:
         * emit vertex k when it is inside, plus the interpolated point
         * whenever edge k -> (k+1)%3 crosses the plane. Winding order
         * of the room-facing side is preserved by construction. */
        int64_t px[4], py[4], pz[4];
        float pu[4], pv[4];
        int cn = 0;
        for (int k = 0; k < 3; k++) {
            int k2 = (k + 1) % 3;
            bool in_a = cvz[k] >= near_fx;
            bool in_b = cvz[k2] >= near_fx;
            if (in_a) {
                px[cn] = cvx[k];
                py[cn] = cvy[k];
                pz[cn] = cvz[k];
                pu[cn] = tri->uv[2 * k + 0];
                pv[cn] = tri->uv[2 * k + 1];
                cn++;
            }
            if (in_a != in_b) {
                /* t = (near - za) / (zb - za) in the shared integer
                 * fixed-point units; in_a != in_b guarantees dz != 0
                 * and t_num/dz share a sign, so the quotient is exact
                 * non-negative fixed-point. Same t lerps x, y and z. */
                int64_t dz = cvz[k2] - cvz[k];
                int64_t t_num = near_fx - cvz[k];
                px[cn] = cvx[k] + (cvx[k2] - cvx[k]) * t_num / dz;
                py[cn] = cvy[k] + (cvy[k2] - cvy[k]) * t_num / dz;
                pz[cn] = cvz[k] + (cvz[k2] - cvz[k]) * t_num / dz;
                float tf = (float)t_num / (float)dz;
                pu[cn] = tri->uv[2 * k + 0] +
                         (tri->uv[2 * k2 + 0] - tri->uv[2 * k + 0]) * tf;
                pv[cn] = tri->uv[2 * k + 1] +
                         (tri->uv[2 * k2 + 1] - tri->uv[2 * k + 1]) * tf;
                cn++;
            }
        }
        if (cn < 3) {
            continue;   /* fully behind the near plane */
        }

        /* Perspective divide of the clipped polygon (backface cull and
         * the painter sort run on the CLIPPED geometry, so a triangle
         * straddling the near plane no longer wraps around the eye). */
        float sx[4], sy[4];
        for (int k = 0; k < cn; k++) {
            float zf = (float)pz[k] * (1.0f / (float)WP_FX_ONE);
            sx[k] = w * 0.5f + focal
                    * ((float)px[k] * (1.0f / (float)WP_FX_ONE)) / zf;
            sy[k] = h * 0.5f - focal
                    * ((float)py[k] * (1.0f / (float)WP_FX_ONE)) / zf;
        }
        /* Backface cull by signed screen area. glTF front faces are CCW
         * in 3D; in y-down screen space that projects to a NEGATIVE
         * area (verified: camera at +X looking -X, CCW tri => area2 <
         * 0), so keep area2 < 0 and cull >= 0. Shoelace sum over the
         * polygon is identical to the old cross product for cn == 3
         * and stays valid for the clipped quad (cn == 4). */
        float area2 = 0.0f;
        for (int k = 0; k < cn; k++) {
            int k2 = (k + 1) % cn;
            area2 += sx[k] * sy[k2] - sx[k2] * sy[k];
        }
        if (area2 >= 0.0f) {
            continue;
        }
        /* Off-screen bbox reject. */
        float mnx = sx[0], mxx = sx[0], mny = sy[0], mxy = sy[0];
        for (int k = 1; k < cn; k++) {
            mnx = fminf(mnx, sx[k]);
            mxx = fmaxf(mxx, sx[k]);
            mny = fminf(mny, sy[k]);
            mxy = fmaxf(mxy, sy[k]);
        }
        if (mxx < 0.0f || mnx > (float)(w - 1) ||
            mxy < 0.0f || mny > (float)(h - 1)) {
            continue;
        }

        /* Fan the clipped polygon into 1 (cn == 3) or 2 (cn == 4)
         * triangles; the 512-tri cap applies AFTER clipping. */
        for (int f0 = 1; f0 + 1 < cn && n < WP_MAX_TRIS; f0++) {
            int vi[3] = { 0, f0, f0 + 1 };
            wp_draw_t *d = &s_draw[n++];
            for (int k = 0; k < 3; k++) {
                d->x[k] = (int64_t)llrintf(sx[vi[k]] * (float)WP_FX_ONE);
                d->y[k] = (int64_t)llrintf(sy[vi[k]] * (float)WP_FX_ONE);
            }
            d->z = ((float)pz[vi[0]] + (float)pz[vi[1]] + (float)pz[vi[2]])
                   * (1.0f / 3.0f) * (1.0f / (float)WP_FX_ONE);
            d->color = tri->color;
            d->tex = tri->tex == WP_TB_NONE ? -1 : (int16_t)tri->tex;
            d->wrap = tri->wrap;
            for (int k = 0; k < 3; k++) {
                d->u[k] = pu[vi[k]];
                d->v[k] = pv[vi[k]];
                d->sh[k] = tri->shade[k];
            }
        }
    }
    if (n == 0) {
        return false;
    }

    /* Painter's sort: far -> near (insertion sort; n <= 512). */
    for (int i = 1; i < n; i++) {
        wp_draw_t key = s_draw[i];
        int j = i - 1;
        while (j >= 0 && s_draw[j].z < key.z) {
            s_draw[j + 1] = s_draw[j];
            j--;
        }
        s_draw[j + 1] = key;
    }

    /* Rasterize far -> near with pure integer fixed-point edge stepping.
     * Edge function E(a,b,p) = dx*(py-ay) - dy*(px-ax); for the kept
     * winding, inside <=> all three edges <= 0 (shared edges may paint
     * twice — opaque overdraw, no gaps).
     *
     * TEXTURED triangles (d->tex >= 0): the UVs come from the SAME
     * exact int64 edge accumulators — the three edge functions of a
     * triangle sum to the constant doubled area S, so the barycentric
     * weights are w0 = E12/S (vertex 0 opposite edge 1->2), w1 = E20/S,
     * w2 = E01/S, and
     *   u(p) = (E12*u0 + E20*u1 + E01*u2) / S,  v(p) likewise.
     * Recomputed FRESH from the exact integers every pixel — no
     * incremental drift (a, b, c below are e01, e12, e20). The
     * per-pixel float work is limited to this interpolation + the
     * texel shade multiply (see the CPU note in the README). The
     * interpolation is AFFINE (screen-space barycentric, like the
     * geometry itself): no perspective divide on the attribute —
     * PSX-style mapping, warp-free enough at these triangle sizes.
     * S == 0 only for a degenerate sub-pixel sliver that still passes
     * the inside test (all three edges 0); it samples vertex 0's texel. */
    for (int i = 0; i < n; i++) {
        const wp_draw_t *d = &s_draw[i];
        const wp_tex_t *tex = d->tex >= 0 ? &s_tex[d->tex] : NULL;
        /* D1 belt-and-suspenders: a zero-side or empty cache entry
         * cannot be sampled — wp_tex_decode refuses to produce one,
         * but if a bug ever let one through, degrade to the triangle's
         * flat color (the documented fallback color) instead of
         * reading tex->px out of bounds. */
        if (tex && (tex->w <= 0 || tex->h <= 0 || !tex->px)) {
            tex = NULL;
        }
        const int ws = d->wrap & 3, wt = (d->wrap >> 2) & 3;

        int64_t mnx = d->x[0], mxx = d->x[0];
        int64_t mny = d->y[0], mxy = d->y[0];
        for (int k = 1; k < 3; k++) {
            if (d->x[k] < mnx) { mnx = d->x[k]; }
            if (d->x[k] > mxx) { mxx = d->x[k]; }
            if (d->y[k] < mny) { mny = d->y[k]; }
            if (d->y[k] > mxy) { mxy = d->y[k]; }
        }
        int x0 = mnx < 0 ? 0 : (int)(mnx >> WP_FX_SHIFT);
        int x1 = mxx >= ((int64_t)(w - 1) << WP_FX_SHIFT) ? w - 1
                                                          : (int)(mxx >> WP_FX_SHIFT) + 1;
        int y0 = mny < 0 ? 0 : (int)(mny >> WP_FX_SHIFT);
        int y1 = mxy >= ((int64_t)(h - 1) << WP_FX_SHIFT) ? h - 1
                                                          : (int)(mxy >> WP_FX_SHIFT) + 1;
        if (x0 < 0) { x0 = 0; }
        if (y0 < 0) { y0 = 0; }
        if (x1 > w - 1) { x1 = w - 1; }
        if (y1 > h - 1) { y1 = h - 1; }
        if (x0 > x1 || y0 > y1) {
            continue;
        }

        int64_t dx01 = d->x[1] - d->x[0], dy01 = d->y[1] - d->y[0];
        int64_t dx12 = d->x[2] - d->x[1], dy12 = d->y[2] - d->y[1];
        int64_t dx20 = d->x[0] - d->x[2], dy20 = d->y[0] - d->y[2];
        /* Per-PIXEL steps: one pixel is WP_FX_ONE in fixed units, and the
         * edge functions are fixed^2 products, so each pixel step moves
         * E by (delta << WP_FX_SHIFT), not by the raw fixed delta.
         * Written as * WP_FX_ONE, not << WP_FX_SHIFT: the deltas are
         * signed, and a left shift of a NEGATIVE value is UB (UBSan
         * aborts the frame on it — found by the wp_render sanitizer
         * build on room.glb frame 0). Same value, defined behavior. */
        int64_t stepx01 = dy01 * WP_FX_ONE, stepy01 = dx01 * WP_FX_ONE;
        int64_t stepx12 = dy12 * WP_FX_ONE, stepy12 = dx12 * WP_FX_ONE;
        int64_t stepx20 = dy20 * WP_FX_ONE, stepy20 = dx20 * WP_FX_ONE;
        int64_t px = (int64_t)x0 << WP_FX_SHIFT;
        int64_t py = (int64_t)y0 << WP_FX_SHIFT;
        int64_t e01 = dx01 * (py - d->y[0]) - dy01 * (px - d->x[0]);
        int64_t e12 = dx12 * (py - d->y[1]) - dy12 * (px - d->x[1]);
        int64_t e20 = dx20 * (py - d->y[2]) - dy20 * (px - d->x[2]);
        /* Constant doubled signed area (== e01 + e12 + e20 at any
         * point); < 0 for the kept winding, 0 for a sliver. */
        const int64_t s_area = e01 + e12 + e20;
        const float inv_s =
            s_area != 0 ? 1.0f / (float)s_area : 0.0f;

        for (int y = y0; y <= y1; y++) {
            int64_t a = e01, b = e12, c = e20;
            uint16_t *row = &out[(size_t)y * w + x0];
            for (int x = x0; x <= x1; x++, row++) {
                if (a <= 0 && b <= 0 && c <= 0) {
                    if (!tex) {
                        *row = d->color;
                    } else {
                        /* u,v: barycentric from the exact accumulators
                         * (b = E12 -> vertex 0, c = E20 -> vertex 1,
                         * a = E01 -> vertex 2; see the block comment). */
                        float uu, vv;
                        if (s_area != 0) {
                            uu = ((float)b * d->u[0] +
                                  (float)c * d->u[1] +
                                  (float)a * d->u[2]) * inv_s;
                            vv = ((float)b * d->v[0] +
                                  (float)c * d->v[1] +
                                  (float)a * d->v[2]) * inv_s;
                        } else {
                            uu = d->u[0];    /* degenerate sliver */
                            vv = d->v[0];
                        }
                        /* glTF sampler wrap (default REPEAT) + nearest. */
                        int tx = wp_texel(uu, tex->w, ws);
                        int ty = wp_texel(vv, tex->h, wt);
                        uint16_t t16 = tex->px[(size_t)ty * tex->w + tx];
                        /* texel (RGB565) x flat shade, quantized with
                         * the renderer's own wp_rgb565 rounding: the
                         * 8-bit expand matches the harness PNG decode. */
                        int r = (t16 >> 11) & 0x1F;
                        r = (r << 3) | (r >> 2);
                        int g = (t16 >> 5) & 0x3F;
                        g = (g << 2) | (g >> 4);
                        int bl = t16 & 0x1F;
                        bl = (bl << 3) | (bl >> 2);
                        r = (int)((float)r * d->sh[0] + 0.5f);
                        g = (int)((float)g * d->sh[1] + 0.5f);
                        bl = (int)((float)bl * d->sh[2] + 0.5f);
                        if (r > 255) { r = 255; }
                        if (g > 255) { g = 255; }
                        if (bl > 255) { bl = 255; }
                        *row = (uint16_t)(((r & 0xF8) << 8) |
                                           ((g & 0xFC) << 3) | (bl >> 3));
                    }
                }
                a -= stepx01;
                b -= stepx12;
                c -= stepx20;
            }
            e01 += stepy01;
            e12 += stepy12;
            e20 += stepy20;
        }
    }
    return true;
}

/* ---- display-size pre-scale (S29 LVGL-pool P0 fix) ----------------------
 * A scaled lv_image (scale != 256) makes LVGL 9.6's SW renderer run
 * lv_draw_sw_transform on EVERY draw, which lv_malloc()s a temp chunk
 * from the SAME 64 KB pool (MAX_BUF_SIZE-derived; up to 6400 B at
 * 800x480 RGB565, more for narrow clips). After the product-faithful
 * 4-screen boot the pool has free 4544 B / biggest 3280 B, so the
 * wallpaper draw was boot-fatal at product config.
 *
 * Fix: keep the 200x120 bake (byte-pinned by the wp_render suites) and
 * push the transform OUT of the draw path — wp_task_body() runs each
 * baked frame through the very same lv_draw_sw_transform() call the
 * widget's scaled draw used (same transformed area, same pivot, same
 * scale, antialias off), into a persistent display-sized PSRAM buffer
 * (2 fps, ~384k nearest writes at 800x480 — cheaper than the per-draw
 * transform it replaces). The UI's lv_image then draws that buffer
 * 1:1: img_draw_core takes the plain-copy path (no transform, no
 * lv_malloc, no pool pressure). Pixel identity holds by construction:
 * identical transform inputs, and lv_draw_sw_transform documents
 * partial rendering as pixel-deterministic. Out-of-image samples
 * (non-integer scale edges) land in the unused A8 tail / color 0 —
 * the same transparent-edge result the on-the-fly draw produced.
 * Compiles only against the real LVGL (WP_PRESCALE); the fake-LVGL
 * host bake harnesses never run it. */
#if WP_PRESCALE
static uint8_t *s_out;                  /* PSRAM: transformed frame (RGB565 color plane + A8 tail) */
static int32_t s_out_w, s_out_h;        /* transformed size, px */
static lv_area_t s_out_area;            /* transformed dest area, image-local coords */
static lv_draw_image_dsc_t s_out_draw;  /* transform params (pivot/scale/AA off) */
static bool s_out_on;                   /* s_out valid: wp_task_body pre-scales */
static lv_image_dsc_t s_out_dsc;        /* the 1:1 src handed to the UI's lv_image */

static void wp_expand(void)
{
    /* dest_area = the transformed area in image-local coordinates —
     * exactly what the widget's scaled draw passed to
     * transform_and_recolor (blend_area minus the untransformed image
     * coords), so the anchor/step fixed-point math is bit-identical. */
    lv_draw_sw_transform(&s_out_area, s_fb, WP_W, WP_H, WP_W * 2,
                         &s_out_draw, NULL, LV_COLOR_FORMAT_RGB565, s_out);
}
#endif /* WP_PRESCALE */

/* ---- render task ------------------------------------------------------- */

/* ONE iteration of the gltf_wp task's loop body (the task itself adds
 * only the 500 ms cadence around it: vTaskDelay -> wp_task_body ->
 * vTaskDelay ...). Extracted so the host render/fuzz harnesses drive
 * the exact same body — the loop was hand-copied into them once and
 * the copies drifted (register S19 A5). fb = render target: the real
 * task passes s_fb (the buffer gltf_wallpaper_image_dsc.data points
 * at); the harnesses pass their canary-guarded framebuffers so their
 * OOB-write canaries stay around the pixels the body fills. Gating,
 * the volatile s_img read and the locked re-read + invalidate are the
 * target behavior, unchanged. Returns true when a frame was rendered
 * + invalidated, false when gated off (the task sleeps and retries). */
bool wp_task_body(uint16_t *fb)
{
    lv_obj_t *img = s_img;                    /* volatile read */
    if (!img || !s_ready) {
        return false;                         /* idle: detached */
    }
    if (power_modes_get() != CLOCK_MODE_ACTIVE) {
        return false;                         /* idle: not ACTIVE */
    }
    if (!gltf_wallpaper_step(fb, WP_W, WP_H)) {
        return false;
    }
#if WP_PRESCALE
    if (s_out_on) {
        wp_expand();      /* S29: pre-scale into the display buffer */
    }
#endif
    display_lock();
    if (s_img) {                              /* re-read under lock */
        lv_obj_invalidate(s_img);
    }
    display_unlock();
    return true;
}

static void gltf_wp_task(void *arg)
{
    (void)arg;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(500));            /* 2 fps */

        (void)wp_task_body(s_fb);
    }
}

/* ---- public API --------------------------------------------------------- */

void gltf_wallpaper_init(void)
{
    if (s_inited) {
        return;
    }
    s_inited = true;

    s_fb = wp_alloc(WP_W * WP_H * sizeof(uint16_t));
    if (!s_fb) {
        ESP_LOGE(TAG, "framebuffer: no mem (%d bytes)",
                 WP_W * WP_H * (int)sizeof(uint16_t));
        return;
    }
    memset(s_fb, 0, WP_W * WP_H * sizeof(uint16_t));   /* black */

    memset(&gltf_wallpaper_image_dsc, 0, sizeof(gltf_wallpaper_image_dsc));
    gltf_wallpaper_image_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    gltf_wallpaper_image_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    gltf_wallpaper_image_dsc.header.w = WP_W;
    gltf_wallpaper_image_dsc.header.h = WP_H;
    gltf_wallpaper_image_dsc.header.stride = WP_W * 2;
    gltf_wallpaper_image_dsc.data = (const uint8_t *)s_fb;
    gltf_wallpaper_image_dsc.data_size = WP_W * WP_H * sizeof(uint16_t);

    if (!wp_bake_scene()) {
        return;
    }
    if (xTaskCreate(gltf_wp_task, "gltf_wp", 6144, NULL,
                   tskIDLE_PRIORITY + 1, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "render task spawn failed");
        return;
    }
    s_ready = true;
    ESP_LOGI(TAG, "glTF wallpaper: %d tris, 200x120 RGB565, 2 fps task",
             s_tri_count);
}

void gltf_wallpaper_attach(lv_obj_t *img_or_null)
{
    s_img = img_or_null;
}

#if WP_PRESCALE
/* S29: attach variant that pre-scales at the widget's DISPLAYED size.
 * Called after the widget got the 200x120 src (so lv_image_get_pivot
 * resolves the same LV_PCT(50)-of-(w-1) pivot the scaled draw used)
 * and BEFORE lv_obj_center()/scale setup. On success the widget's src
 * is swapped to the display-sized 1:1 buffer (the caller must NOT
 * set lv_image scale afterwards). On failure (no memory for the
 * display buffer) returns false and leaves the widget untouched — the
 * caller falls back to the legacy on-the-fly lv_image scale-up. */
bool gltf_wallpaper_attach_scaled(lv_obj_t *wp, const lv_point_t *pivot)
{
    lv_display_t *disp = lv_display_get_default();
    if (!disp || !wp || !pivot || !s_fb) {
        return false;
    }
    int32_t dw = lv_display_get_horizontal_resolution(disp);
    int32_t dh = lv_display_get_vertical_resolution(disp);
    if (dw <= 0 || dh <= 0) {
        return false;
    }
    /* EXACTLY the scales ui_clock_face.c's legacy path derived. */
    uint16_t sx = (uint16_t)((uint32_t)dw * 256u / WP_W);
    uint16_t sy = (uint16_t)((uint32_t)dh * 256u / WP_H);

    lv_area_t a;
    lv_image_buf_get_transformed_area(&a, WP_W, WP_H, 0, sx, sy, pivot);
    int32_t tw = lv_area_get_width(&a);
    int32_t th = lv_area_get_height(&a);
    if (tw <= 0 || th <= 0 || tw > 4096 || th > 4096) {
        return false;
    }
    if (!s_out || s_out_w != tw || s_out_h != th) {
        free(s_out);
        s_out = wp_alloc((size_t)tw * (size_t)th * 3u); /* RGB565 plane + A8 tail */
        if (!s_out) {
            s_out_w = s_out_h = 0;
            s_out_on = false;
            return false;
        }
        memset(s_out, 0, (size_t)tw * (size_t)th * 3u);
        s_out_w = tw;
        s_out_h = th;
    }

    s_out_area = a;
    memset(&s_out_draw, 0, sizeof(s_out_draw));
    s_out_draw.pivot = *pivot;
    s_out_draw.scale_x = sx;
    s_out_draw.scale_y = sy;
    s_out_draw.rotation = 0;
    s_out_draw.antialias = false;   /* ui_clock_face sets the widget AA off too */
    s_out_on = true;

    wp_expand();    /* first frame before the 2 fps task ticks */

    memset(&s_out_dsc, 0, sizeof(s_out_dsc));
    s_out_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_out_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_out_dsc.header.w = tw;
    s_out_dsc.header.h = th;
    s_out_dsc.header.stride = tw * 2;
    s_out_dsc.data = s_out;
    s_out_dsc.data_size = (uint32_t)tw * (uint32_t)th * 2u;
    lv_image_set_src(wp, &s_out_dsc);
    return true;
}
#endif /* WP_PRESCALE */

#else /* !CONFIG_CLOCK_GLT_WALLPAPER: linkable no-op stubs */

void gltf_wallpaper_init(void)
{
}

void gltf_wallpaper_attach(lv_obj_t *img_or_null)
{
    (void)img_or_null;
}

bool gltf_wallpaper_step(uint16_t *out, int w, int h)
{
    (void)out; (void)w; (void)h;
    return false;
}

bool wp_task_body(uint16_t *fb)
{
    (void)fb;
    return false;
}

lv_image_dsc_t gltf_wallpaper_image_dsc;

#endif /* CONFIG_CLOCK_GLT_WALLPAPER */
