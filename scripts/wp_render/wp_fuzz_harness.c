/*
 * wp_fuzz_harness.c — hostile-asset + lifecycle stress driver for the
 * glTF wallpaper (companion of scripts/wp_render/wp_render_harness.c).
 *
 * Compiles the REAL main/gltf_wallpaper.c + main/gltf_tex.c unmodified
 * (same fake-IDF headers) but, instead of `ld -r -b binary`, provides
 * the _binary_room_glb_* symbols as aliases of an EXACT-SIZE global
 * buffer that the driver fills from the GLB file at startup. Because
 * that buffer is a compiler-generated global, ASan puts a redzone right
 * behind it: every hostile access that runs past the end of the asset
 * blob (out-of-range bufferView / accessor offsets) is reported as a
 * global-buffer-overflow instead of silently reading the binary.
 *
 * Modes (argv[3]):
 *   orbit (default) — bake + the documented 40-frame orbit + gating +
 *                     20 s periodicity + active_return, all into a
 *                     canary-guarded framebuffer; PPMs + summary.
 *   lifecycle        — 1000x init/attach/detach cycles (the module has
 *                     no deinit by design; init latches, attach/detach
 *                     is the runtime lifecycle). Run under ASan: the
 *                     exit leak report must be clean.
 *   flap             — 1000x mode flapping ACTIVE/NIGHT_SLEEP/DAY_IDLE/
 *                     NIGHT_STANDBY; only ACTIVE may render; fb stays
 *                     canary-clean, night modes never touch it.
 *   longrun          — 3 h at 2 fps (21,600 frames): every frame must
 *                     byte-match the 20 s orbit period prediction
 *                     (frame[i] == frame[i % 40]).
 *
 * A SIGALRM watchdog fires after --alarm seconds (default 8) so an
 * infinite traversal exits with rc 42 even without the runner timeout;
 * the runner additionally kills at 10 s (any hang > 10 s = hang).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "sdkconfig.h"
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>

#include "gltf_wallpaper.h"
#include "power_modes.h"
#include "display.h"

/* ---- the linked asset: exact-size ASan-guarded blob --------------------- */

#ifndef WP_FUZZ_BLOB_SIZE
#define WP_FUZZ_BLOB_SIZE 4096
#endif

#define WP_STR2(x) #x
#define WP_STR(x) WP_STR2(x)

#if defined(CONFIG_CLOCK_GLT_ASSET_SCFEFF)
#define WP_FUZZ_START_SYM _binary_scfeff_glb_start
#define WP_FUZZ_END_SYM   _binary_scfeff_glb_end
#elif defined(CONFIG_CLOCK_GLT_ASSET_SU0303)
#define WP_FUZZ_START_SYM _binary_su0303_glb_start
#define WP_FUZZ_END_SYM   _binary_su0303_glb_end
#else
#define WP_FUZZ_START_SYM _binary_room_glb_start
#define WP_FUZZ_END_SYM   _binary_room_glb_end
#endif

/* Filled from the GLB file before gltf_wallpaper_init() runs. ASan
 * instruments it (global redzone right after WP_FUZZ_BLOB_SIZE). */
uint8_t wp_fuzz_blob[WP_FUZZ_BLOB_SIZE] __attribute__((aligned(32)));

/* Symbol aliases the renderer links against (what CMake EMBED_FILES /
 * `ld -r -b binary` would define). */
__asm__(
    ".globl " WP_STR(WP_FUZZ_START_SYM) "\n"
    ".set   " WP_STR(WP_FUZZ_START_SYM) ", wp_fuzz_blob\n"
    ".globl " WP_STR(WP_FUZZ_END_SYM) "\n"
    ".set   " WP_STR(WP_FUZZ_END_SYM) ", wp_fuzz_blob + " WP_STR(WP_FUZZ_BLOB_SIZE) "\n"
);

/* ---- framebuffer + guards (same discipline as wp_render_harness.c) ----- */

#define WP_W 200
#define WP_H 120
#define WP_PX (WP_W * WP_H)
#define WP_BYTES (WP_PX * (int)sizeof(uint16_t))
#define GUARD_N 512
#define GUARD_VAL 0xDEADu

static int g_fail_count;
static int g_display_depth;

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
void *heap_caps_malloc(size_t size, uint32_t caps)
{
    (void)caps;
    g_psram_total += size;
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
void vTaskDelay(TickType_t ticks) { (void)ticks; }

int wp_host_invalidate_count;
static int g_invalidate_locked;
void lv_obj_invalidate(lv_obj_t *obj)
{
    (void)obj;
    wp_host_invalidate_count++;
    g_invalidate_locked = (g_display_depth > 0);
}

static clock_mode_t g_mode = CLOCK_MODE_ACTIVE;
void power_modes_set(clock_mode_t m) { g_mode = m; }
clock_mode_t power_modes_get(void) { return g_mode; }

static int g_display_lock_count, g_display_unlock_count;
void display_lock(void) { g_display_depth++; g_display_lock_count++; }
void display_unlock(void) { g_display_depth--; g_display_unlock_count++; }

/* ---- the task-loop replica (1:1 gltf_wp_task body) --------------------- */

static struct { int dummy; } g_img_widget;
static lv_obj_t *g_img_sentinel = (lv_obj_t *)&g_img_widget;
static lv_obj_t *g_img_mirror;

static bool wp_ready(void) { return wp_host_task_count == 1; }

static bool wp_task_tick(uint16_t *fb)
{
    lv_obj_t *img = g_img_mirror;                    /* volatile read */
    if (!img || !wp_ready()) {
        return false;
    }
    if (power_modes_get() != CLOCK_MODE_ACTIVE) {
        return false;
    }
    if (!gltf_wallpaper_step(fb, WP_W, WP_H)) {
        return false;
    }
    display_lock();
    if (g_img_mirror) {
        lv_obj_invalidate(g_img_mirror);
    }
    display_unlock();
    return true;
}

/* ---- guarded framebuffer ------------------------------------------------ */

static uint16_t g_fb_guard[GUARD_N + WP_PX + GUARD_N];
static uint16_t *g_fb = g_fb_guard + GUARD_N;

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

/* ---- watchdog ------------------------------------------------------------ */

static void on_alarm(int sig)
{
    (void)sig;
    const char msg[] = "HANG: watchdog fired (traversal did not finish)\n";
    ssize_t rc = write(1, msg, sizeof(msg) - 1);
    (void)rc;
    _exit(42);
}

/* ---- modes --------------------------------------------------------------- */

static int mode_orbit(const char *glb_path, const char *out_dir)
{
    /* byte identity of the blob vs the file */
    FILE *f = fopen(glb_path, "rb");
    if (!f) {
        perror(glb_path);
        return 2;
    }
    uint8_t tmp[WP_FUZZ_BLOB_SIZE];
    size_t n = fread(tmp, 1, sizeof(tmp), f);
    fclose(f);
    check(n == WP_FUZZ_BLOB_SIZE && memcmp(tmp, wp_fuzz_blob, n) == 0,
          "blob %zu bytes, identical to %s", n, glb_path);

    gltf_wallpaper_init();
    gltf_wallpaper_init();   /* idempotent */
    const bool baked = wp_host_task_count == 1;
    printf("FUZZINFO: task_count=%d bake=%s\n", wp_host_task_count,
           baked ? "ok" : "refused");

    if (!baked) {
        /* refused: step() must refuse too and never touch the fb */
        fb_sentinel();
        guards_fill();
        check(gltf_wallpaper_step(g_fb, WP_W, WP_H) == false &&
              fb_is_sentinel() && guards_intact(),
              "bake refused: step false, fb untouched, guards intact");
        check(wp_host_invalidate_count == 0, "no invalidates when refused");
        printf("FUZZRESULT: bake=refused rendered=0\n");
        printf("FAILURES: %d\n", g_fail_count);
        return g_fail_count ? 1 : 0;
    }

    /* image dsc sanity */
    check(gltf_wallpaper_image_dsc.header.magic == LV_IMAGE_HEADER_MAGIC &&
          gltf_wallpaper_image_dsc.header.cf == LV_COLOR_FORMAT_RGB565 &&
          gltf_wallpaper_image_dsc.header.w == WP_W &&
          gltf_wallpaper_image_dsc.header.h == WP_H &&
          gltf_wallpaper_image_dsc.header.stride == WP_W * 2 &&
          gltf_wallpaper_image_dsc.data_size == (uint32_t)WP_BYTES &&
          gltf_wallpaper_image_dsc.data != NULL,
          "image dsc sane after bake");

    /* gating pre-roll */
    fb_sentinel();
    check(wp_task_tick(g_fb) == false && fb_is_sentinel(),
          "t=0 detached: idle");
    gltf_wallpaper_attach(g_img_sentinel);
    g_img_mirror = g_img_sentinel;
    for (clock_mode_t m = (clock_mode_t)(CLOCK_MODE_ACTIVE + 1);
         m < CLOCK_MODE_ALARM; m = (clock_mode_t)(m + 1)) {
        power_modes_set(m);
        check(wp_task_tick(g_fb) == false && fb_is_sentinel(),
              "mode %d gated: idle, fb untouched", (int)m);
    }
    power_modes_set(CLOCK_MODE_ACTIVE);

    /* 80 frames: t = 0..39.5 s; frame[i+40] must equal frame[i]
     * (20 s orbit periodicity, byte-identical, same rendered flag). */
    static uint16_t ref[40][WP_PX];
    bool ref_rendered[40] = {false};
    int rendered_frames = 0, periodic_mismatch = 0;
    char path[512];
    for (int i = 0; i < 80; i++) {
        snprintf(path, sizeof(path), "%s/frame_%04d.ppm", out_dir, i % 40);
        wp_host_set_time_us((int64_t)i * 500000LL);
        guards_fill();
        fb_sentinel();
        bool r = wp_task_tick(g_fb);
        check(guards_intact(), "guards intact, frame %d", i);
        if (r) {
            rendered_frames++;
        }
        if (i < 40) {
            ref_rendered[i] = r;
            if (r) {
                memcpy(ref[i], g_fb, WP_BYTES);
                write_ppm(path, g_fb);
            }
        } else {
            int j = i - 40;
            bool same = (r == ref_rendered[j]);
            if (same && r) {
                same = memcmp(g_fb, ref[j], WP_BYTES) == 0;
            }
            if (!same) {
                periodic_mismatch++;
            }
        }
    }
    check(periodic_mismatch == 0,
          "20 s orbit periodicity: %d mismatches over 80 frames",
          periodic_mismatch);
    check(wp_host_invalidate_count == rendered_frames,
          "invalidate count %d == rendered %d",
          wp_host_invalidate_count, rendered_frames);

    /* active_return: t=13.0 s must byte-match frame 26 */
    wp_host_set_time_us(13000000LL);
    guards_fill();
    fb_sentinel();
    bool r26 = wp_task_tick(g_fb);
    check(!r26 || memcmp(g_fb, ref[26], WP_BYTES) == 0,
          "active_return(t=13) == frame_0026 byte-identical");
    check(guards_intact(), "guards intact after active_return");

    /* night gate after orbit */
    power_modes_set(CLOCK_MODE_NIGHT_STANDBY);
    wp_host_set_time_us(19750000LL);
    fb_sentinel();
    check(wp_task_tick(g_fb) == false && fb_is_sentinel(),
          "night_standby: idle, fb untouched");
    power_modes_set(CLOCK_MODE_ACTIVE);

    printf("FUZZRESULT: bake=ok rendered=%d\n", rendered_frames);
    printf("FAILURES: %d\n", g_fail_count);
    return g_fail_count ? 1 : 0;
}

static int mode_lifecycle(void)
{
    gltf_wallpaper_init();
    gltf_wallpaper_init();
    check(wp_host_task_count == 1, "init idempotent (one task)");
    int renders = 0;
    for (int c = 0; c < 1000; c++) {
        gltf_wallpaper_attach(g_img_sentinel);
        g_img_mirror = g_img_sentinel;
        wp_host_set_time_us((int64_t)c * 500000LL);
        guards_fill();
        fb_sentinel();
        if (wp_task_tick(g_fb)) {
            renders++;
            check(guards_intact(), "guards intact, cycle %d", c);
        }
        gltf_wallpaper_attach(NULL);       /* detach */
        g_img_mirror = NULL;
        fb_sentinel();
        check(wp_task_tick(g_fb) == false && fb_is_sentinel(),
              "cycle %d: detached tick idle", c);
        if (c % 100 == 99) {
            gltf_wallpaper_init();         /* still a no-op */
            check(wp_host_task_count == 1, "re-init no-op at cycle %d", c);
        }
    }
    printf("FUZZRESULT: lifecycle renders=%d\n", renders);
    printf("FAILURES: %d\n", g_fail_count);
    return g_fail_count ? 1 : 0;
}

static int mode_flap(void)
{
    gltf_wallpaper_init();
    gltf_wallpaper_attach(g_img_sentinel);
    g_img_mirror = g_img_sentinel;
    const clock_mode_t seq[] = {
        CLOCK_MODE_ACTIVE, CLOCK_MODE_NIGHT_SLEEP, CLOCK_MODE_DAY_IDLE,
        CLOCK_MODE_ACTIVE, CLOCK_MODE_NIGHT_STANDBY, CLOCK_MODE_ACTIVE,
    };
    int renders = 0, gates = 0;
    for (int c = 0; c < 1000; c++) {
        for (size_t k = 0; k < sizeof(seq) / sizeof(seq[0]); k++) {
            power_modes_set(seq[k]);
            wp_host_set_time_us(((int64_t)c * 6 + (int64_t)k) * 500000LL);
            guards_fill();
            fb_sentinel();
            bool r = wp_task_tick(g_fb);
            if (seq[k] == CLOCK_MODE_ACTIVE) {
                if (r) {
                    renders++;
                }
                check(guards_intact(), "guards intact, cycle %d step %d",
                      c, (int)k);
            } else {
                gates++;
                check(!r && fb_is_sentinel() && guards_intact(),
                      "cycle %d mode %d: gated, fb untouched", c,
                      (int)seq[k]);
            }
        }
    }
    check(wp_host_invalidate_count == renders,
          "invalidates %d == renders %d", wp_host_invalidate_count,
          renders);
    printf("FUZZRESULT: flap renders=%d gated=%d\n", renders, gates);
    printf("FAILURES: %d\n", g_fail_count);
    return g_fail_count ? 1 : 0;
}

static int mode_longrun(void)
{
    gltf_wallpaper_init();
    gltf_wallpaper_attach(g_img_sentinel);
    g_img_mirror = g_img_sentinel;
    const int frames = 21600;      /* 3 h @ 2 fps */
    static uint16_t ref[40][WP_PX];
    bool have[40] = {false};
    int renders = 0, mismatches = 0, first_render = -1;
    for (int i = 0; i < frames; i++) {
        wp_host_set_time_us((int64_t)i * 500000LL);
        guards_fill();
        fb_sentinel();
        bool r = wp_task_tick(g_fb);
        if (!guards_intact()) {
            check(false, "guards intact, frame %d", i);
            break;
        }
        int slot = i % 40;
        if (i < 40) {
            have[slot] = r;
            if (r) {
                memcpy(ref[slot], g_fb, WP_BYTES);
                if (first_render < 0) {
                    first_render = i;
                }
            }
            if (r) {
                renders++;
            }
            continue;
        }
        /* every later frame must match its period prediction */
        if (r != have[slot]) {
            mismatches++;
        } else if (r && memcmp(g_fb, ref[slot], WP_BYTES) != 0) {
            mismatches++;
        }
        if (r) {
            renders++;
        }
        if (i % 500 == 0) {
            printf("FUZZINFO: longrun %d/%d mismatches=%d\n", i, frames,
                   mismatches);
        }
    }
    check(mismatches == 0,
          "3h long-run: %d period mismatches over %d frames",
          mismatches, frames);
    printf("FUZZRESULT: longrun renders=%d first_render=%d mismatches=%d\n",
           renders, first_render, mismatches);
    printf("FAILURES: %d\n", g_fail_count);
    return g_fail_count ? 1 : 0;
}

static int mode_timeline(void)
{
    /* 5 iterations of the full 40-frame orbit timeline: every frame of
     * iterations 1..4 must be byte-identical to iteration 0 (no state
     * accumulation), and the cumulative PSRAM allocation counter must
     * stay FLAT from the end of the first timeline on (no per-frame
     * allocation leak). */
    gltf_wallpaper_init();
    gltf_wallpaper_attach(g_img_sentinel);
    g_img_mirror = g_img_sentinel;
    static uint16_t ref[40][WP_PX];
    bool have[40] = {false};
    size_t psram_after_first = 0;
    int mismatches = 0, renders = 0;
    for (int it = 0; it < 5; it++) {
        for (int i = 0; i < 40; i++) {
            wp_host_set_time_us((int64_t)i * 500000LL);
            guards_fill();
            fb_sentinel();
            bool r = wp_task_tick(g_fb);
            if (!guards_intact()) {
                check(false, "guards intact, it %d frame %d", it, i);
                goto done;
            }
            if (it == 0) {
                have[i] = r;
                if (r) {
                    memcpy(ref[i], g_fb, WP_BYTES);
                    renders++;
                }
                if (i == 39) {
                    psram_after_first = wp_host_psram_total();
                }
            } else {
                if (r != have[i] ||
                    (r && memcmp(g_fb, ref[i], WP_BYTES) != 0)) {
                    mismatches++;
                }
                if (r) {
                    renders++;
                }
            }
        }
    }
done:
    check(mismatches == 0,
          "5x40-frame timeline: %d frames differ from the first pass",
          mismatches);
    size_t psram_end = wp_host_psram_total();
    check(psram_end == psram_after_first,
          "PSRAM flat across 5 timelines: %zu -> %zu bytes (delta %zu)",
          psram_after_first, psram_end, psram_end - psram_after_first);
    printf("FUZZRESULT: timeline renders=%d mismatches=%d psram=%zu\n",
           renders, mismatches, psram_end);
    printf("FAILURES: %d\n", g_fail_count);
    return g_fail_count ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: fuzz <room.glb> [outdir] [mode] [alarm_s]\n");
        return 2;
    }
    const char *glb_path = argv[1];
    const char *out_dir = argc > 2 ? argv[2] : ".";
    const char *mode = argc > 3 ? argv[3] : "orbit";
    int alarm_s = argc > 4 ? atoi(argv[4]) : 8;

    signal(SIGALRM, on_alarm);
    alarm(alarm_s);

    /* load the asset into the guarded blob */
    FILE *f = fopen(glb_path, "rb");
    if (!f) {
        perror(glb_path);
        return 2;
    }
    size_t n = fread(wp_fuzz_blob, 1, sizeof(wp_fuzz_blob), f);
    fclose(f);
    if (n != WP_FUZZ_BLOB_SIZE) {
        fprintf(stderr, "blob size mismatch: file %zu, built %d\n", n,
                (int)WP_FUZZ_BLOB_SIZE);
        return 2;
    }

    wp_host_set_time_us(0);
    if (strcmp(mode, "lifecycle") == 0) {
        return mode_lifecycle();
    }
    if (strcmp(mode, "flap") == 0) {
        return mode_flap();
    }
    if (strcmp(mode, "longrun") == 0) {
        return mode_longrun();
    }
    if (strcmp(mode, "timeline") == 0) {
        return mode_timeline();
    }
    return mode_orbit(glb_path, out_dir);
}
