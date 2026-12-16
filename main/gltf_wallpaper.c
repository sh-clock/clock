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
 *                         arrays (positions, colors, flattened
 *                         indices), compute per-face normals and resolve
 *                         flat lambert shading ONCE per triangle
 *                         (static scene + static light), then spawn the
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
 *            accumulators — no per-pixel float math; sample points are
 *            integer pixel coords, shared edges may double-draw (opaque,
 *            harmless) but never gap.
 *
 * Asset tolerance (needed by the SU0303 test asset; every rule below
 * is a NO-OP for room.glb, whose frames are bit-identical before and
 * after — verified by the scripts/wp_render host harness):
 *   nodes   mesh nodes nested under group nodes are walked depth-first
 *           (parents before children, document order). room.glb is a
 *           flat scene, so the order is unchanged.
 *   colors  per-vertex COLOR_0 first; absent that the material's
 *           baseColorFactor as a per-primitive constant color (glTF
 *           default [1,1,1]); absent that white. KNOWN LIMITATION: the
 *           software rasterizer has no texture support — materials
 *           whose color lives in baseColorTexture (all four SU0303
 *           materials, PNG textures embedded in the GLB) render as
 *           flat white shaded only by the lambert term (grayscale).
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

#include "gltf_wallpaper.h"
#include "power_modes.h"
#include "display.h"

#if CONFIG_CLOCK_GLT_WALLPAPER

#define CGLTF_IMPLEMENTATION
#include "cgltf.h"

/* Embedded GLB (CMake EMBED_FILES assets/<asset>.glb): the room scene
 * (default) or the SU0303 test asset, per CLOCK_GLT_ASSET. */
#if CONFIG_CLOCK_GLT_ASSET_SU0303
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
#define WP_NEAR         0.05f   /* m; near-plane clip distance */
#define WP_CAM_R        1.25f   /* orbit radius, m */
#define WP_CAM_Y        1.60f   /* eye height, m */
#define WP_TGT_Y        0.62f   /* look-at height, m */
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

/* Baked triangle: world-space verts + flat-shaded RGB565 color. */
typedef struct {
    float v[9];         /* x0,y0,z0, x1,y1,z1, x2,y2,z2 (world) */
    uint16_t color;
} wp_tri_t;

/* Per-frame projected triangle (screen space, 16.16) for sorting/fill. */
typedef struct {
    int64_t x[3];
    int64_t y[3];
    float z;            /* mean view depth for the painter's sort */
    uint16_t color;
} wp_draw_t;

static bool s_inited;               /* init ran (idempotence latch) */
static bool s_ready;                /* parse + alloc + task succeeded */
static int s_tri_count;
static wp_tri_t *s_tris;            /* PSRAM, s_tri_count entries */
static wp_draw_t *s_draw;           /* PSRAM scratch, <= WP_MAX_TRIS */
static uint16_t *s_fb;              /* PSRAM framebuffer WP_W x WP_H */
static TaskHandle_t s_task;
static lv_obj_t *volatile s_img;    /* lv_image to invalidate (or NULL) */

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

static uint16_t wp_rgb565(float r, float g, float b)
{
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

/* Depth-first scene flattening: glTF scenes may nest mesh nodes under
 * group nodes (the SU0303 asset has 40 empty root nodes with every mesh
 * on a child). Mesh-bearing nodes are collected parents-before-
 * children in document order; for a flat scene like room.glb the list
 * is exactly the old sc->nodes iteration order. */
typedef struct {
    const cgltf_node **v;   /* PSRAM, cap entries */
    cgltf_size n, cap;
} wp_nodes_t;

static void wp_collect_nodes(wp_nodes_t *l, const cgltf_node *node)
{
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
            if (!pa) {
                continue;
            }
            nverts += pa->count;
            nidx += pr->indices ? pr->indices->count : 3 * pa->count;
        }
    }
    if (nidx == 0 || nverts == 0) {
        ESP_LOGE(TAG, "empty scene");
        free(nodes.v);
        cgltf_free(g);
        return false;
    }
    const size_t nfaces = nidx / 3;

    /* PSRAM working arrays: positions, per-vertex colors, flattened
     * indices, per-face normals, per-face emissive flags, per-face
     * areas (for the deterministic over-cap selection below). */
    float *pos = wp_alloc(nverts * 3 * sizeof(float));
    float *col = wp_alloc(nverts * 3 * sizeof(float));
    uint32_t *idx = wp_alloc(nidx * sizeof(uint32_t));
    float *nrm = wp_alloc(nfaces * 3 * sizeof(float));
    uint8_t *emis = wp_alloc(nfaces);
    float *area = wp_alloc(nfaces * sizeof(float));
    if (!pos || !col || !idx || !nrm || !emis || !area) {
        ESP_LOGE(TAG, "parse arrays: no mem");
        free(pos); free(col); free(idx); free(nrm); free(emis); free(area);
        free(nodes.v);
        cgltf_free(g);
        return false;
    }

    /* Pass 2: read positions/colors (node world transforms applied),
     * flatten indices. */
    size_t vi = 0, ii = 0, fi = 0;
    unsigned tex_only = 0;   /* prims whose color lives in a texture */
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
                if (!pa) {
                    continue;
                }
                bool em = pr->material &&
                    (pr->material->emissive_factor[0] > 0.01f ||
                     pr->material->emissive_factor[1] > 0.01f ||
                     pr->material->emissive_factor[2] > 0.01f);
                /* Color source order: per-vertex COLOR_0, then the
                 * material's baseColorFactor (glTF default [1,1,1]),
                 * then white. KNOWN LIMITATION: baseColorTexture is NOT
                 * supported — a texture-only material renders as flat
                 * white under the lambert shading (grayscale). */
                float base[3] = {1.0f, 1.0f, 1.0f};
                if (!ca && pr->material) {
                    base[0] = pr->material->pbr_metallic_roughness.base_color_factor[0];
                    base[1] = pr->material->pbr_metallic_roughness.base_color_factor[1];
                    base[2] = pr->material->pbr_metallic_roughness.base_color_factor[2];
                    if (pr->material->pbr_metallic_roughness.base_color_texture.texture) {
                        tex_only++;
                    }
                }

            size_t vbase = vi;
            for (cgltf_size v = 0; v < pa->count; v++) {
                cgltf_float p[3];
                if (!cgltf_accessor_read_float(pa, v, p, 3)) {
                    goto read_fail;
                }
                /* column-major world matrix (cgltf) */
                pos[vi * 3 + 0] = m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12];
                pos[vi * 3 + 1] = m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13];
                pos[vi * 3 + 2] = m[2] * p[0] + m[6] * p[1] + m[10] * p[2] + m[14];
                if (ca && cgltf_accessor_read_float(ca, v, &col[vi * 3], 3)) {
                    /* got per-vertex color */
                } else {
                    col[vi * 3 + 0] = base[0];
                    col[vi * 3 + 1] = base[1];
                    col[vi * 3 + 2] = base[2];
                }
                vi++;
            }

            size_t n = pr->indices ? pr->indices->count : 3 * pa->count;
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
                emis[fi++] = em ? 1 : 0;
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
        if (d2 > WP_CAM_R * WP_CAM_R) {
            float half = bmax[0] - bmin[0];
            for (int a = 1; a < 3; a++) {
                if (bmax[a] - bmin[a] > half) { half = bmax[a] - bmin[a]; }
            }
            half *= 0.5f;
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
    if (tex_only) {
        ESP_LOGW(TAG, "%u prims have texture-only materials: flat white "
                 "shading (no texture support in the rasterizer)", tex_only);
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
            free(pos); free(col); free(idx); free(nrm); free(emis);
            free(area); free(nodes.v);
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
        free(pos); free(col); free(idx); free(nrm); free(emis);
        free(area); free(sel); free(nodes.v);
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
        float r = col[i0 * 3 + 0], gc = col[i0 * 3 + 1], b = col[i0 * 3 + 2];
        if (!emis[f]) {
            float lam = nrm[3 * f + 0] * L[0] + nrm[3 * f + 1] * L[1] +
                        nrm[3 * f + 2] * L[2];
            if (lam < 0.0f) {
                lam = 0.0f;
            }
            float sh = WP_AMBIENT + WP_DIFFUSE * lam;
            r *= sh; gc *= sh; b *= sh;
        }
        t->color = wp_rgb565(r, gc, b);
    }

    free(pos); free(col); free(idx); free(nrm); free(emis);
    free(area); free(sel); free(nodes.v);
    cgltf_free(g);
    ESP_LOGI(TAG, "baked %d tris (%u skipped over cap %d)",
             s_tri_count, (unsigned)(nfaces > WP_MAX_TRIS ? nfaces - WP_MAX_TRIS : 0),
             WP_MAX_TRIS);
    return true;

read_fail:
    ESP_LOGE(TAG, "accessor read failed");
    free(pos); free(col); free(idx); free(nrm); free(emis);
    free(area); free(nodes.v);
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
     * fragments simply keep the whole triangle's color. Output polygon:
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
        int cn = 0;
        for (int k = 0; k < 3; k++) {
            int k2 = (k + 1) % 3;
            bool in_a = cvz[k] >= near_fx;
            bool in_b = cvz[k2] >= near_fx;
            if (in_a) {
                px[cn] = cvx[k];
                py[cn] = cvy[k];
                pz[cn] = cvz[k];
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
     * twice — opaque overdraw, no gaps). */
    for (int i = 0; i < n; i++) {
        const wp_draw_t *d = &s_draw[i];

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
         * E by (delta << WP_FX_SHIFT), not by the raw fixed delta. */
        int64_t stepx01 = dy01 << WP_FX_SHIFT, stepy01 = dx01 << WP_FX_SHIFT;
        int64_t stepx12 = dy12 << WP_FX_SHIFT, stepy12 = dx12 << WP_FX_SHIFT;
        int64_t stepx20 = dy20 << WP_FX_SHIFT, stepy20 = dx20 << WP_FX_SHIFT;
        int64_t px = (int64_t)x0 << WP_FX_SHIFT;
        int64_t py = (int64_t)y0 << WP_FX_SHIFT;
        int64_t e01 = dx01 * (py - d->y[0]) - dy01 * (px - d->x[0]);
        int64_t e12 = dx12 * (py - d->y[1]) - dy12 * (px - d->x[1]);
        int64_t e20 = dx20 * (py - d->y[2]) - dy20 * (px - d->x[2]);

        for (int y = y0; y <= y1; y++) {
            int64_t a = e01, b = e12, c = e20;
            uint16_t *row = &out[(size_t)y * w + x0];
            for (int x = x0; x <= x1; x++, row++) {
                if (a <= 0 && b <= 0 && c <= 0) {
                    *row = d->color;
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

/* ---- render task ------------------------------------------------------- */

static void gltf_wp_task(void *arg)
{
    (void)arg;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(500));            /* 2 fps */

        lv_obj_t *img = s_img;                    /* volatile read */
        if (!img || !s_ready) {
            continue;                             /* idle: detached */
        }
        if (power_modes_get() != CLOCK_MODE_ACTIVE) {
            continue;                             /* idle: not ACTIVE */
        }
        if (!gltf_wallpaper_step(s_fb, WP_W, WP_H)) {
            continue;
        }
        display_lock();
        if (s_img) {                              /* re-read under lock */
            lv_obj_invalidate(s_img);
        }
        display_unlock();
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

lv_image_dsc_t gltf_wallpaper_image_dsc;

#endif /* CONFIG_CLOCK_GLT_WALLPAPER */
