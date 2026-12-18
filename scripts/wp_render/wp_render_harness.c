/*
 * wp_render_harness.c — host gcc render harness for the glTF wallpaper.
 *
 * Compiles the REAL main/gltf_wallpaper.c UNMODIFIED (fake-IDF headers
 * in fake/: controllable esp_timer, heap_caps_malloc -> malloc with
 * PSRAM accounting, FreeRTOS stub that RECORDS task creation, LVGL
 * stub with the exact LVGL 9.6.0 lv_image_dsc_t layout) and links the
 * real GLB asset via `ld -r -b binary` — the same _binary_*_glb_*
 * symbols the on-target CMake EMBED_FILES step produces; byte-identity
 * of the linked asset vs the file is asserted before anything renders.
 *
 * The real 2 fps "gltf_wp" task body is replicated 1:1 (see
 * wp_task_tick, a line-for-line mirror of gltf_wp_task's loop body in
 * main/gltf_wallpaper.c): attach gating, CLOCK_MODE_ACTIVE gating,
 * gltf_wallpaper_step(), display_lock() / lv_obj_invalidate() /
 * display_unlock(). Driving the loop here (instead of a wall-clock
 * sleeping host thread) puts every frame on an EXACT point of the 20 s
 * orbit — deterministic, byte-reproducible frames.
 *
 * Timeline rendered (identical to the documented profile): 40 frames at
 * the task's own cadence t = 0.0 .. 19.5 s (2 fps, one revolution),
 * then night_standby (mode gate: pure black wallpaper layer) and
 * active_return (mode back to ACTIVE at t = 13.0 s — orbit phase
 * CONTINUES, must byte-match frame_0026).
 *
 * Every frame is rendered into a CANARY-GUARDED 200x120 framebuffer
 * (guards checked after each frame: no out-of-bounds writes), and
 * frame 0 is additionally rendered through gltf_wallpaper_image_dsc.data
 * — the exact buffer the UI attaches — and byte-compared.
 *
 * Output: PPM frames + stats.json into the harness build dir; the
 * machine verification + PNG + README generation is verify_render.py.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sdkconfig.h"          /* fake: CONFIG_CLOCK_GLT_WALLPAPER */
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>

#include "gltf_wallpaper.h"
#include "power_modes.h"
#include "display.h"

/* ---- the linked asset (ld -r -b binary; symbols as CMake produces) ---- */

#if defined(CONFIG_CLOCK_GLT_ASSET_SCFEFF)
extern const uint8_t wp_glb_start[] asm("_binary_scfeff_glb_start");
extern const uint8_t wp_glb_end[]   asm("_binary_scfeff_glb_end");
#define WP_GLB_ASSET "scfeff"
#elif defined(CONFIG_CLOCK_GLT_ASSET_SU0303)
extern const uint8_t wp_glb_start[] asm("_binary_su0303_glb_start");
extern const uint8_t wp_glb_end[]   asm("_binary_su0303_glb_end");
#define WP_GLB_ASSET "su0303"
#else
extern const uint8_t wp_glb_start[] asm("_binary_room_glb_start");
extern const uint8_t wp_glb_end[]   asm("_binary_room_glb_end");
#define WP_GLB_ASSET "room"
#endif

/* Framebuffer geometry (must match the renderer's WP_W/WP_H — asserted
 * below against the dsc header the renderer itself fills). */
#define WP_W 200
#define WP_H 120
#define WP_PX (WP_W * WP_H)
#define WP_BYTES (WP_PX * (int)sizeof(uint16_t))

/* Per-asset quality band for the frame checks: the room's 108 colored
 * triangles give >= 8 distinct RGB565 colors per frame. SU0303's and
 * SCFEFF's materials are TEXTURE-bound (baseColorTexture, embedded PNGs
 * decoded at bake): textured faces sample per-pixel texels x flat lambert
 * shade, so a working texture path lifts the frames well above the
 * 3-5 flat grays of the old textureless render — measured 21..30
 * distinct colors per frame over the su0303 orbit. >= 16 catches a
 * broken sampler (fallback grays) while leaving headroom for
 * visibility variation. Non-blankness asserted (>= 16 distinct,
 * non-black within the 5..98% band — note the covered pixels can include
 * genuinely BLACK texels, so non-black sits below the geometry coverage). */
#if defined(CONFIG_CLOCK_GLT_ASSET_SCFEFF) || defined(CONFIG_CLOCK_GLT_ASSET_SU0303)
#define WP_MIN_COLORS 16
#else
#define WP_MIN_COLORS 8
#endif

/* Canary guards: 512 uint16 before + after the framebuffer. */
#define GUARD_N 512
#define GUARD_VAL 0xDEADu

static int g_fail_count;
static int g_display_depth;     /* display_lock nesting (stub) */

static void check(int ok, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("%s: ", ok ? "PASS" : "FAIL");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    if (!ok) {
        g_fail_count++;
    }
}

/* ---- fake IDF / LVGL / app implementations ---------------------------- */

static int64_t g_time_us;
void wp_host_set_time_us(int64_t t) { g_time_us = t; }
int64_t esp_timer_get_time(void) { return g_time_us; }

static size_t g_psram_total;
size_t wp_host_psram_total(void) { return g_psram_total; }
static size_t g_psram_peak;
size_t wp_host_psram_peak(void) { return g_psram_peak; }
void *heap_caps_malloc(size_t size, uint32_t caps)
{
    (void)caps;   /* host: one heap; the SPIRAM flag feeds the accounting */
    g_psram_total += size;
    if (g_psram_total > g_psram_peak) {
        g_psram_peak = g_psram_total;
    }
    return malloc(size);
}

wp_task_rec_t wp_host_tasks[8];
int wp_host_task_count;
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name,
                       uint32_t stack_words, void *arg,
                       UBaseType_t prio, TaskHandle_t *out)
{
    (void)arg;
    if (wp_host_task_count >= 8) {
        return pdFAIL;
    }
    wp_host_tasks[wp_host_task_count++] = (wp_task_rec_t){
        fn, name, stack_words, prio };
    if (out) {
        *out = (TaskHandle_t)(intptr_t)(0x100 + wp_host_task_count);
    }
    return pdPASS;
}
void vTaskDelay(TickType_t ticks) { (void)ticks; /* loop driven externally */ }

int wp_host_invalidate_count;
lv_obj_t *wp_host_invalidate_last;
static int g_invalidate_locked;   /* was the last invalidate under lock? */
void lv_obj_invalidate(lv_obj_t *obj)
{
    wp_host_invalidate_last = obj;
    wp_host_invalidate_count++;
    g_invalidate_locked = (g_display_depth > 0);
}

/* power_modes / display — the real modules are not part of this
 * harness; the render task only needs their API surface. */
static clock_mode_t g_mode = CLOCK_MODE_ACTIVE;
void power_modes_set(clock_mode_t m) { g_mode = m; }
clock_mode_t power_modes_get(void) { return g_mode; }

static int g_display_lock_count, g_display_unlock_count;
void display_lock(void) { g_display_depth++; g_display_lock_count++; }
void display_unlock(void) { g_display_depth--; g_display_unlock_count++; }

/* ---- the task-loop replica --------------------------------------------- */

/* Stand-in for ui_clock_face.c's lv_image widget: only its address is
 * passed around (attach / invalidate), never dereferenced. */
static struct { int dummy; } g_img_widget;
static lv_obj_t *g_img_sentinel = (lv_obj_t *)&g_img_widget;

/* Mirror of the renderer's static s_img; every transition goes through
 * the REAL gltf_wallpaper_attach() (which sets the renderer's copy);
 * the mirror exists so the loop replica below can do the task's
 * volatile re-read. */
static lv_obj_t *g_img_mirror;

/* s_ready (static in gltf_wallpaper.c) is observable here as: the bake
 * succeeded AND the task spawned — exactly the two conditions init()
 * gates s_ready behind. The FreeRTOS stub records the spawn. */
static bool wp_ready(void) { return wp_host_task_count == 1; }

/*
 * ONE iteration of gltf_wp_task's loop (gltf_wallpaper.c:604-622),
 * replicated line-for-line (the 500 ms vTaskDelay cadence is driven by
 * the caller setting the fake clock to the frame's exact time):
 *   img = s_img (volatile read); if (!img || !s_ready) continue;
 *   if (power_modes_get() != CLOCK_MODE_ACTIVE) continue;
 *   if (!gltf_wallpaper_step(s_fb, WP_W, WP_H)) continue;
 *   display_lock(); if (s_img) lv_obj_invalidate(s_img); display_unlock();
 * Returns true when a frame was rendered (step ran + invalidated).
 */
static bool wp_task_tick(uint16_t *fb)
{
    lv_obj_t *img = g_img_mirror;                    /* volatile read */
    if (!img || !wp_ready()) {
        return false;                                /* idle: detached */
    }
    if (power_modes_get() != CLOCK_MODE_ACTIVE) {
        return false;                                /* idle: not ACTIVE */
    }
    if (!gltf_wallpaper_step(fb, WP_W, WP_H)) {
        return false;
    }
    display_lock();
    if (g_img_mirror) {                              /* re-read under lock */
        lv_obj_invalidate(g_img_mirror);
    }
    display_unlock();
    return true;
}

/* ---- guarded framebuffer + PPM + stats ---------------------------------- */

static uint16_t g_fb_guard[GUARD_N + WP_PX + GUARD_N];
static uint16_t *g_fb = g_fb_guard + GUARD_N;
static uint16_t g_prev[WP_PX];       /* previous frame (for mean|d|) */
static bool g_prev_valid;
static uint16_t g_frame_keep[WP_PX]; /* frame 0 (and 26) for cross-checks */

static void guards_fill(void)
{
    for (int i = 0; i < GUARD_N; i++) {
        g_fb_guard[i] = GUARD_VAL;
        g_fb_guard[GUARD_N + WP_PX + i] = GUARD_VAL;
    }
}

static bool guards_intact(void)
{
    for (int i = 0; i < GUARD_N; i++) {
        if (g_fb_guard[i] != GUARD_VAL ||
            g_fb_guard[GUARD_N + WP_PX + i] != GUARD_VAL) {
            return false;
        }
    }
    return true;
}

static void fb_sentinel(void)
{
    for (int i = 0; i < WP_PX; i++) {
        g_fb[i] = 0xABABu;
    }
}

static bool fb_is_sentinel(void)
{
    for (int i = 0; i < WP_PX; i++) {
        if (g_fb[i] != 0xABABu) {
            return false;
        }
    }
    return true;
}

static void write_ppm(const char *path, const uint16_t *fb)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        perror(path);
        exit(2);
    }
    fprintf(f, "P6\n%d %d\n255\n", WP_W, WP_H);
    for (int i = 0; i < WP_PX; i++) {
        uint16_t p = fb[i];
        int r5 = (p >> 11) & 0x1F, g6 = (p >> 5) & 0x3F, b5 = p & 0x1F;
        uint8_t rgb[3] = {
            (uint8_t)((r5 << 3) | (r5 >> 2)),
            (uint8_t)((g6 << 2) | (g6 >> 4)),
            (uint8_t)((b5 << 3) | (b5 >> 2)),
        };
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
}

typedef struct {
    bool rendered;
    double non_black_pct;
    int distinct;
    double mean_d;         /* vs previous frame */
    double changed_pct;    /* vs previous frame */
    double render_ms;
} frame_stat_t;

/* Stats over a 200x120 RGB565 framebuffer: non-black fraction,
 * distinct packed RGB565 colors, and (when prev != NULL) the mean
 * per-pixel channel delta |dR|+|dG|+|dB|)/3 plus the fraction of
 * pixels that changed at all. Same definitions the prior run
 * documented (calibrated against its PNGs). */
static void fb_stats(const uint16_t *fb, const uint16_t *prev,
                     frame_stat_t *st)
{
    static uint8_t seen[65536];
    memset(seen, 0, sizeof(seen));
    int black = 0, distinct = 0, changed = 0;
    double dsum = 0.0;
    for (int i = 0; i < WP_PX; i++) {
        uint16_t p = fb[i];
        if (p == 0) {
            black++;
        }
        if (!seen[p]) {
            seen[p] = 1;
            distinct++;
        }
        if (prev) {
            int pr = ((prev[i] >> 11) & 0x1F) << 3; pr |= pr >> 5;
            int pg = ((prev[i] >> 5) & 0x3F) << 2; pg |= pg >> 6;
            int pb = (prev[i] & 0x1F) << 3;       pb |= pb >> 5;
            int cr = ((p >> 11) & 0x1F) << 3; cr |= cr >> 5;
            int cg = ((p >> 5) & 0x3F) << 2; cg |= cg >> 6;
            int cb = (p & 0x1F) << 3;         cb |= cb >> 5;
            int dr = pr > cr ? pr - cr : cr - pr;
            int dg = pg > cg ? pg - cg : cg - pg;
            int db = pb > cb ? pb - cb : cb - pb;
            if (dr || dg || db) {
                changed++;
            }
            dsum += (dr + dg + db) / 3.0;
        }
    }
    st->non_black_pct = 100.0 * (WP_PX - black) / WP_PX;
    st->distinct = distinct;
    if (prev) {
        st->mean_d = dsum / WP_PX;
        st->changed_pct = 100.0 * changed / WP_PX;
    }
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static FILE *g_json;

static void json_frame(const char *name, int64_t t_us,
                       const frame_stat_t *st, int last)
{
    fprintf(g_json,
            "  {\"name\": \"%s\", \"t_us\": %lld, \"rendered\": %s, "
            "\"non_black_pct\": %.3f, \"distinct\": %d, "
            "\"mean_d\": %.3f, \"changed_pct\": %.3f, "
            "\"render_ms\": %.3f}%s\n",
            name, (long long)t_us, st->rendered ? "true" : "false",
            st->non_black_pct, st->distinct,
            st->mean_d, st->changed_pct, st->render_ms,
            last ? "" : ",");
}

/* One task tick at time t: render into the guarded fb (guards proven
 * around the step), record stats, keep the previous frame. */
static frame_stat_t render_one(const char *ppm_path, const char *name,
                                int64_t t_us)
{
    frame_stat_t st = {0};
    wp_host_set_time_us(t_us);
    guards_fill();
    fb_sentinel();
    double t0 = now_ms();
    st.rendered = wp_task_tick(g_fb);
    st.render_ms = now_ms() - t0;
    check(guards_intact(), "canary guards intact after %s", name);
    if (st.rendered) {
        fb_stats(g_fb, g_prev_valid ? g_prev : NULL, &st);
        memcpy(g_prev, g_fb, WP_BYTES);
        g_prev_valid = true;
    } else {
        check(fb_is_sentinel(), "%s gated: step never touched the fb", name);
    }
    write_ppm(ppm_path, g_fb);
    return st;
}

/* ---- main ---------------------------------------------------------------- */

static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fprintf(stderr, "short read on %s\n", path);
        exit(2);
    }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

int main(int argc, char **argv)
{
    const char *glb_path = argc > 1 ? argv[1]
                                   : "main/assets/room.glb";
    const char *out_dir = argc > 2 ? argv[2]
                                   : "scripts/wp_render/build/frames";
    char path[512], name[64];

    printf("wp_render harness — asset %s (%s)\n", WP_GLB_ASSET, glb_path);

    /* 1. Linked-asset byte identity (ld -r -b binary vs the file). */
    size_t file_len;
    uint8_t *file_bytes = read_file(glb_path, &file_len);
    size_t linked_len = (size_t)(wp_glb_end - wp_glb_start);
    check(linked_len == file_len,
          "linked GLB size %zu == file size %zu", linked_len, file_len);
    check(memcmp(wp_glb_start, file_bytes, file_len) == 0,
          "linked GLB bytes identical to %s", glb_path);

    /* 2. init (idempotence check included). */
    wp_host_set_time_us(0);
    gltf_wallpaper_init();
    gltf_wallpaper_init();   /* second call must be a no-op */
    check(wp_host_task_count == 1,
          "one task recorded (spawned by init; idempotent re-init)");
    check(wp_host_task_count == 1 &&
          strcmp(wp_host_tasks[0].name, "gltf_wp") == 0 &&
          wp_host_tasks[0].stack_words == 6144 &&
          wp_host_tasks[0].prio == tskIDLE_PRIORITY + 1,
          "task record: name gltf_wp, stack 6144 words, prio %d",
          tskIDLE_PRIORITY + 1);

    /* 3. The public descriptor: exact fields the UI's lv_image reads. */
    check(gltf_wallpaper_image_dsc.header.magic == LV_IMAGE_HEADER_MAGIC &&
          gltf_wallpaper_image_dsc.header.cf == LV_COLOR_FORMAT_RGB565 &&
          gltf_wallpaper_image_dsc.header.w == WP_W &&
          gltf_wallpaper_image_dsc.header.h == WP_H &&
          gltf_wallpaper_image_dsc.header.stride == WP_W * 2 &&
          gltf_wallpaper_image_dsc.data_size == (uint32_t)WP_BYTES &&
          gltf_wallpaper_image_dsc.data != NULL,
          "image dsc: magic 0x19, RGB565, %dx%d, stride %d, %d bytes",
          WP_W, WP_H, WP_W * 2, WP_BYTES);

    /* 4. Gating pre-roll: the task's two continue paths, proven. */
    snprintf(path, sizeof(path), "%s/stats.json", out_dir);
    g_json = fopen(path, "w");
    if (!g_json) {
        perror(path);
        return 2;
    }
    fprintf(g_json, "{\"asset\": \"%s\", \"glb_bytes\": %zu, \"frames\": [\n",
            WP_GLB_ASSET, file_len);

    wp_host_set_time_us(0);
    fb_sentinel();
    check(wp_task_tick(g_fb) == false && fb_is_sentinel(),
          "t=0 detached (no lv_image): idle, no render");
    gltf_wallpaper_attach(g_img_sentinel);
    g_img_mirror = g_img_sentinel;
    power_modes_set(CLOCK_MODE_NIGHT_STANDBY);
    check(wp_task_tick(g_fb) == false && fb_is_sentinel(),
          "t=0 NIGHT_STANDBY with image attached: idle, no render");
    check(wp_host_invalidate_count == 0,
          "zero lv_obj_invalidate calls while gated");
    power_modes_set(CLOCK_MODE_ACTIVE);

    /* 5. The documented timeline: 40 frames, t = 0.0 .. 19.5 s @ 2 fps. */
    frame_stat_t st;
    double worst_ms = 0.0, sum_ms = 0.0;
    double nb_min = 1e9, nb_max = -1e9, nb_sum = 0.0;
    for (int f = 0; f < 40; f++) {
        snprintf(path, sizeof(path), "%s/frame_%04d.ppm", out_dir, f);
        snprintf(name, sizeof(name), "frame_%04d.ppm", f);
        st = render_one(path, name, (int64_t)f * 500000LL);
        check(st.rendered, "frame %02d (t=%.1fs): rendered", f, f * 0.5);
        check(st.distinct >= WP_MIN_COLORS && st.non_black_pct >= 5.0 &&
              st.non_black_pct <= 98.0,
              "frame %02d: %d colors, %.1f%% non-black (>=%d, 5..98%%)",
              f, st.distinct, st.non_black_pct, WP_MIN_COLORS);
        check(wp_host_invalidate_count == f + 1,
              "frame %02d: invalidate #%d (exactly one per frame)",
              f, wp_host_invalidate_count);
        check(g_invalidate_locked, "frame %02d: invalidate held the lock", f);
        if (f > 0) {
            check(st.changed_pct > 0.0 && st.changed_pct < 100.0 &&
                  st.mean_d > 0.0,
                  "frame %02d vs %02d: %.1f%% changed, mean|d| %.2f "
                  "(neither identical nor noise)", f, f - 1,
                  st.changed_pct, st.mean_d);
        }
        if (f == 0) {
            memcpy(g_frame_keep, g_fb, WP_BYTES);
        }
        json_frame(name, (int64_t)f * 500000LL, &st, 0);
        if (st.render_ms > worst_ms) worst_ms = st.render_ms;
        sum_ms += st.render_ms;
        nb_min = fmin(nb_min, st.non_black_pct);
        nb_max = fmax(nb_max, st.non_black_pct);
        nb_sum += st.non_black_pct;
    }

    /* 6. night_standby: mode gate closed -> pure black layer. The
     * render task is gated off and build_face() attaches no image, so
     * the wallpaper layer the screen shows is pure black. */
    power_modes_set(CLOCK_MODE_NIGHT_STANDBY);
    snprintf(path, sizeof(path), "%s/night_standby.ppm", out_dir);
    st = render_one(path, "night_standby.ppm", 19750000LL);
    check(!st.rendered, "night_standby (t=19.75s): gated off, no render");
    {
        /* the layer as the UI shows it: 100% black */
        static uint16_t black[WP_PX];
        memset(black, 0, sizeof(black));
        write_ppm(path, black);
        frame_stat_t nst = {false, 0.0, 1, 0.0, 0.0, 0.0};
        fb_stats(black, g_prev, &nst);
        check(nst.non_black_pct == 0.0 && nst.distinct == 1,
              "night_standby frame is 100%% black");
        json_frame("night_standby.ppm", 19750000LL, &nst, 0);
        /* the shown layer is black from here on: the resume frame is
         * compared against it (matching the documented profile). */
        memcpy(g_prev, black, WP_BYTES);
        g_prev_valid = true;
    }

    /* 7. active_return: back to ACTIVE at t = 13.0 s — orbit phase
     * CONTINUES (esp_timer never restarts), so this must byte-match
     * frame_0026 (t = 13.0 s in the cycle). */
    power_modes_set(CLOCK_MODE_ACTIVE);
    snprintf(path, sizeof(path), "%s/active_return.ppm", out_dir);
    st = render_one(path, "active_return.ppm", 13000000LL);
    check(st.rendered, "active_return (t=13.0s): rendered after resume");
    {   /* orbit phase continued, not restarted: the resumed frame must
         * be byte-identical to frame_0026 (t = 13.0 s in the cycle) */
        static uint16_t frame26[WP_PX];
        snprintf(path, sizeof(path), "%s/frame_0026.ppm", out_dir);
        FILE *f26 = fopen(path, "rb");
        int ok26 = 0;
        if (f26) {
            char hdr[16];
            ok26 = fread(hdr, 1, 15, f26) == 15 &&
                   memcmp(hdr, "P6\n200 120\n255\n", 15) == 0;
            for (int i = 0; ok26 && i < WP_PX; i++) {
                uint8_t rgb[3];
                if (fread(rgb, 1, 3, f26) != 3) {
                    ok26 = 0;
                    break;
                }
                frame26[i] = (uint16_t)(((rgb[0] & 0xF8) << 8) |
                                        ((rgb[1] & 0xFC) << 3) |
                                        (rgb[2] >> 3));
            }
            fclose(f26);
        }
        check(ok26 && memcmp(g_fb, frame26, WP_BYTES) == 0,
              "active_return(t=13.0s) == frame_0026 byte-identical");
    }
    json_frame("active_return.ppm", 13000000LL, &st, 1);

    /* 8. Frame 0 through the EXACT buffer the UI attaches
     * (gltf_wallpaper_image_dsc.data) — byte-compared vs the guarded
     * frame_0000 render. */
    wp_host_set_time_us(0);
    check(gltf_wallpaper_step((uint16_t *)(uintptr_t)
                              gltf_wallpaper_image_dsc.data, WP_W, WP_H),
          "frame 0 re-render through image_dsc.data");
    check(memcmp(gltf_wallpaper_image_dsc.data, g_frame_keep, WP_BYTES) == 0,
          "image_dsc.data frame == guarded frame_0000 (byte-identical)");

    fprintf(g_json, "],\n");
    fprintf(g_json, "\"psram_total_bytes\": %zu,\n", wp_host_psram_total());
    fprintf(g_json, "\"psram_peak_bytes\": %zu,\n", wp_host_psram_peak());
    fprintf(g_json, "\"non_black_pct\": {\"min\": %.3f, \"max\": %.3f, "
            "\"avg\": %.3f},\n", nb_min, nb_max, nb_sum / 40.0);
    fprintf(g_json, "\"timing\": {\"worst_ms\": %.3f, \"avg_ms\": %.3f},\n",
            worst_ms, sum_ms / 40.0);
    fprintf(g_json, "\"task\": {\"name\": \"%s\", \"stack_words\": %u, "
            "\"prio\": %u},\n",
            wp_host_tasks[0].name, wp_host_tasks[0].stack_words,
            wp_host_tasks[0].prio);
    fprintf(g_json, "\"invalidate_calls\": %d, \"display_locks\": %d, "
            "\"display_unlocks\": %d, \"failures\": %d}\n",
            wp_host_invalidate_count, g_display_lock_count,
            g_display_unlock_count, g_fail_count);
    fclose(g_json);

    printf("PSRAM-capped allocations: %zu bytes via heap_caps_malloc\n",
           wp_host_psram_total());
    printf("non-black range %.1f%%..%.1f%%, avg %.1f%%\n",
           nb_min, nb_max, nb_sum / 40.0);
    printf("host render time: worst %.2f ms, avg %.2f ms per frame "
           "(x86-64 gcc -O2)\n", worst_ms, sum_ms / 40.0);
    printf("%s: %d failure(s)\n", g_fail_count ? "FAILURES" : "ALL PASS",
           g_fail_count);
    free(file_bytes);
    return g_fail_count ? 1 : 0;
}
