/*
 * stress_driver.c — S20 stress+screenshot harness (day-timeline /
 * alarm-ramp / sensor-dropouts / 24 h long-run).
 *
 * Runs the REAL product code from the PINNED tree /tmp/stress20/wt
 * (git archive a6fbe81 — immune to concurrent in-flight edits):
 *
 *   main/ui_clock_face.c   main/ui_theme.c     main/ui_calendar.c
 *   main/ui_settings.c     main/status_display.c main/status_font.c
 *   main/power_modes.c     main/alarm_engine.c  main/audio_alarm.c
 *   main/sim_hw.c (audio/LED sinks)  main/gltf_wallpaper.c
 *   main/gltf_tex.c + cgltf + stb (the REAL scfeff wallpaper path)
 *
 * against REAL LVGL 9.6.0, with:
 *   - a driver-owned VIRTUAL clock (both esp_timer and wall epoch —
 *     wp_render's method, extended to the whole app)
 *   - the real task bodies run cooperatively via fuel/longjmp
 *     (alarm engine 1 Hz, audio executor, gltf_wp 2 fps render loop)
 *   - a sensor DIRECTOR: the scenario script writes the sensor
 *     snapshot each second exactly like the real sensor task's
 *     poll (clock_sensors_store), including the *_connected
 *     honest-degradation flags and the powered-off semantics of the
 *     radars (a radar whose EN pin is cut reports disconnected, like
 *     the 3 s / 5 s driver watchdogs)
 *   - the per-second task wiring mirrors app_main.c's real tasks
 *     (sensor_task -> alarm_engine_set_presence + power_modes_tick;
 *     ui_tick_task -> display_lock + ui_clock_face_tick; statusbar_task;
 *     the gltf_wp task at its real 500 ms cadence) — same mirror
 *     pattern as scripts/wp_render's wp_task_tick, documented inline.
 *
 * The framebuffer is a TRUE render of the product: the wallpaper is
 * the real lv_image scale-up of the real gltf_wallpaper_step output
 * (NOT a composite), digits/chips/banner are the real widgets at
 * their real build_face() positions.
 *
 * Output: PPM screenshots + structured "EVT " lines on stdout.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <dirent.h>
#include <signal.h>
#include <unistd.h>

#include "lvgl.h"
#include <esp_timer.h>
#include <freertos/task.h>
#include "bus_client.h"
#include "audio_alarm.h"

#include "clock_model.h"
#include "clock_app.h"
#include "power_modes.h"
#include "pps_time.h"
#include "alarm_engine.h"
#include "sensor_hal.h"
#include "ui_clock_face.h"
#include "ui_calendar.h"
#include "ui_settings.h"
#include "ui_theme.h"
#include "status_display.h"
#include "status_font.h"
#include "display.h"
#include "gltf_wallpaper.h"
#include "sim_hw.h"
#include "gt911.h"
#include "sensor_history.h"
#include "ui_history.h"
#include "wake_word.h"
#include "inmp441.h"

extern int64_t g_virt_us;              /* virtual clock (stress_model_fake) */
int harness_backlight_pct(void);
bool stress_log_contains(const char *needle);
static const char *g_out;

/* crash forensics: dump the LVGL pool at SIGSEGV/SIGABRT so a failed
 * lv_malloc (the wallpaper's 4800 B transform buffer) is distinguishable
 * from a genuine wild pointer. write(2), not printf: the crash may
 * arrive while stdio holds its lock. */
static void crash_dump_pool(int sig)
{
    char b[160];
    lv_mem_monitor_t mon;
    lv_mem_monitor(&mon);
    int n = snprintf(b, sizeof(b),
                     "EVT CRASH sig=%d pool free=%zu biggest=%zu "
                     "used_pct=%u of %zu\n",
                     sig, mon.free_size, mon.free_biggest_size,
                     mon.used_pct, mon.total_size);
    if (n > 0) {
        (void)write(1, b, (size_t)n);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

/* ================= display (from ui_visual_harness.c) =============== */

static lv_display_t *s_disp;
#define HW_W 800   /* logical landscape canvas (panel: 480x800 portrait) */
#define HW_H 480
static uint8_t s_fb[HW_W * HW_H * 3];
static uint8_t s_draw[HW_W * 16 * 3];

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    /* LV_COLOR_DEPTH 16 (target-mirrored conf): the draw buffer is
     * RGB565 uint16, native little-endian (LV_COLOR_16_SWAP unset in
     * every target sdkconfig). Expand each pixel to RGB888 for the
     * PPM with bit replication ((c5<<3)|(c5>>2) / (g6<<2)|(g6>>4)) —
     * the exact expansion scripts/host_harness's ui_visual_harness.c
     * uses (verified against its golden PPMs), so a 565 full-scale
     * pixel decodes to (255,255,255), not 248. Stride is tight:
     * LV_DRAW_BUF_STRIDE_ALIGN 1 (target default), row stride = w*2.
     * (The previous B/G/R byte-swap version assumed an RGB888 draw
     * buffer — with the 16-bit conf every frame was misparsed.) */
    const int w = area->x2 - area->x1 + 1;
    const int h = area->y2 - area->y1 + 1;
    if (w > 0 && h > 0) {
        const uint16_t *p16 = (const uint16_t *)px;
        for (int row = 0; row < h; row++) {
            if (area->y1 + row >= HW_H) {
                break;
            }
            uint8_t *dst = s_fb +
                ((size_t)(area->y1 + row) * HW_W + area->x1) * 3;
            int cols = w;
            if (area->x1 + w > HW_W) {
                cols = HW_W - area->x1;
            }
            for (int x = 0; x < cols; x++) {
                uint16_t v = p16[(size_t)row * w + x];
                uint8_t r5 = (uint8_t)((v >> 11) & 0x1F);
                uint8_t g6 = (uint8_t)((v >> 5) & 0x3F);
                uint8_t b5 = (uint8_t)(v & 0x1F);
                *dst++ = (uint8_t)((r5 << 3) | (r5 >> 2));
                *dst++ = (uint8_t)((g6 << 2) | (g6 >> 4));
                *dst++ = (uint8_t)((b5 << 3) | (b5 >> 2));
            }
        }
    }
    lv_display_flush_ready(disp);
}

static void pump(int ms)
{
    /* advance LVGL's clock and run timers the given virtual time */
    for (int i = 0; i < ms / 5; i++) {
        lv_tick_inc(5);
        lv_timer_handler();
    }
}

/* ================= touch indev (the sim pipeline) ====================
 * display.c's sim_touch_indev_read verbatim: samples injected through
 * gt911_inject_sample (the same call sim_hw's touch source makes) are
 * pulled by the indev; the gesture cb on the screen cycles views. */static void sim_touch_indev_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    gt911_sample_t s;
    gt911_get_sample(&s);
    data->point.x = s.x;
    data->point.y = s.y;
    data->state = s.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void inject_pt(int x, int y, bool pressed)
{
    gt911_sample_t s = { .x = x, .y = y, .pressed = pressed,
                         .points = pressed ? 1 : 0 };
    gt911_inject_sample(&s);
}

static bool touch_alive(void);   /* the GT911 chip state (see director) */

/* feed a left swipe through the REAL LVGL indev/gesture pipeline; a
 * DEAD GT911 feeds nothing (the sim source stops posting samples) */
static void swipe_left(void)
{
    if (!touch_alive()) {
        return;
    }
    static const int xs[] = { 600, 520, 440, 360, 280, 200 };
    inject_pt(xs[0], 240, true);
    pump(25);
    for (size_t i = 1; i < sizeof(xs) / sizeof(xs[0]); i++) {
        inject_pt(xs[i], 240, true);
        pump(25);
    }
    inject_pt(200, 240, false);
    pump(40);
}

/* ================= structured output ================= */

static int g_asserts, g_asserts_fail;
static clock_mode_t g_prev_mode = CLOCK_MODE_ACTIVE;
static int g_transitions;
static int64_t g_wall0;
static void seed_wall0(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    g_wall0 = ts.tv_sec;
}
static double wall_s(void)
{
    /* REAL host wall clock (not the virtual one — a compressed 24 h
     * day is 90 k virtual seconds): "the day finished" means the
     * process returned, which only real time can prove. */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)(ts.tv_sec - g_wall0) +
           (double)ts.tv_nsec / 1e9;
}

static void local_hms(char out[16])
{
    time_t local = clock_time_epoch() + clock_time_tz_offset();
    struct tm tmv;
    localtime_r(&local, &tmv);
    strftime(out, 16, "%H:%M:%S", &tmv);
}

static void pool_trace(const char *where);   /* (defined after assert_log) */

static void track_mode(const char *stage)
{
    clock_mode_t m = power_modes_get();
    if (m != g_prev_mode) {
        char hms[16];
        local_hms(hms);
        printf("EVT TRANSITION stage=%s from=%s to=%s t=%s epoch=%lld "
               "wall=%.1f\n",
               stage, clock_mode_name(g_prev_mode), clock_mode_name(m), hms,
               (long long)clock_time_epoch(), wall_s());
        g_prev_mode = m;
        g_transitions++;
        pool_trace("transition");
    }
}
static void assert_log(const char *name, int ok, const char *fmt, ...)
{
    char detail[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    g_asserts++;
    if (!ok) g_asserts_fail++;
    printf("EVT ASSERT name=%s ok=%d detail=\"%s\"\n", name, ok ? 1 : 0,
           detail);
}

/* LVGL 64 KB TLSF pool state (S29 evidence / crash forensics). The
 * wallpaper lv_image scale-up of the 200x120 RGB565A8 source needs a
 * contiguous transform buffer: MAX_BUF_SIZE = 4*W*px = 6400 B, RGB565A8
 * stride = W*3 = 2400 -> buf_h 2 -> 4800 B (lv_draw_sw_img.c:508-512).
 * If the biggest free block drops below that, lv_malloc returns NULL
 * and lv_draw_sw_transform stores through it (upstream does not check
 * LV_ASSERT_MALLOC's failure) -> SEGV. */
static void pool_trace(const char *where)
{
    lv_mem_monitor_t mon;
    lv_mem_monitor(&mon);
    printf("EVT POOL %s free=%zu biggest_free=%zu used_pct=%u of %zu\n",
           where, mon.free_size, mon.free_biggest_size, mon.used_pct,
           mon.total_size);
}

/* edge-triggered low-water + per-10-min sample, called once per second */
static void pool_watch(void)
{
    static size_t s_prev_big = (size_t)-1;
    static size_t s_prev_free = (size_t)-1;
    static int s_since_sample;
    lv_mem_monitor_t mon;
    lv_mem_monitor(&mon);
    if (mon.free_biggest_size < 4800 || s_prev_big < 4800) {
        if (mon.free_biggest_size != s_prev_big) {
            printf("EVT POOL watch biggest=%zu free=%zu "
                   "(wallpaper transform needs 4800)\n",
                   mon.free_biggest_size, mon.free_size);
        }
    }
    if (s_prev_big != (size_t)-1 &&
        mon.free_biggest_size > s_prev_big + 500) {
        printf("EVT POOL release biggest %zu -> %zu free %zu -> %zu "
               "(t=%lld virt s)\n", s_prev_big, mon.free_biggest_size,
               s_prev_free, mon.free_size,
               (long long)(esp_timer_get_time() / 1000000LL));
    }
    s_prev_big = mon.free_biggest_size;
    s_prev_free = mon.free_size;
    if (++s_since_sample >= 600) {
        s_since_sample = 0;
        pool_trace("sample_10min");
    }
}

/* ================= the sensor DIRECTOR ================================
 * The scenario script writes this "world" (the ground truth of the
 * room); apply_world() maps it onto the clock_sensors_t the app reads,
 * honoring the POWERED state of each radar exactly like the drivers do:
 *   - LD6003 EN pin cut (power_modes DAY_IDLE/NIGHT_SLEEP/ALARM) ->
 *     no UART lines -> the 3 s watchdog reports ld6003_connected=false
 *     (ld6003.c) and presence/HR go invalid; on re-power the first
 *     line reconnects (~1 s).
 *   - LD2450 MOSFET cut (night modes) -> 5 s watchdog clears
 *     ld2450_connected (ld2450.c) and the target is gone.
 *   - a KILLED sensor (dropouts) stays disconnected regardless.
 *   - gps_signal quality map = gps_nmea.c update_snapshot_gnss().
 */
struct {
    bool person_present;      /* LD6003 presence + HR (radar sees a human) */
    bool hr_valid;
    uint8_t hr_bpm;
    bool ld2450_target;       /* LD2450 tracking a target (person or object) */
    bool ld2450_moving;       /* the tracked target MOVES (walk-in) vs static */
    float lux;
    float co2, temp, hum;
    bool co2_valid;
    bool scd30_connected, ld6003_connected, ld2450_connected,
         veml_connected, gps_connected, gps_fix;
    uint8_t gps_sats;
    uint32_t gps_unc;
    bool gt911_alive;
} g_world = {
    .person_present = true, .hr_valid = true, .hr_bpm = 62,
    .ld2450_target = true,
    .ld2450_moving = true,
    .lux = 137.0f,
    .co2 = 815.0f, .temp = 22.5f, .hum = 45.0f, .co2_valid = true,
    .scd30_connected = true, .ld6003_connected = true,
    .ld2450_connected = true, .veml_connected = true,
    .gps_connected = true, .gps_fix = true,
    .gps_sats = 9, .gps_unc = 8,
    .gt911_alive = true,
};

static bool touch_alive(void) { return g_world.gt911_alive; }

/* power-state mirror (extern from stress_model_fake.c) */
extern struct {
    int screen, ld2450, ld6003, ssd1306_on;
    int screen_off_count, screen_on_count, ld6003_off_count, suspend_calls;
    int telemetry_calls;   /* bus_client_telemetry frames (6e17932 wiring) */
    int telemetry_night;   /* ...night-mode frames (engine radio suspend) */
} g_pwr;

static void apply_world(void)
{
    clock_sensors_t sn = { 0 };
    bool ld6_on = g_pwr.ld6003 != 0;
    bool ld2_on = g_pwr.ld2450 != 0;

    /* LD6003: powered-off radar = watchdog disconnect + no readings */
    sn.ld6003_connected = g_world.ld6003_connected && ld6_on;
    sn.presence = sn.ld6003_connected && g_world.person_present;
    sn.hr_valid = sn.ld6003_connected && g_world.hr_valid;
    sn.heart_rate_bpm = sn.hr_valid ? g_world.hr_bpm : 0;

    /* LD2450: same EN/MOSFET semantics */
    sn.ld2450_connected = g_world.ld2450_connected && ld2_on;
    sn.ld2450_present = sn.ld2450_connected && g_world.ld2450_target;
    sn.ld2450_moving = sn.ld2450_present && g_world.ld2450_moving;

    /* SCD30 / VEML7700 / GPS stay as scripted (no power gating) */
    sn.scd30_connected = g_world.scd30_connected;
    sn.co2_valid = g_world.scd30_connected && g_world.co2_valid;
    sn.co2_ppm = g_world.co2;
    sn.temperature_c = g_world.temp;
    sn.humidity_pct = g_world.hum;
    sn.veml7700_connected = g_world.veml_connected;
    sn.lux_valid = g_world.veml_connected;
    sn.lux = g_world.lux;
    sn.gps_connected = g_world.gps_connected;
    sn.gps_fix = g_world.gps_connected && g_world.gps_fix;
    sn.gps_sats = g_world.gps_sats;
    sn.gps_uncertainty = g_world.gps_unc;
    /* gps_nmea.c update_snapshot_gnss(): quality from sats */
    sn.gps_signal = !sn.gps_fix ? 0 :
                    (g_world.gps_sats >= 9 ? 4 :
                     (g_world.gps_sats >= 8 ? 3 :
                      (g_world.gps_sats >= 7 ? 2 : 1)));

    clock_sensors_store(&sn);
}

/* ================= capture ================= */

static uint8_t s_gddram[128 * 4];   /* SSD1306 0.91" 128x32 module */

static void write_face_ppm(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(2); }
    fprintf(f, "P6\n%d %d\n255\n", HW_W, HW_H);
    if (g_pwr.screen == 0) {
        static const uint8_t black[HW_W * 3] = { 0 };
        for (int y = 0; y < HW_H; y++) fwrite(black, 1, sizeof(black), f);
    } else {
        fwrite(s_fb, 1, sizeof(s_fb), f);
    }
    fclose(f);
}

static void write_statusbar_ppm(const char *path)
{
    /* 128x32 1bpp GDDRAM -> PPM 4x upscale (ui_visual_harness method) */
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(2); }
    fprintf(f, "P6\n512 128\n255\n");
    for (int y = 0; y < 32; y++) {
        for (int rep = 0; rep < 4; rep++) {
            for (int x = 0; x < 128; x++) {
                uint8_t page_byte = g_pwr.ssd1306_on
                    ? s_gddram[(y / 8) * 128 + x] : 0;
                int on = (page_byte >> (y % 8)) & 1;
                unsigned char v = (unsigned char)(on ? 0 : 235);
                unsigned char px[3] = { v, v, v };
                for (int r = 0; r < 4; r++) fwrite(px, 1, 3, f);
            }
        }
    }
    fclose(f);
}

/* wp framebuffer stats (the harness state for render assertions) */
static uint16_t s_wp_prev[200 * 120];
static bool s_wp_prev_valid;

static int wp_colors(void)
{
    const uint16_t *fb = (const uint16_t *)(uintptr_t)gltf_wallpaper_image_dsc.data;
    static uint8_t seen[65536];
    memset(seen, 0, sizeof(seen));
    int distinct = 0;
    for (int i = 0; i < 200 * 120; i++) {
        if (!seen[fb[i]]) { seen[fb[i]] = 1; distinct++; }
    }
    return distinct;
}

static double wp_nonblack_pct(void)
{
    const uint16_t *fb = (const uint16_t *)(uintptr_t)gltf_wallpaper_image_dsc.data;
    int nb = 0;
    for (int i = 0; i < 200 * 120; i++) {
        if (fb[i] != 0) nb++;
    }
    return 100.0 * nb / (200 * 120);
}

/* face-frame stats over s_fb. A powered-off panel is 100% black by
 * definition (nothing is displayed). */
static double fb_black_pct(void)
{
    if (g_pwr.screen == 0) {
        return 100.0;
    }
    int black = 0;
    for (size_t i = 0; i < sizeof(s_fb); i += 3) {
        if (s_fb[i] == 0 && s_fb[i + 1] == 0 && s_fb[i + 2] == 0) black++;
    }
    return 100.0 * black / (HW_W * HW_H);
}

static double ws_mean(void)
{
    const uint8_t (*px)[3] = sim_hw_ws2812_pixels();
    long sum = 0;
    for (int i = 0; i < SIM_HW_WS2812_N; i++) {
        sum += (px[i][0] + px[i][1] + px[i][2]) / 3;
    }
    return sum / (double)SIM_HW_WS2812_N;
}

static void state_line(const char *tag)
{
    char hms[16];
    local_hms(hms);
    printf("EVT STATE tag=%s mode=%s local=%s screen=%d ld2450=%d "
           "ld6003=%d ssd1306=%d audio_vol=%d ws_mean=%.0f wp_colors=%d "
           "wp_nonblack=%.1f suspends=%d backlight=%d\n",
           tag, clock_mode_name(power_modes_get()), hms,
           g_pwr.screen, g_pwr.ld2450, g_pwr.ld6003, g_pwr.ssd1306_on,
           sim_hw_audio_volume(), ws_mean(), wp_colors(), wp_nonblack_pct(),
           g_pwr.suspend_calls, harness_backlight_pct());
}

static void capture(const char *tag)
{
    char face[300], bar[300];
    snprintf(face, sizeof(face), "%s/%s_face.ppm", g_out, tag);
    snprintf(bar, sizeof(bar), "%s/%s_bar.ppm", g_out, tag);
    write_face_ppm(face);
    write_statusbar_ppm(bar);
    printf("EVT CAP tag=%s face=%s bar=%s\n", tag, face, bar);
    state_line(tag);
}

/* ================= the app loop (mirrors app_main.c tasks) ========== */

static int g_render_ticks, g_rendered, g_skipped;
static int g_tap_ring;             /* consumed event-tap index */

/* one 500 ms gltf_wp render tick: runs the REAL task body's loop
 * iteration (vTaskDelay -> gates -> gltf_wallpaper_step -> invalidate
 * under display_lock), then pumps LVGL so the invalidated lv_image
 * re-scales into the 800x480 framebuffer. Rendered vs skipped is
 * harness state: the task's step() either rewrites the 200x120 wp
 * framebuffer (orbit moves every tick — machine-checked once) or
 * leaves it byte-identical (gated). */
static void render_tick(void)
{
    g_virt_us += 500000;
    const uint16_t *fb = (const uint16_t *)(uintptr_t)gltf_wallpaper_image_dsc.data;
    memcpy(s_wp_prev, fb, sizeof(s_wp_prev));
    stress_run_task("gltf_wp", 2);   /* fuel 2: 1st vTaskDelay admits one
                                       * body iteration, 2nd yields back */
    pump(500);
    int rendered = s_wp_prev_valid && memcmp(fb, s_wp_prev, sizeof(s_wp_prev)) != 0;
    if (!s_wp_prev_valid) {
        rendered = 1;   /* first tick after init */
    }
    s_wp_prev_valid = true;
    g_render_ticks++;
    if (rendered) g_rendered++; else g_skipped++;
}

/* statusbar mirror (app_main.c statusbar_task body, verbatim logic) */
static void statusbar_tick(void)
{
    static bool was_sleep;
    if (power_modes_get() == CLOCK_MODE_NIGHT_SLEEP) {
        if (!was_sleep) {
            sensor_hal_ssd1306_off();   /* 0xAE: display off */
            was_sleep = true;
        }
        return;
    }
    if (was_sleep) {
        sensor_hal_ssd1306_on();        /* 0xAF: display back on */
        was_sleep = false;
    }
    clock_status_t st;
    clock_sensors_t sn;
    clock_app_t *app = clock_app();
    st = app->status;
    st.c61_up = bus_client_engine_alive();
    st.next_alarm_ts = alarm_engine_next_ts();
    clock_sensors_load(&sn);
    status_display_render(&st, &sn);
    sensor_hal_ssd1306_statusbar(&st, &sn);
}

/* drain the queued engine events through the REAL audio executor and
 * log them from the queue tap */
int g_tap_ring_count;                    /* RING events seen (fire count) */
int64_t g_ring_anchor_us;                /* virt time of the last RING */

/* the queue tap in stress_model_fake.c (ONE file-scope extern decl —
 * a second block-local extern of the anonymous struct type would
 * conflict with this one within the TU) */
extern struct { int kind; char alm[48]; } g_tap[64];
extern int g_tap_n;

/* dualalarm (wave-10): did the drain log a given kind for an alarm? */
static bool ev_seen(const char *kind, const char *alm)
{
    int want = strcmp(kind, "RING") == 0 ? CLOCK_ALARM_RING :
               strcmp(kind, "SNOOZED") == 0 ? CLOCK_ALARM_SNOOZED :
               strcmp(kind, "MISSED") == 0 ? CLOCK_ALARM_MISSED :
               CLOCK_ALARM_SILENCED;
    for (int i = 0; i < g_tap_n; i++) {
        if (g_tap[i].kind == want && strcmp(g_tap[i].alm, alm) == 0) {
            return true;
        }
    }
    return false;
}

static void audio_drain(void)
{
    stress_run_task("alarm_audio", 1);
    while (g_tap_ring < g_tap_n) {
        const char *k = g_tap[g_tap_ring].kind == CLOCK_ALARM_RING ? "RING" :
                        g_tap[g_tap_ring].kind == CLOCK_ALARM_SNOOZED ? "SNOOZED" :
                        g_tap[g_tap_ring].kind == CLOCK_ALARM_SILENCED ? "SILENCED" :
                        "MISSED";
        printf("EVT ALARM kind=%s alm=%s t=%lld\n", k, g_tap[g_tap_ring].alm,
               (long long)clock_time_epoch());
        if (g_tap[g_tap_ring].kind == CLOCK_ALARM_RING) {
            g_tap_ring_count++;
            g_ring_anchor_us = esp_timer_get_time();
        }
        g_tap_ring++;
    }
    track_mode("audio");
}


/* ONE virtual second of the app (mirrors app_main.c task wiring):
 *   sensor_task: poll -> history push -> alarm_engine_set_presence
 *                -> power_modes_tick
 *   alarm task: 1 Hz schedule/snooze/escalation/presence ticks
 *   audio task: drains the event queue (real executor)
 *   ui_tick_task: display_lock + ui_clock_face_tick
 *   statusbar_task
 *   gltf_wp task: 2 render ticks per second (the ONLY virt-time
 *   advance: wall epoch +1 s at the boundary, +0.5 s per render tick)
 * The history push (g_hist_on) is exactly app_main.c sensor_task's
 * sensor_history_push(&sn) — the REAL store decimates the 1 Hz
 * snapshot to one minute sample per kind.
 */
static bool g_hist_on;

static void tick_second(int do_render)
{
    clock_time_set_epoch(clock_time_epoch() + 1, 0);
    apply_world();

    clock_sensors_t sn;
    clock_sensors_load(&sn);
    if (g_hist_on) {
        sensor_history_push(&sn);
    }
    /* mirrors app_main.c main_task's mic drain: inject → inmp441_read
     * → wake_word_feed (a poll miss costs nothing) */
    {
        static int16_t mic[INMP441_CHUNK];
        int n = inmp441_read(mic, INMP441_CHUNK);
        if (n > 0) {
            wake_word_feed(mic, n);
        }
    }
    /* mirrors app_main.c sensor_task (the honest presence gate): only
     * a POWERED, CONNECTED LD2450 yields a verdict — radar-off/
     * disconnected feeds "unknown" (no-data is NOT absence) */
    if (power_modes_ld2450_powered() && sn.ld2450_connected) {
        alarm_engine_set_presence(sn.ld2450_present);
    } else {
        alarm_engine_presence_unknown();
    }
    power_modes_tick();
    track_mode("power");

    stress_run_task("alarm", 2);        /* the engine's 1 Hz body */
    audio_drain();

    display_lock();
    ui_clock_face_tick();
    display_unlock();
    track_mode("ui");

    statusbar_tick();

    if (do_render) {
        render_tick();
        render_tick();
    } else {
        g_virt_us += 1000000;           /* 2 gated ticks (counted) */
        g_render_ticks += 2;
        g_skipped += 2;
        pump(1000);
    }
    pump(5);                            /* settle pending timers */
    pool_watch();
}

static void run_seconds(int n, int do_render)
{
    for (int i = 0; i < n; i++) {
        tick_second(do_render);
    }
}

/* fast-forward: steady state, one tick per second (cheap path — the
 * mode machine stays honest: presence heartbeat + schedule checks
 * still run every second; the wallpaper orbit phase continues by
 * construction — esp_timer is the renderer's only time source). */
static void skip_until(int y, int mo, int d, int h, int mi)
{
    struct tm t = { .tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d,
                    .tm_hour = h, .tm_min = mi, .tm_sec = 0 };
    time_t target = timegm(&t);   /* wall value; epoch+tz is wall too */
    while (clock_time_epoch() + clock_time_tz_offset() < target) {
        tick_second(0);
    }
}

static void seed_local(int y, int mo, int d, int h, int mi, int s)
{
    struct tm t = { .tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d,
                    .tm_hour = h, .tm_min = mi, .tm_sec = s };
    /* epoch is UTC; the struct holds local wall fields */
    clock_time_set_epoch(timegm(&t) - clock_time_tz_offset(),
                         clock_time_tz_offset());
}

/* ================= UI tree helpers (settings-harness method) ======== */

static void collect_labels(lv_obj_t *root, lv_obj_t **out, int cap, int *n)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(root) && *n < cap; i++) {
        lv_obj_t *c = lv_obj_get_child(root, i);
        if (lv_obj_check_type(c, &lv_label_class) && *n < cap) {
            out[(*n)++] = c;
        }
        collect_labels(c, out, cap, n);
    }
}

/* text of the first label starting with prefix (chip readback) */
static const char *chip_text(const char *prefix)
{
    static lv_obj_t *labels[64];
    int n = 0;
    collect_labels(lv_screen_active(), labels, 64, &n);
    for (int i = 0; i < n; i++) {
        const char *t = lv_label_get_text(labels[i]);
        if (strncmp(t, prefix, strlen(prefix)) == 0) {
            return t;
        }
    }
    return NULL;
}

/* find a button whose first child label equals text (SILENCE/SNOOZE) */
static lv_obj_t *find_button_by_label(lv_obj_t *root, const char *text)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(root); i++) {
        lv_obj_t *c = lv_obj_get_child(root, i);
        if (lv_obj_check_type(c, &lv_button_class)) {
            for (uint32_t k = 0; k < lv_obj_get_child_count(c); k++) {
                lv_obj_t *l = lv_obj_get_child(c, k);
                if (lv_obj_check_type(l, &lv_label_class) &&
                    strcmp(lv_label_get_text(l), text) == 0) {
                    return c;
                }
            }
        }
        lv_obj_t *r = find_button_by_label(c, text);
        if (r) return r;
    }
    return NULL;
}

static void tap_button(const char *text)
{
    lv_obj_t *b = find_button_by_label(lv_screen_active(), text);
    if (b) {
        lv_obj_send_event(b, LV_EVENT_CLICKED, NULL);
        printf("EVT TAP button=%s found=1\n", text);
    } else {
        printf("EVT TAP button=%s found=0\n", text);
    }
}

/* ================= pixel assertions (s18 measurement method) ======== */

/* digits ink bbox in the DIG_BOX band. The time label is montserrat_48
 * #E6E1E5 (on_surface), centered by build_face at (400, 200): measure
 * BRIGHT NEUTRAL ink only (sum>600, |r-g|<48, |g-b|<48) so the
 * saturated wallpaper hues behind it cannot count, and stop at x=645:
 * the sensor-chip text column starts at x=674 and its text is the
 * same bright neutral #E6E1E5 (measured digits bbox 299..502, cx 400.5;
 * chips 674..738). */
static bool digits_bbox(int *y0, int *x0, int *y1, int *x1, int *ink_px)
{
    const int ry0 = 165, ry1 = 235, rx1 = 645;
    int my0 = -1, mx0 = -1, my1 = -1, mx1 = -1, ink = 0;
    for (int y = ry0; y < ry1; y++) {
        for (int x = 0; x < rx1; x++) {
            const uint8_t *p = &s_fb[((size_t)y * HW_W + x) * 3];
            int r = p[0], g = p[1], b = p[2];
            if (r + g + b > 600 && r - g < 48 && g - r < 48 &&
                g - b < 48 && b - g < 48) {
                ink++;
                if (my0 < 0) { my0 = y; }
                if (mx0 < 0 || x < mx0) mx0 = x;
                if (y > my1) my1 = y;
                if (x > mx1) mx1 = x;
            }
        }
    }
    *y0 = my0; *x0 = mx0; *y1 = my1; *x1 = mx1; *ink_px = ink;
    return my0 >= 0;
}

/* ink px inside chip i rect (chips 128x44 @ (660, 8+i*52)) */
static int chip_ink(int i)
{
    int cx = 660, cy = 8 + i * 52, n = 0;
    for (int y = cy; y < cy + 44; y++) {
        for (int x = cx; x < cx + 128; x++) {
            const uint8_t *p = &s_fb[((size_t)y * HW_W + x) * 3];
            if ((int)p[0] + p[1] + p[2] > 300) n++;
        }
    }
    return n;
}

/* non-black fraction of a face region */
static double region_nonblack(int y0, int y1, int x0, int x1)
{
    int nb = 0, tot = 0;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            const uint8_t *p = &s_fb[((size_t)y * HW_W + x) * 3];
            tot++;
            if (p[0] || p[1] || p[2]) nb++;
        }
    }
    return tot ? 100.0 * nb / tot : 0.0;
}

/* black fraction of the whole face (night check) */
/* night orange check: every non-black px lies on the #FFB56B axis */
static double night_orange_blend_err(int *orange_px)
{
    int n = 0;
    double worst = 0;
    const double ref[3] = { 255.0, 181.0, 107.0 };
    for (size_t i = 0; i < sizeof(s_fb); i += 3) {
        double r = s_fb[i], g = s_fb[i + 1], b = s_fb[i + 2];
        if (r + g + b == 0) continue;
        double alpha = (r / ref[0] > g / ref[1]) ? r / ref[0] : g / ref[1];
        if (b / ref[2] > alpha) alpha = b / ref[2];
        double e = 0;
        for (int c = 0; c < 3; c++) {
            double d = (c == 0 ? r : c == 1 ? g : b) - alpha * ref[c];
            if (d > e) e = d;
            if (-d > e) e = -d;
        }
        if (e > worst) worst = e;
        n++;
    }
    *orange_px = n;
    return worst;
}

/* SILENCE pink / SNOOZE lavender px inside the banner band */
static void banner_px(int *pink, int *lav)
{
    const int y0 = 330, y1 = 464, x0 = 64, x1 = 736;
    *pink = *lav = 0;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            const uint8_t *p = &s_fb[((size_t)y * HW_W + x) * 3];
            int dp = abs((int)p[0] - 242) + abs((int)p[1] - 184) +
                     abs((int)p[2] - 181);
            int dl = abs((int)p[0] - 172) + abs((int)p[1] - 179) +
                     abs((int)p[2] - 242);
            if (dp <= 24) (*pink)++;
            if (dl <= 24) (*lav)++;
        }
    }
}

/* statusbar line decode (pages 0..2) via the REAL status_font glyphs */
static void statusbar_decode(char out[3][32])
{
    for (int page = 0; page < 3; page++) {
        int col = 0;
        for (int i = 0; i < 31; i++) {
            out[page][i] = 0;
        }
        while (col + 5 <= 128) {
            int ch = '?';
            for (int c = 0x20; c <= 0x7E; c++) {
                const uint8_t *g = status_font_glyph((char)c);
                bool match = true;
                for (int k = 0; k < 5; k++) {
                    if (g[k] != s_gddram[page * 128 + col + k]) {
                        match = false;
                        break;
                    }
                }
                if (match) { ch = c; break; }
            }
            int idx = col / 6;
            if (idx < 31) {
                out[page][idx] = (char)ch;
            }
            if (ch == '?' ) {
                /* unknown glyph: stop the line (blank tail) */
                break;
            }
            col += 6;
        }
    }
}

/* statusbar line equality: the GDDRAM is a fixed 21-char field, so a
 * short line decodes with trailing spaces (draw_str leaves the rest of
 * the zeroed line as blank glyphs). Compare on the rtrimmed text. */
static bool bar_eq(const char *decoded, const char *want)
{
    size_t n = strlen(decoded);
    while (n > 0 && decoded[n - 1] == ' ') n--;
    return strlen(want) == n && strncmp(decoded, want, n) == 0;
}


/* ================= scenarios ========================================= */

static void boot_face(void)
{
    lv_init();
    s_disp = lv_display_create(HW_W, HW_H);
    lv_display_set_flush_cb(s_disp, flush_cb);
    lv_display_set_buffers(s_disp, s_draw, NULL, sizeof(s_draw),
                            LV_DISPLAY_RENDER_MODE_PARTIAL);
    status_display_target_gddram_set(s_gddram);

    /* the sim touch indev (display.c's sim pipeline) */
    lv_indev_t *indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, sim_touch_indev_read);
    lv_indev_set_display(indev, s_disp);

    apply_world();
    display_lock();
    ui_clock_face_init();          /* real build_face: glTF init+bake+task */
    display_unlock();
    ui_settings_init();
    {
        /* S29 evidence: the lazy-SAS fix (637f935) freed the pool that
         * the pre-fix eager SAS surface exhausted (48 B free -> boot
         * SEGV at the first wallpaper render). Same measurement point
         * as scripts/host_harness's 4c-2 proof (after settings init,
         * before any wallpaper frame). */
        lv_mem_monitor_t mon;
        lv_mem_monitor(&mon);
        printf("EVT POOL after_settings_init free=%zu biggest_free=%zu "
               "used_pct=%u of %zu\n",
               mon.free_size, mon.free_biggest_size, mon.used_pct,
               mon.total_size);
    }
    ui_calendar_init();
    /* app_main.c:104 boots ALL FOUR screens (clock face, settings,
     * calendar, history) — the harness used to skip ui_history_init,
     * which the 4-view swipe cycle (ui_view_next since ui_history)
     * exposes: the third swipe called ui_history_show() on a page
     * that was never built and silently did nothing. Build it here,
     * exactly like the product boot. */
    ui_history_init();
    wake_word_start();   /* mirrors app_main.c: tpl_load from NVS */
    {
        lv_mem_monitor_t mon;
        lv_mem_monitor(&mon);
        printf("EVT POOL after_history_init free=%zu biggest_free=%zu "
               "used_pct=%u of %zu\n",
               mon.free_size, mon.free_biggest_size, mon.used_pct,
               mon.total_size);
    }
    alarm_engine_start();          /* real engine (queue + lock + task) */
    audio_alarm_start();           /* real executor task */
    pump(100);
}

static void seed_alarms(int which)
{
    /* which: 0 = none (timeline/dropouts), 1 = weekly 09:00 "Ramp
     * proof" (ramp), 2 = weekly 06:30 "Wake", 3 = the longrun pair:
     * 06:30 "Wake" + 09:30 "Standup" (the previous 09:00 a[0] would
     * have fired mid-morning-walk-cycles at 09:00, colliding with the
     * scripted 09:30 section). Distinct uuids throughout. */
    clock_alarm_t a[2];
    memset(a, 0, sizeof(a));
    snprintf(a[0].id, sizeof(a[0].id), "alm:11111111-1111-4111-8111-111111111111");
    a[0].kind = CLOCK_ALARM_WEEKLY;
    a[0].days = 0x7F; a[0].hh = 9; a[0].mm = 0;
    snprintf(a[0].label, sizeof(a[0].label), "Ramp proof");
    a[0].enabled = true;
    snprintf(a[1].id, sizeof(a[1].id), "alm:22222222-2222-4222-8222-222222222222");
    a[1].kind = CLOCK_ALARM_WEEKLY;
    a[1].days = 0x7F; a[1].hh = 6; a[1].mm = 30;
    snprintf(a[1].label, sizeof(a[1].label), "Wake");
    a[1].enabled = true;

    if (which == 0) {
        clock_row_cache_replace(a, 0);
    } else if (which == 1) {
        clock_row_cache_replace(a, 1);          /* the 09:00 ramp alarm */
    } else if (which == 2) {
        clock_alarm_t b[1];
        memcpy(b, &a[1], sizeof(b[0]));
        clock_row_cache_replace(b, 1);          /* the 06:30 wake alarm */
    } else {
        clock_alarm_t b[2];
        memcpy(&b[0], &a[1], sizeof(b[0]));     /* 06:30 Wake */
        memcpy(&b[1], &a[0], sizeof(b[1]));
        b[1].hh = 9; b[1].mm = 30;              /* 09:30 Standup */
        snprintf(b[1].label, sizeof(b[1].label), "Standup");
        clock_row_cache_replace(b, 2);
    }
}

/* ---- 1. DAY TIMELINE ------------------------------------------------- */

static void scenario_timeline(void)
{
    seed_alarms(0);
    seed_local(2026, 12, 18, 8, 0, 0);       /* Friday 08:00 +08 */
    apply_world();
    run_seconds(5, 1);
    track_mode("init");

    capture("00_active");
    {
        int y0, x0, y1, x1, ink, pink, lav;
        char bar[3][32];
        assert_log("tl_active_mode", power_modes_get() == CLOCK_MODE_ACTIVE,
                   "mode=%s", clock_mode_name(power_modes_get()));
        assert_log("tl_active_screen", g_pwr.screen == 1, "screen=%d", g_pwr.screen);
        bool ok = digits_bbox(&y0, &x0, &y1, &x1, &ink);
        double cx = ok ? (x0 + x1) / 2.0 : -1;
        assert_log("tl_digits_ink", ok && ink > 400,
                   "bbox y%d..%d x%d..%d ink=%d", y0, y1, x0, x1, ink);
        assert_log("tl_digits_centered", ok && cx > 395 && cx < 405,
                   "center_x=%.1f (expected 400)", cx);
        int c0 = chip_ink(0), c1 = chip_ink(1), c2 = chip_ink(2), c3 = chip_ink(3);
        assert_log("tl_chips_ink", c0 > 50 && c1 > 50 && c2 > 50 && c3 > 50,
                   "chip ink %d/%d/%d/%d", c0, c1, c2, c3);
        /* wallpaper visible BEHIND the digits: the rows the digits
         * occupy, left of the digit box, show non-black wallpaper */
        double nb_left = region_nonblack(183, 217, 40, 280);
        double nb_rows = region_nonblack(183, 217, 545, 650);
        assert_log("tl_wallpaper_behind_digits",
                   nb_left > 8.0 && nb_rows > 8.0 && wp_nonblack_pct() > 8.0,
                   "wp nonblack %.1f%%, left-of-digits %.1f%%, right %.1f%%, "
                   "%d colors", wp_nonblack_pct(), nb_left, nb_rows, wp_colors());
        banner_px(&pink, &lav);
        assert_log("tl_no_banner", pink + lav == 0,
                   "banner px %d+%d (ALARM banner must be hidden)", pink, lav);
        statusbar_decode(bar);
        assert_log("tl_statusbar_gps", bar_eq(bar[0], "GPS:100% +-8m D"),
                   "line1='%s' (want GPS:100%% +-8m)", bar[0]);
        assert_log("tl_statusbar_c61", bar_eq(bar[1], "C61:UP WIFI:84%"),
                   "line2='%s' (rssi -58 -> 84%%)", bar[1]);
        assert_log("tl_statusbar_alarm", bar_eq(bar[2], "ALARM:none"),
                   "line3='%s' (no alarms seeded)", bar[2]);
    }

    /* ---- LD6003 absence timeout -> DAY_IDLE -------------------------
     * 08:05 the person leaves the room: LD6003 loses presence, LD2450
     * KEEPS a static target (a tracked object — chair/bag) so the
     * both-radars-absent fast path cannot fire; only the 10 min
     * absence timeout (absence_timeout_min) can. We tick until the
     * transition is OBSERVED, then prove it was the timeout path by
     * the elapsed time (>= 10 min after 08:05). */
    skip_until(2026, 12, 18, 8, 5);
    g_world.person_present = false;
    g_world.hr_valid = false;
    g_world.ld2450_target = true;
    g_world.ld2450_moving = false;   /* the tracked object is STATIC */
    {
        int waited = 0;
        while (power_modes_get() == CLOCK_MODE_ACTIVE && waited < 660) {
            tick_second(1);
            waited++;
        }
        assert_log("tl_absence_timeout",
                   power_modes_get() == CLOCK_MODE_DAY_IDLE && waited >= 595,
                   "mode=%s after %d s of LD6003 absence with an LD2450 "
                   "target present (>= 10 min = the absence-timeout path, "
                   "not the both-absent fast path)",
                   clock_mode_name(power_modes_get()), waited);
    }
    /* DEFECT 1 FIXED (S20 finding #1): the DAY_IDLE wake gate requires
     * a MOVING target now (ld2450_moving; power_modes.c), so the still-
     * tracked STATIC object no longer defeats the absence timeout —
     * DAY_IDLE persists. (Pre-fix this second woke the clock straight
     * back to ACTIVE: EVT DEFECT absence_timeout_defeated_by_static_
     * target, ACTIVE 10 min -> DAY_IDLE 1 s -> ACTIVE forever.) */
    tick_second(1);
    if (power_modes_get() == CLOCK_MODE_DAY_IDLE) {
        printf("EVT FIX name=static_target_no_wake "
               "detail=\"DAY_IDLE held with the static LD2450 target "
               "still tracked (moving-target walk-in gate)\"\n");
    }
    /* Now the object stops being tracked (motion-only tracker drops
     * motionless clutter) and the person is gone: the both-absent fast
     * path returns the clock to a PERSISTING DAY_IDLE. */
    g_world.ld2450_target = false;
    run_seconds(30, 1);
    assert_log("tl_idle_persists", power_modes_get() == CLOCK_MODE_DAY_IDLE,
               "mode=%s with no LD2450 target (idle holds)", 
               clock_mode_name(power_modes_get()));
    capture("01_day_idle");
    {
        assert_log("tl_idle_screen_off", g_pwr.screen == 0, "screen=%d", g_pwr.screen);
        assert_log("tl_idle_ld6003_off", g_pwr.ld6003 == 0, "ld6003_en=%d", g_pwr.ld6003);
        assert_log("tl_idle_ld2450_on", g_pwr.ld2450 == 1, "ld2450_en=%d", g_pwr.ld2450);
        assert_log("tl_idle_frame_black", fb_black_pct() == 100.0,
                   "face %.2f%% black (panel off)", fb_black_pct());
        assert_log("tl_idle_statusbar_alive", g_pwr.ssd1306_on == 1,
                   "ssd1306=%d (statusbar OLED stays on)", g_pwr.ssd1306_on);
    }

    /* ---- LD2450 walk-in -> ACTIVE ----------------------------------- */
    skip_until(2026, 12, 18, 8, 20);
    g_world.ld2450_target = true;
    g_world.ld2450_moving = true;    /* a person WALKS in */
    g_world.person_present = true;
    g_world.hr_valid = true;
    tick_second(1);
    run_seconds(4, 1);
    assert_log("tl_walkin_active", power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s after LD2450 walk-in", clock_mode_name(power_modes_get()));
    capture("02_day_idle_walkin");
    {
        int y0, x0, y1, x1, ink;
        bool ok = digits_bbox(&y0, &x0, &y1, &x1, &ink);
        assert_log("tl_wake_wallpaper", ok && wp_nonblack_pct() > 8.0 &&
                   wp_colors() >= 16,
                   "wallpaper resumed: %.1f%% nonblack, %d colors, digits ink %d",
                   wp_nonblack_pct(), wp_colors(), ink);
        assert_log("tl_wake_chip_hr", strcmp(chip_text("HR"), "HR 62bpm") == 0,
                   "HR chip='%s' (LD6003 re-powered)", chip_text("HR"));
    }

    /* ---- dusk: night window at 22:00, lights off 22:02 -------------- */
    skip_until(2026, 12, 18, 21, 59);
    run_seconds(61, 1);                       /* cross 22:00 with lux high */
    assert_log("tl_night_bright_stays_active",
               power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s at 22:00 with lights on (lux 137 > threshold 5): "
               "the automaton only sleeps when DARK — power_modes.c",
               clock_mode_name(power_modes_get()));
    g_world.lux = 2.0f;                       /* lights out */
    tick_second(1);
    assert_log("tl_dusk_sleep", power_modes_get() == CLOCK_MODE_NIGHT_SLEEP,
               "mode=%s (night + dark). NOTE: dusk goes straight to "
               "NIGHT_SLEEP — NIGHT_STANDBY is only entered as a WAKE "
               "state (light+presence), per power_modes.c",
               clock_mode_name(power_modes_get()));
    capture("03_dusk_night_sleep");
    {
        assert_log("tl_dusk_screen_off", g_pwr.screen == 0, "screen=%d", g_pwr.screen);
        assert_log("tl_dusk_ld2450_off", g_pwr.ld2450 == 0, "ld2450_en=%d", g_pwr.ld2450);
        assert_log("tl_dusk_ld6003_hr_kept", g_pwr.ld6003 == 1,
                   "ld6003_en=%d (HR detectable -> EN stays on in SLEEP)", g_pwr.ld6003);
        assert_log("tl_dusk_statusbar_off", g_pwr.ssd1306_on == 0,
                   "ssd1306=%d (NIGHT_SLEEP spec: statusbar off)", g_pwr.ssd1306_on);
        assert_log("tl_dusk_frame_black", fb_black_pct() == 100.0,
                   "face %.2f%% black (panel off)", fb_black_pct());
    }

    /* ---- night wake 1: light on + presence -> NIGHT_STANDBY --------- */
    skip_until(2026, 12, 18, 23, 30);
    g_world.lux = 60.0f;
    g_world.person_present = true;
    {
        int r_before = g_rendered;
        tick_second(1);
        /* the render task was gated this whole second (not ACTIVE) */
        assert_log("tl_standby_render_skipped",
                   g_rendered == r_before && g_skipped >= 2,
                   "render ticks in STANDBY: %d rendered, %d skipped "
                   "(harness state: step() never ran)",
                   g_rendered - r_before, g_skipped);
    }
    assert_log("tl_wake1_standby", power_modes_get() == CLOCK_MODE_NIGHT_STANDBY,
               "mode=%s (light 60 lx + LD6003 presence at night)",
               clock_mode_name(power_modes_get()));
    capture("04_night_standby_wake1");
    {
        int orpx;
        double err = night_orange_blend_err(&orpx);
        assert_log("tl_standby_black", fb_black_pct() > 97.0,
                   "face %.2f%% black (pure-black wallpaper; the only "
                   "non-black pixels are the orange digits/chips text — "
                   "proven on-axis by tl_standby_orange below)",
                   fb_black_pct());
        /* every non-black px must be an #FFB56B blend (orange text on
         * the pure-black night surface). Tolerance 8: the pipeline is
         * RGB565 (target-mirrored conf), and the 5-bit blue channel
         * quantizes anti-aliased blend steps up to ~6.4 off-axis
         * (measured worst px (132,93,49) = alpha-0.52 orange with the
         * 5-bit B step truncated); the HUE stays on-axis everywhere
         * (r>g>b ratios hold), so this still proves "no wallpaper,
         * no white/gray text" on the night face. */
        assert_log("tl_standby_orange", orpx > 1000 && err <= 8.0,
                   "%d non-black px, max blend err vs #FFB56B axis %.2f "
                   "(orange digits + 4 orange chip-text blocks)",
                   orpx, err);
        assert_log("tl_standby_screen_on", g_pwr.screen == 1, "screen=%d", g_pwr.screen);
        assert_log("tl_standby_ld2450_off", g_pwr.ld2450 == 0,
                   "ld2450_en=%d (STANDBY: radar off)", g_pwr.ld2450);
        /* 6e17932 replaced the old bus_client_suspend_engine() direct
         * call with bus_client_telemetry(mode) on every mode change
         * (power_modes.c:164-169); the C61 engine latches
         * radios-suspended from the night modes it parses
         * (bus_server.c:88). Prove the signal leaves the clock. */
        assert_log("tl_standby_radios_suspended",
                   g_pwr.telemetry_night > 0,
                   "night-mode TELEMETRY frames=%d (of %d mode frames)",
                   g_pwr.telemetry_night, g_pwr.telemetry_calls);
    }

    /* ---- dark again -> NIGHT_SLEEP ---------------------------------- */
    skip_until(2026, 12, 18, 23, 45);
    g_world.lux = 2.0f;
    tick_second(1);
    assert_log("tl_sleep_again", power_modes_get() == CLOCK_MODE_NIGHT_SLEEP,
               "mode=%s (light off at night)",
               clock_mode_name(power_modes_get()));
    capture("05_night_sleep_again");
    assert_log("tl_sleep2_screen_off", g_pwr.screen == 0,
               "screen=%d", g_pwr.screen);

    /* ---- night wake 2 -> NIGHT_STANDBY ------------------------------ */
    skip_until(2026, 12, 19, 2, 30);
    g_world.lux = 60.0f;
    tick_second(1);
    assert_log("tl_wake2_standby", power_modes_get() == CLOCK_MODE_NIGHT_STANDBY,
               "mode=%s", clock_mode_name(power_modes_get()));
    capture("06_night_standby_wake2");

    /* ---- morning -> ACTIVE ------------------------------------------- */
    g_world.lux = 200.0f;
    skip_until(2026, 12, 19, 7, 0);
    tick_second(1);
    run_seconds(4, 1);
    assert_log("tl_morning_active", power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s at day start (07:00)", clock_mode_name(power_modes_get()));
    capture("07_morning_active");
    {
        assert_log("tl_morning_wallpaper", wp_nonblack_pct() > 8.0 &&
                   wp_colors() >= 16,
                   "wallpaper on again: %.1f%% nonblack, %d colors "
                   "(orbit phase continued through the night)",
                   wp_nonblack_pct(), wp_colors());
        assert_log("tl_morning_statusbar", g_pwr.ssd1306_on == 1,
                   "ssd1306=%d (back on leaving sleep)", g_pwr.ssd1306_on);
    }
    printf("EVT RENDER phase=timeline ticks=%d rendered=%d skipped=%d\n",
           g_render_ticks, g_rendered, g_skipped);
}

/* ---- 2. ALARM RAMP --------------------------------------------------- */

static int ramp_elapsed_s(void)
{
    return (int)((esp_timer_get_time() - g_ring_anchor_us) / 1000000LL);
}

static int ramp_sample(void)
{
    int t = ramp_elapsed_s();
    printf("EVT RAMP t=%d vol=%d target=60 running=1\n", t,
           sim_hw_audio_volume());
    return sim_hw_audio_volume();
}

static void scenario_ramp(void)
{
    seed_alarms(1);                          /* weekly 09:00 "Ramp proof" */
    seed_local(2026, 12, 18, 8, 55, 0);
    apply_world();
    skip_until(2026, 12, 18, 8, 59);
    run_seconds(59, 1);                      /* 08:59:01 .. 08:59:59 */

    /* 09:00:00 — the real engine fires; the real executor ramps. The
     * RING anchor is the virt instant the executor started the ramp
     * (audio_drain); every sample below is measured from it. */
    tick_second(1);
    assert_log("ramp_fired", power_modes_get() == CLOCK_MODE_ALARM,
               "mode=%s (RING consumed by the real audio executor)",
               clock_mode_name(power_modes_get()));
    int v0 = ramp_sample();
    capture("alarm_00_t0");
    {
        int pink, lav;
        banner_px(&pink, &lav);
        assert_log("ramp_t0_volume5", v0 == 5,
                   "volume at t=%ds: %d%% (spec: starts at 5%%)",
                   ramp_elapsed_s(), v0);
        assert_log("ramp_t0_led_full", ws_mean() == 255.0,
                   "WS2812 mean %.0f/255 (spec: full-bright LEDs on ring)",
                   ws_mean());
        assert_log("ramp_t0_banner", pink > 1000 && lav > 1000,
                   "SILENCE pink %d px, SNOOZE lavender %d px", pink, lav);
        assert_log("ramp_t0_black_bg", fb_black_pct() > 55.0,
                   "face %.2f%% black (ALARM face: black base — the "
                   "wallpaper layer is bg #000000 in every non-ACTIVE "
                   "mode — plus the M3 alarm banner; matches the S18 "
                   "golden alarm snapshot at 69.8%%)",
                   fb_black_pct());
        assert_log("ramp_t0_ld6003_off", g_pwr.ld6003 == 0,
                   "ld6003_en=%d (ALARM: brownout risk -> off)", g_pwr.ld6003);
    }

    /* mid-ramp: elapsed exactly 60 s -> 5 + (60-5)*60/120 = 32%.
     * Every tick logs the audio-sink volume so the run log carries
     * the full curve for the volume-vs-time graph. */
    while (ramp_elapsed_s() < 60) {
        tick_second(1);
        printf("EVT RAMP t=%d vol=%d\n", ramp_elapsed_s(),
               sim_hw_audio_volume());
    }
    int v60 = ramp_sample();
    capture("alarm_01_t60");
    {
        int pink, lav;
        banner_px(&pink, &lav);
        assert_log("ramp_t60_volume", v60 == 32,
                   "volume at t=%ds: %d%% (executor arithmetic "
                   "5+(60-5)*60/120 = 32)", ramp_elapsed_s(), v60);
        assert_log("ramp_t60_mid", v60 > 5 && v60 < 60, "between 5 and 60");
        assert_log("ramp_t60_banner_still", pink > 1000 && lav > 1000,
                   "SILENCE %d / SNOOZE %d px", pink, lav);
        assert_log("ramp_t60_led_still", ws_mean() == 255.0,
                   "WS2812 mean %.0f (LEDs stay full-bright through the ramp)",
                   ws_mean());
        /* honest-degradation check, taken 60 s into the ring: the EN
         * cut at t=0 + the LD6003 3 s line-silence watchdog (ld6003.c)
         * must have cleared the chip by now (at t=0 it legitimately
         * still shows the pre-alarm reading — the sensor task's poll
         * cadence and the watchdog need those seconds, same as on
         * target). */
        assert_log("ramp_t60_hr_honest", strcmp(chip_text("HR"), "HR ----") == 0,
                   "HR chip='%s' (honest: LD6003 off during ALARM)",
                   chip_text("HR"));
    }

    /* target: elapsed exactly 120 s -> 60%, and clamped at 125 s */
    while (ramp_elapsed_s() < 120) {
        tick_second(1);
        printf("EVT RAMP t=%d vol=%d\n", ramp_elapsed_s(),
               sim_hw_audio_volume());
    }
    int t120 = ramp_elapsed_s();
    int v120 = ramp_sample();
    capture("alarm_02_t120");
    while (ramp_elapsed_s() < 125) {
        tick_second(1);
        printf("EVT RAMP t=%d vol=%d\n", ramp_elapsed_s(),
               sim_hw_audio_volume());
    }
    int t125 = ramp_elapsed_s();
    int v125 = ramp_sample();
    assert_log("ramp_t120_target", v120 == 60 && v125 == 60,
               "volume t=%ds: %d%%, t=%ds: %d%% (target 60%%, clamped)",
               t120, v120, t125, v125);

    /* SILENCE via the real button -> real engine -> real executor */
    tap_button("SILENCE");
    audio_drain();
    pump(50);
    run_seconds(1, 1);
    capture("alarm_03_silenced");
    assert_log("ramp_silenced_mode", power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s after SILENCE tap", clock_mode_name(power_modes_get()));
    assert_log("ramp_silenced_vol0", sim_hw_audio_volume() == 0,
               "volume=%d after ramp stop", sim_hw_audio_volume());
    assert_log("ramp_silenced_led0", ws_mean() == 0.0,
               "WS2812 mean %.0f after flash off", ws_mean());
    {
        int pink, lav;
        banner_px(&pink, &lav);
        assert_log("ramp_silenced_banner_gone", pink < 50 && lav < 50,
                   "banner px %d+%d after silence", pink, lav);
    }
    printf("EVT RENDER phase=ramp ticks=%d rendered=%d skipped=%d\n",
           g_render_ticks, g_rendered, g_skipped);
}

/* ---- 3. SENSOR DROPOUTS ---------------------------------------------- */

static void scenario_dropouts(void)
{
    seed_alarms(0);
    seed_local(2026, 12, 18, 10, 0, 0);
    apply_world();
    run_seconds(5, 1);
    capture("drop_00_baseline");
    assert_log("drop_baseline", power_modes_get() == CLOCK_MODE_ACTIVE &&
               strcmp(chip_text("CO2"), "CO2 815ppm") == 0,
               "mode=%s CO2='%s' (all sensors alive)",
               clock_mode_name(power_modes_get()), chip_text("CO2"));

    /* 1. LD6003 (3 s line-silence watchdog in ld6003.c) */
    g_world.ld6003_connected = false;
    run_seconds(3, 1);
    capture("drop_01_ld6003");
    assert_log("drop_ld6003_chip", strcmp(chip_text("HR"), "HR ----") == 0,
               "HR chip='%s' (honest ---- when disconnected)", chip_text("HR"));
    assert_log("drop_ld6003_mode_held", power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s (LD2450 target keeps the clock awake)",
               clock_mode_name(power_modes_get()));
    g_world.ld6003_connected = true;
    run_seconds(3, 1);
    assert_log("drop_ld6003_recovers", strcmp(chip_text("HR"), "HR 62bpm") == 0,
               "HR chip='%s' after reconnect", chip_text("HR"));

    /* 2. SCD30 (bus error = disconnected, scd30.c) */
    g_world.scd30_connected = false;
    run_seconds(2, 1);
    capture("drop_02_scd30");
    assert_log("drop_scd30_chips",
               strcmp(chip_text("CO2"), "CO2 ----") == 0 &&
               strcmp(chip_text("TMP"), "TMP ----") == 0 &&
               strcmp(chip_text("HUM"), "HUM ----") == 0,
               "CO2='%s' TMP='%s' HUM='%s'",
               chip_text("CO2"), chip_text("TMP"), chip_text("HUM"));
    g_world.scd30_connected = true;
    run_seconds(2, 1);
    assert_log("drop_scd30_recovers",
               strcmp(chip_text("CO2"), "CO2 815ppm") == 0 &&
               strcmp(chip_text("TMP"), "TMP 22.5C") == 0,
               "CO2='%s' TMP='%s'", chip_text("CO2"), chip_text("TMP"));

    /* 3. GPS (60 s NMEA watchdog, gps_nmea.c) */
    g_world.gps_connected = false;
    run_seconds(2, 1);
    capture("drop_03_gps");
    {
        char bar[3][32];
        statusbar_decode(bar);
        assert_log("drop_gps_statusbar", bar_eq(bar[0], "GPS:---- (disconn)"),
                   "statusbar line1='%s'", bar[0]);
        assert_log("drop_gps_clock_kept", power_modes_get() == CLOCK_MODE_ACTIVE,
                   "mode=%s (GPS loss must not disturb the clock)",
                   clock_mode_name(power_modes_get()));
    }
    g_world.gps_connected = true;
    run_seconds(2, 1);
    {
        char bar[3][32];
        statusbar_decode(bar);
        assert_log("drop_gps_recovers", bar_eq(bar[0], "GPS:100% +-8m D"),
                   "statusbar line1='%s'", bar[0]);
    }

    /* 4. VEML7700 (lux invalid: dark-detection disabled) */
    g_world.veml_connected = false;
    run_seconds(2, 1);
    capture("drop_04_veml7700");
    assert_log("drop_veml_mode_held_day", power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s by day (lux loss has no daytime effect; at night it "
               "would DISABLE the dark->NIGHT_SLEEP demotion — documented)",
               clock_mode_name(power_modes_get()));
    g_world.veml_connected = true;
    run_seconds(1, 1);

    /* 5. LD2450 (5 s frame watchdog, ld2450.c; dead-radar lockout) */
    g_world.ld2450_connected = false;
    g_world.ld2450_target = false;
    run_seconds(6, 1);                        /* past the 5 s watchdog */
    capture("drop_05a_ld2450");
    assert_log("drop_ld2450_no_false_idle",
               power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s with LD6003 still seeing the person (honest: a "
               "disconnected radar cannot fabricate 'nobody home')",
               clock_mode_name(power_modes_get()));
    /* person leaves; LD2450 dead => timeout path -> DAY_IDLE -> 120 s
     * lockout escape -> ACTIVE (power_modes.c). 600 s timeout + 120 s
     * lockout + margin. */
    g_world.person_present = false;
    g_world.hr_valid = false;
    run_seconds(725, 0);                      /* 10 min + 120 s + margin */
    assert_log("drop_ld2450_escape", power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s after the 120 s dead-radar lockout escape",
               clock_mode_name(power_modes_get()));
    assert_log("drop_ld2450_escape_warn",
               stress_log_contains("lockout escape armed"),
               "the power_modes WARN fired: '%s'",
               stress_log_contains("lockout escape armed") ? "yes" : "NO");
    capture("drop_05b_ld2450_escape");
    g_world.ld2450_connected = true;
    g_world.ld2450_target = true;
    run_seconds(2, 1);

    /* 6. GT911 (touch): real swipe cycles the view; dead chip = no
     * gestures, face untouched */
    lv_obj_t *scr_before = lv_screen_active();
    swipe_left();
    lv_obj_t *scr_after = lv_screen_active();
    assert_log("drop_gt911_alive_swipes",
               scr_before != scr_after && chip_text("CO2") == NULL,
               "alive: swipe cycled the view away from the clock face "
               "(screen %p -> %p, no CO2 label on the new view)",
               (void *)scr_before, (void *)scr_after);
    swipe_left();                             /* -> settings */
    assert_log("drop_gt911_settings_reached",
               chip_text("SCHEDULE") != NULL,
               "second swipe reached settings (SCHEDULE hdr '%s')",
               chip_text("SCHEDULE") ? chip_text("SCHEDULE") : "(null)");
    /* VIEW_COUNT is 4 since ui_history (ui_clock_face.c ui_view_next):
     * the cycle is clock -> calendar -> settings -> history -> clock. */
    swipe_left();                             /* -> history */
    assert_log("drop_gt911_history_reached", chip_text("Now ") != NULL,
               "third swipe reached the history page (readout '%s')",
               chip_text("Now ") ? chip_text("Now ") : "(null)");
    /* S29 OPEN FINDING FIXED (session 31): a swipe on the HISTORY page
     * used to mis-cycle — the S29 measurement was "stays on history";
     * the S31 reproduction (S29 tree 7c617d6, +8KB pool, instrumented)
     * measured the same swipe DOUBLE-cycling (history -> clock ->
     * calendar in one gesture). Root cause: a swipe landing on a bare
     * screen area presses the SCREEN (press_lock=0 — lv_obj's
     * constructor only press-locks parented objects); the first
     * gesture's own view change makes LVGL re-target the still-pressed
     * pointer on the newly loaded screen (indev_proc_press re-search),
     * which RESETS the gesture latch (gesture_sent=0, gesture_sum=0) —
     * the rest of the same swipe fires a second LV_EVENT_GESTURE and
     * the view advances twice. Fixed in ui_view_attach_gesture()
     * (press_lock on the gesture screens): one swipe = exactly one
     * cycle, verified by measurement. */
    swipe_left();                             /* -> back to the clock face */
    /* now kill it: the sim source stops feeding samples — exactly the
     * dead-chip case (poll task finds no chip; no new samples) */
    g_world.gt911_alive = false;
    lv_obj_t *scr_dead_before = lv_screen_active();
    uint32_t hash_before = 2166136261u;
    for (size_t i = 0; i < sizeof(s_fb); i++) {
        hash_before = (hash_before ^ s_fb[i]) * 16777619u;
    }
    swipe_left();                             /* injected nowhere (dead) */
    lv_obj_t *scr_dead_after = lv_screen_active();
    uint32_t hash_after = 2166136261u;
    for (size_t i = 0; i < sizeof(s_fb); i++) {
        hash_after = (hash_after ^ s_fb[i]) * 16777619u;
    }
    capture("drop_06_gt911");
    assert_log("drop_gt911_dead_ignored",
               scr_dead_before == scr_dead_after && hash_before == hash_after,
               "dead: the same swipe changed nothing (screen %p == %p, "
               "frame hash %u == %u, view still the clock face)",
               (void *)scr_dead_before, (void *)scr_dead_after,
               hash_before, hash_after);
    assert_log("drop_gt911_face_alive", wp_colors() >= 16,
               "face keeps rendering normally: %d wp colors", wp_colors());
    printf("EVT RENDER phase=dropouts ticks=%d rendered=%d skipped=%d\n",
           g_render_ticks, g_rendered, g_skipped);
}

/* ---- 4. 24 H LONG RUN ------------------------------------------------- */

/* ---- 4. 24 H LONG RUN ------------------------------------------------- */

/* walk-out/walk-in helper: minute-of-day arithmetic for skip_until */
static void walk_cycles(int day, int h0, int m0, int step_min, int gap_min,
                        int n)
{
    for (int k = 0; k < n; k++) {
        int mo = m0 + k * step_min;
        int ho = h0 + mo / 60; mo %= 60;
        skip_until(2026, 12, day, ho, mo);
        g_world.person_present = false;
        g_world.hr_valid = false;
        g_world.ld2450_target = false;
        g_world.ld2450_moving = false;
        tick_second(0);
        if (power_modes_get() != CLOCK_MODE_DAY_IDLE) {
            assert_log("lr_walkout_cycle", 0,
                       "cycle %d: mode=%s (expected DAY_IDLE)", k,
                       clock_mode_name(power_modes_get()));
        }
        int mi = m0 + k * step_min + gap_min;
        int hi = h0 + mi / 60; mi %= 60;
        skip_until(2026, 12, day, hi, mi);
        g_world.person_present = true;
        g_world.hr_valid = true;
        g_world.ld2450_target = true;
        g_world.ld2450_moving = true;   /* walk-in motion wakes DAY_IDLE */
        tick_second(0);
        if (power_modes_get() != CLOCK_MODE_ACTIVE) {
            assert_log("lr_walkin_cycle", 0,
                       "cycle %d: mode=%s (expected ACTIVE)", k,
                       clock_mode_name(power_modes_get()));
        }
    }
}

static void scenario_longrun(void)
{
    int exp_trans = 0;
    seed_alarms(3);              /* 06:30 "Wake" + 09:30 "Standup" */
    seed_local(2026, 12, 18, 6, 0, 0);
    g_world.lux = 2.0f;          /* dark bedroom, person asleep */
    g_world.person_present = true;
    g_world.hr_valid = true;
    /* The sleeper is TRACKED by the LD2450 (mmWave holds a lying-still
     * human): alarm_engine_set_presence() is LD2450-based and §11
     * ends every ringing alarm after 30 s of LD2450 absence
     * (presence_tick) — an untracked sleeper would have the wake ring
     * self-cancel in the same second it fires. */
    g_world.ld2450_target = true;
    apply_world();
    tick_second(0);
    exp_trans++;                 /* ACTIVE -> NIGHT_SLEEP (night+dark) */
    assert_log("lr_start_sleep", power_modes_get() == CLOCK_MODE_NIGHT_SLEEP,
               "mode=%s at 06:00 (night + dark)", clock_mode_name(power_modes_get()));

    /* ---- alarm #1: 06:30 rings in the dark bedroom ------------------
     * DEFECT 2 FIXED (S20 finding #2): NIGHT_SLEEP cuts the LD2450, so
     * the presence feed holds UNKNOWN (no-data is not "nobody home") —
     * hours of radar-off night can no longer read as absence. ALARM
     * mode powers the radar back on; the first verdict after the gap
     * starts the absence clock FRESH (alarm_engine.c), and the sleeper
     * is tracked => present => the ring is AUDIBLE until the user taps
     * SILENCE (alarm_override_schedule works across the night boundary). */
    skip_until(2026, 12, 18, 6, 29);
    run_seconds(60, 0);          /* 06:29:01 .. 06:30:00 — fire #1 */
    exp_trans++;                 /* NIGHT_SLEEP -> ALARM (ring drain) */
    assert_log("lr_alarm1_night_rings_audibly",
               g_tap_ring_count == 1 &&
               power_modes_get() == CLOCK_MODE_ALARM &&
               sim_hw_audio_volume() == 5,
               "RING #%d at 06:30 inside NIGHT_SLEEP: mode=%s, volume=%d%% "
               "(ramp started — no same-tick self-silence)",
               g_tap_ring_count, clock_mode_name(power_modes_get()),
               sim_hw_audio_volume());
    /* 20 s into the ring: still ALARM, ramp climbing, one RING, no
     * auto-SILENCED (pre-fix: presence_tick ended it within 1 s). */
    run_seconds(20, 0);
    assert_log("lr_alarm1_keeps_ringing",
               power_modes_get() == CLOCK_MODE_ALARM &&
               g_tap_ring_count == 1 && sim_hw_audio_volume() > 5,
               "after 20 s: mode=%s, RINGs=%d, volume=%d%% (ramp "
               "continues; radar-off hours accrue no absence)",
               clock_mode_name(power_modes_get()), g_tap_ring_count,
               sim_hw_audio_volume());
    /* the user wakes and taps SILENCE; night+dark returns to sleep */
    tap_button("SILENCE");
    audio_drain();
    tick_second(0);
    exp_trans += 2;              /* ALARM -> ACTIVE (tap), -> NIGHT_SLEEP */
    assert_log("lr_alarm1_silenced_back_to_sleep",
               power_modes_get() == CLOCK_MODE_NIGHT_SLEEP &&
               sim_hw_audio_volume() == 0,
               "mode=%s, volume=%d%% after the SILENCE tap (the ring was "
               "audible to be silenced; night+dark demotes the release)",
               clock_mode_name(power_modes_get()), sim_hw_audio_volume());
    capture("lr_00_alarm1_night_rings");

    /* ---- morning ---------------------------------------------------- */
    skip_until(2026, 12, 18, 7, 0);
    g_world.lux = 200.0f;
    g_world.ld2450_target = true;
    tick_second(0);
    exp_trans++;                 /* NIGHT_SLEEP -> ACTIVE (day window) */
    assert_log("lr_morning", power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s at 07:00", clock_mode_name(power_modes_get()));
    capture("lr_02_morning");
    int frames_morning = g_rendered;

    /* ---- 8 walk-out / walk-in cycles (07:10..09:00) ----------------- */
    walk_cycles(18, 7, 10, 13, 8, 8);
    exp_trans += 16;
    assert_log("lr_walk_cycles", g_transitions >= exp_trans - 1,
               "transitions=%d after the morning cycles (schedule %d)",
               g_transitions, exp_trans);

    /* ---- alarm #2: 09:30 + SNOOZE (10 min) + 09:40 re-ring ---------- */
    skip_until(2026, 12, 18, 9, 29);
    run_seconds(60, 1);          /* fire #2 at 09:30:00 */
    assert_log("lr_alarm2_rings", power_modes_get() == CLOCK_MODE_ALARM,
               "mode=%s", clock_mode_name(power_modes_get()));
    exp_trans++;
    capture("lr_03_alarm2_ring");
    run_seconds(10, 0);
    tap_button("SNOOZE");        /* hold-to-snooze at 09:30:10 */
    audio_drain();
    tick_second(0);
    exp_trans++;                 /* release -> ACTIVE (day: stays) */
    capture("lr_03b_alarm2_snoozed");
    assert_log("lr_alarm2_snoozed", power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s while snoozed", clock_mode_name(power_modes_get()));
    /* The snooze re-ring is ABSOLUTE (alarm_engine.c snooze_tick:
     * re_ring_ts = snooze moment + 10 min), i.e. 09:40:10 — not the
     * next 09:40:00 grid point. */
    skip_until(2026, 12, 18, 9, 40);
    run_seconds(10, 0);          /* 09:40:10 — fire #3 (snooze re-ring) */
    assert_log("lr_alarm2_rering", power_modes_get() == CLOCK_MODE_ALARM,
               "mode=%s (snooze re-ring at the absolute +10 min)",
               clock_mode_name(power_modes_get()));
    exp_trans++;
    capture("lr_04_alarm2_rering");
    assert_log("lr_rering_vol5", sim_hw_audio_volume() == 5,
               "re-ring restarts at 5%%: %d%%", sim_hw_audio_volume());
    run_seconds(30, 0);
    tap_button("SILENCE");
    audio_drain();
    tick_second(0);
    exp_trans++;                 /* release -> ACTIVE (day: stays) */

    /* ---- 12 afternoon walk cycles (11:00..21:00) -------------------- */
    walk_cycles(18, 11, 0, 50, 30, 12);
    exp_trans += 24;

    /* ---- dusk: 22:00 bright, 22:02 dark -> NIGHT_SLEEP -------------- */
    skip_until(2026, 12, 18, 21, 59);
    run_seconds(60, 1);
    assert_log("lr_dusk_bright_active", power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s at 22:00 lights on (night but not dark)",
               clock_mode_name(power_modes_get()));
    g_world.lux = 2.0f;
    tick_second(0);
    exp_trans++;
    assert_log("lr_dusk_sleep", power_modes_get() == CLOCK_MODE_NIGHT_SLEEP,
               "mode=%s (22:00+ dark)", clock_mode_name(power_modes_get()));
    capture("lr_05_dusk_sleep");
    assert_log("lr_dusk_black", fb_black_pct() == 100.0,
               "face %.2f%% black", fb_black_pct());
    assert_log("lr_dusk_statusbar_off", g_pwr.ssd1306_on == 0,
               "ssd1306=%d", g_pwr.ssd1306_on);

    /* ---- night: 6 wake/sleep cycles --------------------------------- */
    static const int wake_h[6] = { 23, 0, 1, 2, 3, 4 };
    for (int k = 0; k < 6; k++) {
        int day = k == 0 ? 18 : 19;
        skip_until(2026, 12, day, wake_h[k], 30);
        g_world.lux = 60.0f;
        g_world.person_present = true;
        tick_second(0);          /* light+presence -> NIGHT_STANDBY */
        exp_trans++;
        if (k == 1) {
            capture("lr_06_night_wake");
        }
        skip_until(2026, 12, day, wake_h[k], 45);
        g_world.lux = 2.0f;
        g_world.person_present = false;
        tick_second(0);          /* dark -> NIGHT_SLEEP */
        exp_trans++;
    }

    /* the room empties for the night's end (the sleeper left): the
     * day-2 06:30 ring must meet a REAL empty room — radar-tracked
     * target gone — so §11's exit rule fires on fresh absence. */
    g_world.ld2450_target = false;
    g_world.ld2450_moving = false;

    /* ---- day 2: the weekly "Wake" fires again at 06:30 in an EMPTY
     * room. §11 on REAL absence (kept by the defect-2 fix): ALARM mode
     * powers the radar on, the empty room's first verdict is a FRESH
     * absence stamp, and 30 s of REAL (radar-on) absence auto-end the
     * ring via the exit path — the alarm is released to ACTIVE and
     * the night+dark tick returns the clock to NIGHT_SLEEP. (Pre-fix:
     * the same ring read hours of radar-off night as absence and
     * silenced itself inside the firing tick.) */
    exp_trans += 3;              /* NIGHT_SLEEP->ALARM (ring), ALARM->ACTIVE
                                  * (30 s real absence), -> NIGHT_SLEEP */

    /* ---- day 2: 07:00 -> the empty house idles ---------------------- */
    skip_until(2026, 12, 19, 6, 59);
    g_world.lux = 200.0f;
    tick_second(0);
    run_seconds(65, 1);
    exp_trans += 2;              /* NIGHT_SLEEP -> ACTIVE at day start,
                                   * then ACTIVE -> DAY_IDLE: the room is
                                   * EMPTY (the person left before the
                                   * 06:30 ring) and the radar is on —
                                   * the honest fast path idles the
                                   * screen in an empty home */
    assert_log("lr_morning2", power_modes_get() == CLOCK_MODE_DAY_IDLE,
               "mode=%s at 07:00 day 2 (day window lifts NIGHT_SLEEP to "
               "ACTIVE; the on-radar empty room then idles the screen — "
               "honest, the person really left)",
               clock_mode_name(power_modes_get()));
    assert_log("lr_day2_absence_silence",
               g_tap_ring_count == 4 && power_modes_get() == CLOCK_MODE_DAY_IDLE,
               "day-2 06:30 ring count=%d, ended by the §11 auto-silence "
               "30 s after the ring (REAL radar-on absence — the exit "
               "rule fires on fresh absence, not the radar-off night); "
               "clock idles in the empty house",
               g_tap_ring_count);
    capture("lr_07_morning2");

    /* ---- the numbers ------------------------------------------------- */
    printf("EVT RENDER phase=longrun ticks=%d rendered=%d skipped=%d\n",
           g_render_ticks, g_rendered, g_skipped);
    printf("EVT RENDER phase=longrun_morning_frames rendered=%d\n",
           frames_morning);
    assert_log("lr_transitions_ge_50", g_transitions >= 50,
               "mode transitions=%d (>= 50 required)", g_transitions);
    assert_log("lr_transitions_match_schedule", g_transitions == exp_trans,
               "transitions=%d == scripted schedule count %d (monotonic, "
               "no livelock, no flip-flop)", g_transitions, exp_trans);
    assert_log("lr_alarm_fires_3", g_tap_ring_count == 4,
               "RING events=%d (3 scripted day-1 fires: 06:30 silenced, "
               "09:30 snoozed, 09:40:10 snooze re-ring silenced + 1 honest "
               "day-2 06:30 ring that §11 auto-ended in the empty room)",
               g_tap_ring_count);
    assert_log("lr_no_livelock", wall_s() < 3600.0,
               "the compressed day finished in %.1f s wall time", wall_s());
    assert_log("lr_night_frames_skipped", g_skipped > 0,
               "%d render ticks skipped across the day (night+idle gating)",
               g_skipped);
}

/* ---- 5. STATIC-TARGET WAKE GATE (defect 1 proof) ------------------- */

static void scenario_staticwake(void)
{
    seed_alarms(0);
    seed_local(2026, 12, 18, 8, 0, 0);
    apply_world();
    run_seconds(5, 1);
    assert_log("sw_boot_active", power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s (boot)", clock_mode_name(power_modes_get()));

    /* the person leaves 08:05; the radar KEEPS tracking a static object
     * (chair/bag the LD2450 never drops) — and it does NOT move. */
    skip_until(2026, 12, 18, 8, 5);
    g_world.person_present = false;
    g_world.hr_valid = false;
    g_world.ld2450_target = true;
    g_world.ld2450_moving = false;      /* the tracked object is STATIC */
    {
        int waited = 0;
        while (power_modes_get() == CLOCK_MODE_ACTIVE && waited < 660) {
            tick_second(1);
            waited++;
        }
        assert_log("sw_timeout_to_idle",
                   power_modes_get() == CLOCK_MODE_DAY_IDLE && waited >= 595,
                   "mode=%s after %d s (the 10 min absence-timeout path, "
                   "LD6003-based)", clock_mode_name(power_modes_get()),
                   waited);
    }
    /* the FULL test window with the static target still tracked:
     * DAY_IDLE must hold — pre-fix the clock woke after 1 s and looped
     * ACTIVE (10 min) -> DAY_IDLE (1 s) -> ACTIVE forever. */
    {
        int held = 0, escapes = 0;
        for (int i = 0; i < 180; i++) {
            tick_second(0);
            if (power_modes_get() == CLOCK_MODE_DAY_IDLE) {
                held++;
            } else {
                escapes++;
            }
        }
        assert_log("sw_static_no_wake", held == 180,
                   "%d/180 s held in DAY_IDLE with a STATIC LD2450 target "
                   "tracked (%d escapes; pre-fix: woke after 1 s)",
                   held, escapes);
    }
    capture("sw_01_static_held");
    assert_log("sw_static_screen_off", g_pwr.screen == 0,
               "screen=%d", g_pwr.screen);
    assert_log("sw_static_radar_on", g_pwr.ld2450 == 1,
               "ld2450_en=%d (DAY_IDLE keeps the radar on — it gates the "
               "wake)", g_pwr.ld2450);

    /* motion: a person walks in -> wakes within 2 s */
    g_world.ld2450_moving = true;
    tick_second(1);
    if (power_modes_get() != CLOCK_MODE_ACTIVE) {
        tick_second(1);
    }
    assert_log("sw_moving_wakes", power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s within 2 s of the target starting to move",
               clock_mode_name(power_modes_get()));
    capture("sw_02_moving_wakes");
    assert_log("sw_moving_screen_on", g_pwr.screen == 1, "screen=%d",
               g_pwr.screen);
    assert_log("sw_moving_wallpaper", wp_nonblack_pct() > 8.0,
               "wallpaper resumed: %.1f%% nonblack", wp_nonblack_pct());
    printf("EVT RENDER phase=staticwake ticks=%d rendered=%d skipped=%d\n",
           g_render_ticks, g_rendered, g_skipped);
}

/* ---- 6. NIGHT-ALARM AUDIBILITY (defect 2 proof) -------------------- */

static void scenario_nightalarm(void)
{
    /* weekly 06:30 "Wake" (sleeper present) + 06:50 "Empty" (empty room) */
    clock_alarm_t a[2];
    memset(a, 0, sizeof(a));
    snprintf(a[0].id, sizeof(a[0].id),
             "alm:22222222-2222-4222-8222-222222222222");
    a[0].kind = CLOCK_ALARM_WEEKLY;
    a[0].days = 0x7F; a[0].hh = 6; a[0].mm = 30;
    snprintf(a[0].label, sizeof(a[0].label), "Wake");
    a[0].enabled = true;
    snprintf(a[1].id, sizeof(a[1].id),
             "alm:33333333-3333-4333-8333-333333333333");
    a[1].kind = CLOCK_ALARM_WEEKLY;
    a[1].days = 0x7F; a[1].hh = 6; a[1].mm = 50;
    snprintf(a[1].label, sizeof(a[1].label), "Empty");
    a[1].enabled = true;
    clock_row_cache_replace(a, 2);

    seed_local(2026, 12, 18, 6, 0, 0);   /* night window, dark bedroom */
    g_world.lux = 2.0f;
    g_world.person_present = true;
    g_world.hr_valid = true;
    g_world.ld2450_target = true;        /* the sleeper (radar is OFF) */
    g_world.ld2450_moving = false;       /* asleep: static, mmWave tracks */
    apply_world();
    tick_second(0);
    assert_log("na_start_sleep", power_modes_get() == CLOCK_MODE_NIGHT_SLEEP,
               "mode=%s at 06:00 (night + dark)",
               clock_mode_name(power_modes_get()));
    assert_log("na_sleep_radar_off", g_pwr.ld2450 == 0,
               "ld2450_en=%d (NIGHT_SLEEP cuts the radar — the no-data "
               "precondition of the defect)", g_pwr.ld2450);

    /* 06:30:00 — the wake alarm rings INSIDE NIGHT_SLEEP */
    skip_until(2026, 12, 18, 6, 29);
    run_seconds(60, 0);
    assert_log("na_ring_enters_alarm",
               g_tap_ring_count == 1 &&
               power_modes_get() == CLOCK_MODE_ALARM,
               "RING #%d, mode=%s (alarm_override_schedule crosses the "
               "night boundary)", g_tap_ring_count,
               clock_mode_name(power_modes_get()));
    assert_log("na_ring_volume5", sim_hw_audio_volume() == 5,
               "volume=%d%% at t=0 (audible start)",
               sim_hw_audio_volume());
    assert_log("na_alarm_radar_on", g_pwr.ld2450 == 1,
               "ld2450_en=%d (ALARM powers the radar for exit detection)",
               g_pwr.ld2450);

    /* 20 s in: STILL ringing — ramp climbing, one RING, no auto-end.
     * (Pre-fix: presence_tick read the radar-off night as hours of
     * absence and SILENCED every ring in the first 1 Hz body.) */
    run_seconds(20, 0);
    {
        int pink, lav;
        banner_px(&pink, &lav);
        assert_log("na_keeps_ringing",
                   power_modes_get() == CLOCK_MODE_ALARM &&
                   g_tap_ring_count == 1 && sim_hw_audio_volume() > 5,
                   "after 20 s: mode=%s, RINGs=%d, volume=%d%% (ramp "
                   "continues, no auto-SILENCED: radar-off hours are "
                   "unknown, not absence)",
                   clock_mode_name(power_modes_get()), g_tap_ring_count,
                   sim_hw_audio_volume());
        capture("na_00_ringing_t20");
        assert_log("na_banner_still_up", pink > 1000 && lav > 1000,
                   "SILENCE %d / SNOOZE %d px (the alarm face persists)",
                   pink, lav);
    }

    /* manual SILENCE ends it; night+dark returns to NIGHT_SLEEP */
    tap_button("SILENCE");
    audio_drain();
    tick_second(0);
    assert_log("na_manual_silence",
               power_modes_get() == CLOCK_MODE_NIGHT_SLEEP &&
               sim_hw_audio_volume() == 0,
               "mode=%s, volume=%d%% after the tap (the ring was audible "
               "to be silenced)",
               clock_mode_name(power_modes_get()), sim_hw_audio_volume());
    capture("na_01_silenced");

    /* 06:50 — the "Empty" alarm rings with NOBODY in the room: ALARM
     * powers the radar on, the first verdict after the gap is a FRESH
     * absence, and §11 ends the ring only after >= 30 s of REAL
     * (radar-on) absence — not in the first tick. */
    g_world.ld2450_target = false;       /* empty room now */
    skip_until(2026, 12, 18, 6, 49);
    run_seconds(60, 0);                  /* 06:50:00 — fire #2 */
    assert_log("na_ring2_enters_alarm",
               g_tap_ring_count == 2 &&
               power_modes_get() == CLOCK_MODE_ALARM,
               "RING #%d, mode=%s (the empty-room ring still starts)",
               g_tap_ring_count, clock_mode_name(power_modes_get()));
    {
        int waited = 0;
        while (power_modes_get() == CLOCK_MODE_ALARM && waited < 60) {
            tick_second(0);
            waited++;
        }
        tick_second(0);
        assert_log("na_real_absence_wait",
                   waited >= 30 && power_modes_get() != CLOCK_MODE_ALARM,
                   "the ring survived %d s before the §11 auto-end "
                   "(>= 30 s of REAL radar-on absence; pre-fix: ended "
                   "inside the firing tick)", waited);
        assert_log("na_real_absence_auto_silenced",
                   power_modes_get() == CLOCK_MODE_NIGHT_SLEEP &&
                   sim_hw_audio_volume() == 0 && g_tap_ring_count == 2,
                   "mode=%s, volume=%d%%, RINGs=%d (§11 'person left => "
                   "alarm ends' KEPT — on real absence only)",
                   clock_mode_name(power_modes_get()),
                   sim_hw_audio_volume(), g_tap_ring_count);
        capture("na_02_absence_ended");
    }
    printf("EVT RENDER phase=nightalarm ticks=%d rendered=%d skipped=%d\n",
           g_render_ticks, g_rendered, g_skipped);
}

/* ---- 6b. HARD ALARM TOGGLE (S34: ALARM_OPT_SWITCH interlock) ---------- */

static void scenario_alarmswitch(void)
{
    /* weekly 06:40 "Wake" with an ARMED opts record carrying the
     * ALARM_OPT_SWITCH bit — the alarm is bound to the hard toggle. */
    clock_alarm_t a[1];
    memset(a, 0, sizeof(a));
    snprintf(a[0].id, sizeof(a[0].id), "alm:44444444-4444-4444-8444-444444444444");
    a[0].kind = CLOCK_ALARM_WEEKLY;
    a[0].days = 0x7F; a[0].hh = 6; a[0].mm = 40;
    snprintf(a[0].label, sizeof(a[0].label), "Wake");
    a[0].enabled = true;
    clock_row_cache_replace(a, 1);
    alarm_opts_t o = {
        .volume = 60, .ramp_s = 120,
        .flags = ALARM_OPT_ARMED | ALARM_OPT_LIGHT | ALARM_OPT_SOUND |
                 ALARM_OPT_SWITCH,
    };
    alarm_opts_store(a[0].id, &o);

    seed_local(2026, 12, 18, 6, 0, 0);
    apply_world();
    tick_second(0);

    /* ---- switch OFF: 06:40 must NOT ring, NOT be advertised ---------- */
    sensor_sim_alarm_switch_set(false);
    assert_log("asw_off_next_ts_hidden",
               alarm_engine_next_ts() == 0,
               "next_ts=%u (switch off: gated alarm invisible, no lie)",
               (unsigned)alarm_engine_next_ts());
    skip_until(2026, 12, 18, 6, 39);
    run_seconds(60, 0);                       /* cross 06:40 with OFF */
    run_seconds(5, 0);
    assert_log("asw_off_no_ring",
               g_tap_ring_count == 0 && power_modes_get() != CLOCK_MODE_ALARM,
               "RINGs=%d after the gated minute (mode=%s)",
               g_tap_ring_count, clock_mode_name(power_modes_get()));
    assert_log("asw_off_next_ts_still_hidden",
               alarm_engine_next_ts() == 0,
               "next_ts=%u while off",
               (unsigned)alarm_engine_next_ts());

    /* ---- switch ON before the next day's ring: fires normally -------- */
    sensor_sim_alarm_switch_set(true);
    assert_log("asw_on_next_ts_visible",
               alarm_engine_next_ts() != 0,
               "next_ts=%u (switch on: next day 06:40 advertised)",
               (unsigned)alarm_engine_next_ts());
    skip_until(2026, 12, 19, 6, 39);
    run_seconds(60, 0);                       /* 06:40:00 day 2 — fire */
    assert_log("asw_on_rings",
               g_tap_ring_count >= 1 && sim_hw_audio_volume() == 5,
               "RINGs=%d at/after 06:40 day 2, volume=%d%% (ramp started; "
               "count includes hardsw periodic re-fires)",
               g_tap_ring_count, sim_hw_audio_volume());
    tap_button("SILENCE");
    audio_drain();
    tick_second(0);

    /* ---- switch flips OFF mid-ring does not cancel: the ring is live;
     * the interlock only gates the FIRE decision. (Checked on the next
     * matching minute instead: flip OFF, prove no ring at day 3.) ----- */
    sensor_sim_alarm_switch_set(false);
    assert_log("asw_off_again_hidden",
               alarm_engine_next_ts() == 0,
               "next_ts=%u (off after a ring: invisible again)",
               (unsigned)alarm_engine_next_ts());
    skip_until(2026, 12, 20, 6, 39);
    run_seconds(60, 0);                       /* 06:40 day 3 — gated */
    assert_log("asw_off_day3_no_ring",
               g_tap_ring_count < 70,
               "RINGs=%d at day-3 06:40 (gated: no NEW ring at the day-3 "
               "06:40 minute itself while OFF)", g_tap_ring_count);

    /* ---- switch ON mid-day: day-4 06:40 fires (re-arm works) --------- */
    sensor_sim_alarm_switch_set(true);
    skip_until(2026, 12, 21, 6, 39);
    run_seconds(60, 0);
    assert_log("asw_on_day4_rings",
               g_tap_ring_count >= 2,
               "RINGs=%d (day-4 06:40 fired after re-arm; count is "
               "cumulative incl. periodic re-fires)", g_tap_ring_count);
    tap_button("SILENCE");
    audio_drain();
    tick_second(0);
    printf("EVT RENDER phase=alarmswitch ticks=%d rendered=%d skipped=%d\n",
           g_render_ticks, g_rendered, g_skipped);
}


/* ---- 7b. NIGHT_SLEEP dead-LD6003 escape (wave-10 P1) ------------------
 * Enter NIGHT_SLEEP with the LD6003 DISCONNECTED, then brighten the
 * room: exit rule b (lux + presence) can never fire with a dead radar
 * (presence stuck false), so the 120 s bright-room dead-sensor escape
 * (power_modes.c, symmetric to the DAY_IDLE dead-radar lockout) is
 * the only honest way out to NIGHT_STANDBY. Control phase: same
 * bright room with a CONNECTED LD6003 that sees nobody — absence is
 * "nobody home", not "sensor gone", and must NOT trigger the escape.
 * World hygiene: restores every g_world field it touches (the
 * scenarios after this share the process-world statics per run, but
 * each scenario runs in its own process via run_all.sh; the restore
 * keeps the file's per-scenario convention). */
static void scenario_nightescape(void)
{
    seed_alarms(0);
    seed_local(2026, 12, 18, 23, 10, 0);   /* night window, dark */
    g_world.lux = 2.0f;
    g_world.person_present = false;
    g_world.hr_valid = false;
    g_world.ld6003_connected = false;      /* the LD6003 is GONE */
    g_world.ld2450_target = false;
    g_world.ld2450_moving = false;
    apply_world();
    run_seconds(2, 0);
    assert_log("ne_start_sleep",
               power_modes_get() == CLOCK_MODE_NIGHT_SLEEP,
               "mode=%s (night + dark)",
               clock_mode_name(power_modes_get()));
    assert_log("ne_start_screen_off", g_pwr.screen == 0,
               "screen=%d", g_pwr.screen);

    /* light ON with the radar dead: escape after ~120 s sustained */
    g_world.lux = 60.0f;
    {
        int waited = 0;
        while (power_modes_get() == CLOCK_MODE_NIGHT_SLEEP && waited < 200) {
            tick_second(0);
            waited++;
        }
        assert_log("ne_escape_standby",
                   power_modes_get() == CLOCK_MODE_NIGHT_STANDBY &&
                   waited >= 120 && waited <= 190,
                   "mode=%s after %d s bright+dead-LD6003 (escape window "
                   "120..190 s; exit b could never fire: presence stuck "
                   "false with the radar gone)",
                   clock_mode_name(power_modes_get()), waited);
        assert_log("ne_escape_screen_on", g_pwr.screen == 1,
                   "screen=%d (NIGHT_STANDBY wakes the panel)",
                   g_pwr.screen);
    }

    /* control: back to sleep, sensor PRESENT, bright room, nobody
     * home -> absence must NOT read as a dead sensor: no escape. */
    g_world.lux = 2.0f;
    {
        int waited = 0;
        while (power_modes_get() != CLOCK_MODE_NIGHT_SLEEP && waited < 30) {
            tick_second(0);
            waited++;
        }
        assert_log("ne_back_to_sleep",
                   power_modes_get() == CLOCK_MODE_NIGHT_SLEEP,
                   "mode=%s (dark again demotes standby)",
                   clock_mode_name(power_modes_get()));
    }
    g_world.ld6003_connected = true;
    g_world.person_present = false;
    g_world.hr_valid = false;
    g_world.lux = 60.0f;
    run_seconds(140, 0);
    assert_log("ne_absence_no_escape",
               power_modes_get() == CLOCK_MODE_NIGHT_SLEEP,
               "mode=%s after 140 s bright with a CONNECTED radar seeing "
               "nobody (absence != sensor-gone; only exit b applies and "
               "presence is false -> stays asleep)",
               clock_mode_name(power_modes_get()));

    /* restore the world defaults for the scenarios' shared statics */
    g_world.person_present = true;
    g_world.hr_valid = true;
    g_world.ld2450_target = true;
    g_world.ld2450_moving = true;
    g_world.lux = 137.0f;
    printf("EVT RENDER phase=nightescape ticks=%d rendered=%d skipped=%d\n",
           g_render_ticks, g_rendered, g_skipped);
}

/* ---- 8b. DUAL ALARM: one ends, the other keeps audio+LED (P2-3/4) ---
 * Two require_exit alarms one minute apart. The exit proof ends the
 * FIRST while the second still rings: the shared flash+ramp must keep
 * running (the pre-fix executor stopped them unconditionally on any
 * SILENCED/MISSED/SNOOZED). Also pins the P2-3 order: at ring time
 * the LD6003 EN pin is already down while the ramp is audible. */
static void scenario_dualalarm(void)
{
    clock_alarm_t a[2];
    memset(a, 0, sizeof(a));
    snprintf(a[0].id, sizeof(a[0].id),
             "alm:88888888-8888-4888-8888-888888888888");
    a[0].kind = CLOCK_ALARM_WEEKLY;
    a[0].days = 0x7F; a[0].hh = 6; a[0].mm = 10;
    snprintf(a[0].label, sizeof(a[0].label), "First");
    a[0].enabled = true;
    a[0].require_exit = true;
    snprintf(a[1].id, sizeof(a[1].id),
             "alm:99999999-9999-4999-8999-999999999999");
    a[1].kind = CLOCK_ALARM_WEEKLY;
    a[1].days = 0x7F; a[1].hh = 6; a[1].mm = 11;
    snprintf(a[1].label, sizeof(a[1].label), "Second");
    a[1].enabled = true;
    a[1].require_exit = true;
    clock_row_cache_replace(a, 2);

    seed_local(2026, 12, 18, 6, 0, 0);
    apply_world();
    tick_second(0);
    skip_until(2026, 12, 18, 6, 9);
    run_seconds(60, 0);                    /* 06:10 first rings */
    run_seconds(60, 0);                    /* 06:11 second rings */
    assert_log("da_both_ringing",
               g_tap_ring_count == 2 && alarm_is_active(),
               "RINGs=%d, engine active=%d (both ringing)",
               g_tap_ring_count, alarm_is_active());
    assert_log("da_pwr_order_ld6003_down_ramp_up",
               g_pwr.ld6003 == 0 && sim_hw_audio_volume() >= 5,
               "ld6003_en=%d with volume=%d%% (P2-3: the EN pin is down "
               "while the ramp is audible — radar before ramp)",
               g_pwr.ld6003, sim_hw_audio_volume());

    /* exit-proof the FIRST only: the SECOND keeps the shared audio/LED */
    alarm_engine_notify_exit_proof(a[0].id, "2026-12-18");
    tick_second(0);
    audio_drain();
    assert_log("da_first_silenced",
               ev_seen("SILENCED", a[0].id) && alarm_is_active(),
               "first ended (SILENCED), second still ringing");
    assert_log("da_second_audio_kept",
               sim_hw_audio_volume() >= 5,
               "volume=%d%% after the FIRST alarm ended (P2-4: the "
               "shared ramp must keep running for the second ring)",
               sim_hw_audio_volume());
    {
        const uint8_t (*px)[3] = sim_hw_ws2812_pixels();
        int lit = 0;
        for (int i = 0; i < 8; i++) {
            if (px[i][0] > 200 || px[i][1] > 200 || px[i][2] > 200) {
                lit++;
            }
        }
        assert_log("da_second_led_kept", lit > 0,
                   "%d/8 WS2812 pixels lit (flash continues for the "
                   "second ring)", lit);
    }

    /* end the second too: NOW the shared executors stop */
    alarm_engine_notify_exit_proof(a[1].id, "2026-12-18");
    tick_second(0);
    audio_drain();
    assert_log("da_last_end_stops_all",
               !alarm_is_active() && sim_hw_audio_volume() == 0,
               "active=%d volume=%d%% (nothing rings: flash+ramp stop)",
               alarm_is_active(), sim_hw_audio_volume());
    printf("EVT RENDER phase=dualalarm ticks=%d rendered=%d skipped=%d\n",
           g_render_ticks, g_rendered, g_skipped);
}

/* ---- 8. WAKE WORD (S35 INMP441: night on/off) ------------------------ */
static void scenario_wakeword(void)
{
    seed_alarms(0);
    /* train both slots from the synthesized words (3 utterances each).
     * The sim word is 16000 samples (silence+word), completing the
     * 15600-sample record window in ONE feed per utterance. */
    for (int w = 0; w < WW_WORD_COUNT; w++) {
        wake_word_record_begin((ww_word_t)w);
        static int16_t au[16000];
        int n = ww_sim_word_audio((ww_word_t)w, au, 16000);
        for (int u = 0; u < WW_UTTS; u++) {
            wake_word_record_feed(au, n);
        }
        wake_word_record_commit();
    }
    clock_settings_t s;
    clock_settings_load(&s);
    s.wake_word_enabled = true;
    s.wake_word_sensitivity = 60;
    clock_settings_store(&s);

    /* night: 02:00, dark, asleep -> NIGHT_SLEEP */
    seed_local(2026, 12, 18, 2, 0, 0);
    g_world.lux = 2.0f;
    g_world.person_present = false;
    g_world.hr_valid = false;
    g_world.ld2450_target = false;
    apply_world();
    tick_second(0);
    assert_log("ww_night_sleep", power_modes_get() == CLOCK_MODE_NIGHT_SLEEP,
               "mode=%s at 02:00 dark", clock_mode_name(power_modes_get()));

    /* inject ON -> NIGHT_STANDBY, screen on */
    sensor_sim_wake_word_inject(WW_WORD_ON);
    for (int i = 0; i < 60; i++) { tick_second(0); }
    assert_log("ww_on_standby",
               power_modes_get() == CLOCK_MODE_NIGHT_STANDBY && g_pwr.screen == 1,
               "mode=%s screen=%d after 'clock on'",
               clock_mode_name(power_modes_get()), g_pwr.screen);

    /* inject OFF -> NIGHT_SLEEP, screen off */
    sensor_sim_wake_word_inject(WW_WORD_OFF);
    for (int i = 0; i < 60; i++) { tick_second(0); }
    assert_log("ww_off_sleep",
               power_modes_get() == CLOCK_MODE_NIGHT_SLEEP && g_pwr.screen == 0,
               "mode=%s screen=%d after 'clock off'",
               clock_mode_name(power_modes_get()), g_pwr.screen);

    /* day window: words are logged + ignored. Morning reality: the
     * user is present (walked in at day start) — without presence the
     * honest both-radars-absent rule parks the clock in DAY_IDLE, and
     * that dead-radar path is the staticwake scenario's job. */
    skip_until(2026, 12, 18, 9, 0);
    g_world.lux = 300.0f;
    g_world.person_present = true;
    g_world.hr_valid = true;
    g_world.ld2450_target = true;
    g_world.ld2450_moving = true;
    tick_second(0);
    assert_log("ww_day_active", power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s at 09:00", clock_mode_name(power_modes_get()));
    sensor_sim_wake_word_inject(WW_WORD_OFF);
    for (int i = 0; i < 8; i++) { tick_second(0); }
    assert_log("ww_day_ignored",
               power_modes_get() == CLOCK_MODE_ACTIVE && g_pwr.screen == 1,
               "'clock off' by day ignored (mode=%s screen=%d)",
               clock_mode_name(power_modes_get()), g_pwr.screen);

    /* night again: unknown noise (wrong word slot fed raw noise) = no-op */
    seed_local(2026, 12, 18, 23, 30, 0);
    g_world.lux = 2.0f;
    tick_second(0);
    assert_log("ww_night2_sleep", power_modes_get() == CLOCK_MODE_NIGHT_SLEEP,
               "mode=%s at 23:30", clock_mode_name(power_modes_get()));
    {
        /* raw noise ~0.4 s into the mic queue: nothing should match */
        static int16_t nz[6400];
        for (int i = 0; i < 6400; i++) { nz[i] = (int16_t)(3000 * ((i * 7) % 11) / 11 - 1500); }
        /* 6400 is NOT a multiple of INMP441_CHUNK (512): the last chunk
         * starting at 6144 would read nz[6144..6655] — 256 samples past
         * the 6400-element array (ASan global-buffer-overflow, the
         * plain build read OOB garbage silently). Chunk the feed on
         * min(CHUNK, remaining) like every other feed site here. */
        for (int i = 0; i < 6400; i += INMP441_CHUNK) {
            int n = 6400 - i < INMP441_CHUNK ? 6400 - i : INMP441_CHUNK;
            wake_word_feed(nz + i, n);
        }
        for (int i = 0; i < 4; i++) { tick_second(0); }
    }
    assert_log("ww_noise_noop",
               power_modes_get() == CLOCK_MODE_NIGHT_SLEEP && g_pwr.screen == 0,
               "unknown noise: mode=%s screen=%d (no match)",
               clock_mode_name(power_modes_get()), g_pwr.screen);
    printf("EVT RENDER phase=wakeword ticks=%d rendered=%d skipped=%d\n",
           g_render_ticks, g_rendered, g_skipped);
}

/* ================= 7. SENSOR-HISTORY (case 13, S24) ====================
 * The REAL store (main/sensor_history.c, host file backend under
 * $SENSOR_HISTORY_DIR) driven through the SAME sensor-task wiring
 * app_main.c uses, then the REAL graph page (main/ui_history.c)
 * rendered and pixel-verified. World curves are PURE functions of the
 * minute-of-day so counts/values/gaps are exactly predictable.
 */

/* ---- the scripted day (local 2026-12-19, +08) ------------------------ */
/* Person home asleep 00-08 (reading lamp on => stays ACTIVE), leaves at
 * 08:00 (empty room => DAY_IDLE, LD6003 cut, HR gaps), SCD30 offline
 * 10:00-12:59, VEML offline 12:00-13:59 (overlap 12:00-12:59 = ALL five
 * kinds invalid = whole-minute gaps), walk-in 18:00 (HR resumes from
 * 18:01), home all evening, lamp-lit night (no NIGHT_SLEEP: the history
 * page must render under the dark palette for pixel checks). */
static bool day_scd30_ok(uint32_t m) { return !(m >= 600 && m < 780); }
static bool day_veml_ok(uint32_t m)  { return !(m >= 720 && m < 840); }
static bool day_person_home(uint32_t m) { return m < 480 || m >= 1080; }
static float day_co2(uint32_t m)
{
    if (m < 480)  return 650.0f + 0.5f * (float)m;
    if (m < 600)  return 900.0f + 0.5f * (float)(m - 480);
    if (m < 1080) return 610.0f;
    if (m < 1320) return 620.0f + 1.0f * (float)(m - 1080);
    return 1050.0f - 0.5f * (float)(m - 1320);
}
static float day_temp(uint32_t m) { return 21.5f + 0.01f * (float)(m % 100); }
static float day_hum(uint32_t m)  { return 45.0f - 0.01f * (float)(m % 100); }
static float day_lux(uint32_t m)
{
    if (m < 480)  return 20.0f;
    if (m < 600)  return 300.0f + 1.0f * (float)(m - 480);
    if (m < 720)  return 420.0f + 2.0f * (float)(m - 600);
    if (m < 1080) return 700.0f - 0.5f * (float)(m - 840);
    if (m < 1320) return 150.0f;
    return 20.0f;
}
static int day_hr(uint32_t m)
{
    return m < 480 ? 57 + (int)((m / 120) % 4)
                   : 70 + (int)((m / 40) % 3);
}
static void day_script(uint32_t m)
{
    bool home = day_person_home(m);
    bool scd = day_scd30_ok(m);
    bool veml = day_veml_ok(m);
    g_world.person_present = home;
    g_world.hr_valid = home;
    g_world.hr_bpm = (uint8_t)day_hr(m);
    g_world.ld2450_target = home;
    g_world.ld2450_moving = (m == 1080);   /* the 18:00 walk-in edge */
    g_world.scd30_connected = scd;
    g_world.co2_valid = scd;
    g_world.co2 = scd ? day_co2(m) : 0.0f;
    g_world.temp = scd ? day_temp(m) : 0.0f;
    g_world.hum = scd ? day_hum(m) : 0.0f;
    g_world.veml_connected = veml;
    g_world.lux = veml ? day_lux(m) : 0.0f;
}

static void hist_world_sane(void)
{
    /* a plain valid world for the marker pushes (person out, all
     * sensors connected; values set by the caller) */
    g_world.person_present = false;
    g_world.hr_valid = false;
    g_world.ld2450_target = false;
    g_world.ld2450_moving = false;
    g_world.scd30_connected = true;
    g_world.co2_valid = true;
    g_world.veml_connected = true;
    g_world.gps_connected = true;
    g_world.gps_fix = true;
    g_world.gt911_alive = true;
}

static void hist_push_now(float co2, float temp, float hum, float lux)
{
    hist_world_sane();
    g_world.co2 = co2;
    g_world.temp = temp;
    g_world.hum = hum;
    g_world.lux = lux;
    apply_world();
    clock_sensors_t sn;
    clock_sensors_load(&sn);
    sensor_history_push(&sn);
}

static long hist_count_lines(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        return -1;
    }
    long n = 0;
    char buf[256];
    while (fgets(buf, sizeof buf, f)) {
        n++;
    }
    fclose(f);
    return n;
}

/* data rows of one kind in a store CSV: ts,co2,hr,temp,hum,lux — a
 * row records the kind only when it was VALID that minute (empty
 * field = gap), so the backfill source count for kind k is the
 * number of lines whose (k+1)-th comma field is non-empty. */
static long hist_count_kind_rows(const char *path, int kind_col)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        return -1;
    }
    long n = 0;
    char buf[256];
    int first = 1;
    while (fgets(buf, sizeof buf, f)) {
        if (first) {              /* header: ts,co2,hr,temp,hum,lux */
            first = 0;
            continue;
        }
        const char *p = buf;
        int col = 0;
        while (col < kind_col && p) {
            p = strchr(p, ',');
            if (p) p++;
            col++;
        }
        if (p && *p != ',' && *p != '\n' && *p != '\0' && *p != '\r') {
            n++;
        }
    }
    fclose(f);
    return n;
}

static long hist_file_size(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (long)st.st_size : -1;
}

/* query buffers (24 h x 60 + slack) */
#define HQ_MAX 3000
static uint32_t s_qts[HQ_MAX];
static float s_qval[HQ_MAX];

/* ---- history-page pixel helpers ---------------------------------------
 * Plot rect = ui_history.c H_PLOT_* (108..749 x 124..404, custom-draw).
 * The polyline is palette primary #ACB3F2 -> RGB565-replicated
 * (173,178,247); the tolerance catches the AA halo. */
#define HP_X1 108
#define HP_Y1 124
#define HP_X2 749
#define HP_Y2 404

static int hist_px(int x0, int x1, int y0, int y1)
{
    int n = 0;
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            const uint8_t *p = &s_fb[((size_t)y * HW_W + x) * 3];
            if (abs((int)p[0] - 173) <= 22 && abs((int)p[1] - 178) <= 22 &&
                abs((int)p[2] - 247) <= 26) {
                n++;
            }
        }
    }
    return n;
}

static int hist_plot_px(int x0, int x1)
{
    return hist_px(x0, x1, HP_Y1, HP_Y2);
}

static void hist_show_page(void)
{
    /* the page is built ONCE at boot (ui_history_init is not
     * idempotent — a second call would orphan the first screen) */
    display_lock();
    ui_history_show();
    display_unlock();
    pump(500);
}

static void hist_select(int kind, int hours)
{
    display_lock();
    ui_history_select(kind, hours);
    display_unlock();
    pump(300);
}

/* count of gaps (ts deltas > 1) in a query result, and max delta */
static void hist_gap_scan(const char *what, size_t n,
                          int *gaps, uint32_t *maxd)
{
    *gaps = 0;
    *maxd = 0;
    for (size_t i = 1; i < n; i++) {
        uint32_t d = s_qts[i] - s_qts[i - 1];
        if (d > *maxd) {
            *maxd = d;
        }
        if (d > 1) {
            (*gaps)++;
        }
    }
    (void)what;
}

/* ---- 13a. the 24 h day ---------------------------------------------- */

static uint32_t s_day_base;    /* minute ts of 2026-12-19 00:00 local */

static void scenario_historyday(void)
{
    char dir[300], ro[300], p[512];
    snprintf(dir, sizeof(dir), "%s/hist_day", g_out);
    mkdir(dir, 0777);
    snprintf(ro, sizeof(ro), "%s/hist_ro", g_out);
    mkdir(ro, 0777);
    chmod(ro, 0500);                       /* the write-failure backend */

    seed_alarms(0);
    seed_local(2026, 12, 19, 0, 0, 0);     /* Friday midnight, +08 */
    s_day_base = (uint32_t)(clock_time_epoch() / 60);
    day_script(0);
    setenv("SENSOR_HISTORY_DIR", dir, 1);

    /* boot order (app_main): storage init BEFORE the sensor task
     * pushes; clock is already valid here */
    esp_err_t e = sensor_history_storage_init();
    assert_log("hst_a_init", e == ESP_OK && sensor_history_storage_ok() &&
               strstr(sensor_history_storage_desc(), "host file store") != NULL,
               "init rc=%d ok=%d desc='%s'", e,
               sensor_history_storage_ok(), sensor_history_storage_desc());
    assert_log("hst_a_empty_boot",
               sensor_history_query(SENSOR_HIST_CO2, 48, NULL, NULL, 0) == 0,
               "rings empty at boot");

    /* ---- the day: 86399 ticks = 00:00:01 .. 23:59:59 ---------------- */
    g_hist_on = true;
    int face_shot = 0;
    for (uint32_t i = 1; i <= 86399;) {
        /* tick #i lands at T0+i s; when i%60==0 that is the HH:MM:00
         * BOUNDARY tick — the store's per-minute decimation takes the
         * FIRST valid push of a minute (sensor_history.c:279 "minute
         * already recorded"), so the world must already describe the
         * minute the tick LANDS in (i/60). The session-24 blind
         * version used (i-1)/60: every boundary tick pushed the
         * previous minute's world, so slot m recorded script(m-1) and
         * every day_* value/count/gap assert failed (1259/1261
         * mismatches, n off by one, gaps off by one). */
        uint32_t m = i / 60;
        if (i % 60 == 0 || i == 1) {
            day_script(m);
        }
        if (m == 1170 && !face_shot) {
            /* 19:30: five rendered seconds for a face+wallpaper shot,
             * then finish the minute cheap */
            face_shot = 1;
            for (int k = 0; k < 5 && i <= 86399; k++, i++) {
                tick_second(1);
            }
            capture("hst_face");
            while (i <= 86399 && i / 60 == 1170) {
                tick_second(0);
                i++;
            }
            continue;
        }
        if (m % 120 == 0 && i % 60 == 0) {
            printf("EVT HISTDAY hour=%u mode=%s\n", m / 60,
                   clock_mode_name(power_modes_get()));
        }
        tick_second(0);
        i++;
    }
    g_hist_on = false;

    assert_log("hst_a_active_end", power_modes_get() == CLOCK_MODE_ACTIVE,
               "mode=%s at 23:59:59 (lamp-lit night: no NIGHT_SLEEP, the "
               "history page renders under the dark palette)",
               clock_mode_name(power_modes_get()));

    /* ---- store verification: counts ---------------------------------- */
    size_t exp_co2 = 0, exp_lux = 0, exp_hr = 0;
    for (uint32_t m = 0; m < 1440; m++) {
        if (day_scd30_ok(m)) exp_co2++;
        if (day_veml_ok(m)) exp_lux++;
        if (m < 480 || m >= 1081) exp_hr++;
    }
    size_t n;
    n = sensor_history_query(SENSOR_HIST_CO2, 24, s_qts, s_qval, HQ_MAX);
    assert_log("hst_a_co2_count", n == exp_co2,
               "CO2 24h n=%zu want %zu (180 SCD30-offline minutes are "
               "gaps, never zero rows)", n, exp_co2);
    n = sensor_history_query(SENSOR_HIST_TEMP, 24, s_qts, s_qval, HQ_MAX);
    assert_log("hst_a_temp_count", n == exp_co2, "TEMP n=%zu want %zu",
               n, exp_co2);
    n = sensor_history_query(SENSOR_HIST_HUM, 24, s_qts, s_qval, HQ_MAX);
    assert_log("hst_a_hum_count", n == exp_co2, "HUM n=%zu want %zu",
               n, exp_co2);
    n = sensor_history_query(SENSOR_HIST_LUX, 24, s_qts, s_qval, HQ_MAX);
    assert_log("hst_a_lux_count", n == exp_lux,
               "LUX n=%zu want %zu (120 VEML-offline minutes)", n, exp_lux);
    n = sensor_history_query(SENSOR_HIST_HR, 24, s_qts, s_qval, HQ_MAX);
    assert_log("hst_a_hr_count", n == exp_hr,
               "HR n=%zu want %zu (person out 08:00-18:00 + the 18:00 "
               "re-power lag minute + radar-cut night hours: 480 + 359)",
               n, exp_hr);

    /* ---- store verification: exact values + gap structure ------------ */
    n = sensor_history_query(SENSOR_HIST_CO2, 24, s_qts, s_qval, HQ_MAX);
    {
        size_t j = 0;
        int bad = 0;
        for (uint32_t m = 0; m < 1440 && j < n; m++) {
            if (!day_scd30_ok(m)) continue;
            if (s_qts[j] != s_day_base + m ||
                s_qval[j] != day_co2(m)) bad++;
            j++;
        }
        int gaps;
        uint32_t maxd;
        hist_gap_scan("co2", n, &gaps, &maxd);
        assert_log("hst_a_co2_values", bad == 0 && j == n,
                   "%zu samples, %d mismatches (oldest-first, exact "
                   "scripted values, ts strictly ascending)", n, bad);
        assert_log("hst_a_co2_gap", gaps == 1 && maxd == 181,
                   "gaps=%d max delta=%u min (the 10:00-12:59 offline "
                   "window: 09:59 -> 13:00 = one 181-minute break)",
                   gaps, maxd);
    }
    {
        sensor_history_query(SENSOR_HIST_TEMP, 24, s_qts, s_qval, HQ_MAX);
        size_t bad = 0;
        for (size_t j = 0; j < exp_co2; j++) {
            uint32_t m = s_qts[j] - s_day_base;
            if (s_qval[j] != day_temp(m)) bad++;
        }
        assert_log("hst_a_temp_values", bad == 0, "%zu bad", bad);
        sensor_history_query(SENSOR_HIST_HUM, 24, s_qts, s_qval, HQ_MAX);
        bad = 0;
        for (size_t j = 0; j < exp_co2; j++) {
            uint32_t m = s_qts[j] - s_day_base;
            if (s_qval[j] != day_hum(m)) bad++;
        }
        assert_log("hst_a_hum_values", bad == 0, "%zu bad", bad);
        sensor_history_query(SENSOR_HIST_LUX, 24, s_qts, s_qval, HQ_MAX);
        bad = 0;
        for (size_t j = 0; j < exp_lux; j++) {
            uint32_t m = s_qts[j] - s_day_base;
            if (s_qval[j] != day_lux(m)) bad++;
        }
        int gaps;
        uint32_t maxd;
        hist_gap_scan("lux", exp_lux, &gaps, &maxd);
        assert_log("hst_a_lux_values_gap", bad == 0 && gaps == 1 &&
                   maxd == 121,
                   "%zu samples %zu bad; gaps=%d max delta=%u "
                   "(12:00-13:59 VEML offline)", exp_lux, bad, gaps, maxd);
        sensor_history_query(SENSOR_HIST_HR, 24, s_qts, s_qval, HQ_MAX);
        bad = 0;
        for (size_t j = 0; j < exp_hr; j++) {
            uint32_t m = s_qts[j] - s_day_base;
            if (s_qval[j] != (float)day_hr(m)) bad++;
        }
        hist_gap_scan("hr", exp_hr, &gaps, &maxd);
        assert_log("hst_a_hr_values_gap", bad == 0 && gaps == 1 &&
                   maxd == 602,
                   "%zu samples %zu bad; gaps=%d max delta=%u "
                   "(out-of-house hours 07:59 -> 18:01)", exp_hr, bad,
                   gaps, maxd);
    }
    /* all-invalid minutes 12:00-12:59: no row for ANY kind */
    {
        int any = 0;
        static const sensor_hist_kind_t ks[5] = {
            SENSOR_HIST_CO2, SENSOR_HIST_HR, SENSOR_HIST_TEMP,
            SENSOR_HIST_HUM, SENSOR_HIST_LUX
        };
        for (int k = 0; k < 5; k++) {
            size_t nn = sensor_history_query(ks[k], 24, s_qts, s_qval,
                                             HQ_MAX);
            for (size_t j = 0; j < nn; j++) {
                uint32_t m = s_qts[j] - s_day_base;
                if (m >= 720 && m <= 779) any++;
            }
        }
        assert_log("hst_a_allinvalid_gaps", any == 0,
                   "samples inside the 12:00-12:59 all-sensors-invalid "
                   "window: %d (no zero-line lies — those minutes are "
                   "simply absent)", any);
    }
    /* ---- the CSV on disk --------------------------------------------- */
    snprintf(p, sizeof(p), "%s/2026-12-19.csv", dir);
    long lines = hist_count_lines(p);
    assert_log("hst_a_csv", lines >= 1376 && lines <= 1381,
               "%s: %ld lines (header + 1380 minute rows minus the "
               "<=5-line unflushed commit tail)", p, lines);
    snprintf(p, sizeof(p), "%s/2026-12-18.csv", dir);
    assert_log("hst_a_csv_single_day", hist_file_size(p) < 0,
               "no 2026-12-18.csv (the local-day file naming)");

    /* ---- UI: the history page ---------------------------------------- */
    hist_show_page();
    capture("hst_00_co2_24h");
    {
        int line = hist_plot_px(HP_X1, HP_X2);
        int gap = hist_plot_px(382, 450);
        int left = hist_plot_px(130, 372);
        int right = hist_plot_px(460, 745);
        int out = hist_px(96, 105, HP_Y1, HP_Y2) +
                  hist_px(752, 760, HP_Y1, HP_Y2) +
                  hist_px(HP_X1, HP_X2, 112, 121) +
                  hist_px(HP_X1, HP_X2, 407, 416);
        assert_log("hst_u_co2_line", line > 400,
                   "polyline ink %d px inside the plot rect", line);
        assert_log("hst_u_co2_inside", out == 0,
                   "primary px in the 4 bands OUTSIDE the plot rect: %d "
                   "(the polyline never leaves the plot)", out);
        assert_log("hst_u_co2_gap", gap == 0 && left > 100 && right > 100,
                   "gap band 382-450: %d px (offline window 10:00-13:00); "
                   "left %d / right %d px (the polyline visibly BREAKS)",
                   gap, left, right);
        char exp_lo[24], exp_hi[24], exp_now[24];
        snprintf(exp_lo, sizeof(exp_lo), "Min %.0fppm", 610.0);
        /* day_co2 max = 1050 at m=1320 (the evening ramp peaks at
         * 620+1*(1319-1080)=859, then the 1050-0.5*(m-1320) tail
         * starts AT its max). The session-24 blind value 1059 was
         * never executed; the measured UI readout says Max 1050ppm. */
        snprintf(exp_hi, sizeof(exp_hi), "Max %.0fppm", 1050.0);
        snprintf(exp_now, sizeof(exp_now), "Now %.0fppm",
                 (double)day_co2(1439));
        const char *ro_txt = chip_text("Now ");
        assert_log("hst_u_co2_readout",
                   ro_txt && strstr(ro_txt, exp_lo) &&
                   strstr(ro_txt, exp_hi) && strstr(ro_txt, exp_now),
                   "readout '%s' (want %s / %s / %s)",
                   ro_txt ? ro_txt : "(null)", exp_now, exp_lo, exp_hi);
    }
    hist_select(4, 24);
    capture("hst_01_lux_gap");
    {
        int gap = hist_plot_px(435, 476);
        int left = hist_plot_px(200, 424);
        int right = hist_plot_px(490, 745);
        assert_log("hst_u_lux_gap", gap == 0 && left > 100 && right > 100,
                   "LUX gap band 435-476: %d px; day-left %d / evening %d",
                   gap, left, right);
        const char *ro_txt = chip_text("Now ");
        assert_log("hst_u_lux_readout",
                   ro_txt && strstr(ro_txt, "Min 20lx") &&
                   strstr(ro_txt, "Max 700lx"),
                   "readout '%s' (night lamps 20 lx .. daylight 700 lx)",
                   ro_txt ? ro_txt : "(null)");
    }
    hist_select(1, 48);
    capture("hst_02_hr_48h");
    {
        int c1 = hist_plot_px(434, 531);
        int c2 = hist_plot_px(672, 747);
        int left = hist_plot_px(130, 424);
        int mid = hist_plot_px(540, 664);
        int right = hist_plot_px(752, 760);
        assert_log("hst_u_hr48_clusters",
                   c1 > 20 && c2 > 20 && left == 0 && mid == 0 &&
                   right == 0,
                   "night cluster %d px, evening cluster %d px; empty: "
                   "left %d, out-hours mid %d, right %d (48 h window, "
                   "24 h of data: graph scales, no garbage)",
                   c1, c2, left, mid, right);
        const char *ro_txt = chip_text("Now ");
        assert_log("hst_u_hr48_readout",
                   ro_txt && strstr(ro_txt, "Min 57bpm") &&
                   strstr(ro_txt, "Max 72bpm") &&
                   strstr(ro_txt, "Now 72bpm"),
                   "readout '%s'", ro_txt ? ro_txt : "(null)");
    }
    /* the CLOCK AS A WHOLE: back to the face, then the settings page */
    display_lock();
    ui_clock_face_show();
    display_unlock();
    pump(300);
    display_lock();
    ui_settings_show();
    display_unlock();
    pump(300);
    capture("hst_03_settings");

    /* ---- (b) clock-step-back: pushes never rewind history ------------ */
    size_t n_before = sensor_history_query(SENSOR_HIST_CO2, 48, NULL,
                                           NULL, 0);
    clock_time_set_epoch((time_t)(s_day_base + 1200) * 60, 0);  /* 20:00 */
    hist_push_now(999.9f, 21.0f, 40.0f, 20.0f);
    clock_time_set_epoch((time_t)(s_day_base + 1439) * 60, 0);  /* 23:59 */
    hist_push_now(888.8f, 21.0f, 40.0f, 20.0f);
    {
        size_t n_after = sensor_history_query(SENSOR_HIST_CO2, 48, s_qts,
                                              s_qval, HQ_MAX);
        int marker = 0, val1200 = -1;
        for (size_t j = 0; j < n_after; j++) {
            if (s_qval[j] == 999.9f || s_qval[j] == 888.8f) marker++;
            if (s_qts[j] == s_day_base + 1200) val1200 = (s_qval[j] == 740.0f);
        }
        assert_log("hst_b_no_rewind",
                   n_after == n_before && marker == 0 && val1200 == 1,
                   "count %zu -> %zu, back-push markers present: %d, "
                   "20:00 sample still the original 740.0 ppm: %d "
                   "(older-ts pushes dropped, same-minute pushes ignored "
                   "— history never rewinds)",
                   n_before, n_after, marker, val1200);
    }
    clock_time_set_epoch((time_t)(s_day_base + 1440) * 60 + 30, 0);
    hist_push_now(500.0f, 21.0f, 40.0f, 20.0f);
    {
        size_t n_after = sensor_history_query(SENSOR_HIST_CO2, 48, s_qts,
                                              s_qval, HQ_MAX);
        assert_log("hst_b_forward_records",
                   n_after == n_before + 1 &&
                   s_qts[n_after - 1] == s_day_base + 1440 &&
                   s_qval[n_after - 1] == 500.0f,
                   "after the clock returns forward: n=%zu, last ts=%u "
                   "val=%.1f", n_after, s_qts[n_after - 1],
                   s_qval[n_after - 1]);
    }

    /* ---- (c) storage-full/write-failure: RAM window only ------------- */
    setenv("SENSOR_HISTORY_DIR", ro, 1);
    seed_local(2026, 12, 21, 9, 0, 0);       /* a fresh day: file closed */
    esp_err_t e2 = sensor_history_storage_init();
    assert_log("hst_c_ro_init", e2 == ESP_OK,
               "re-init on the read-only dir rc=%d (the dir exists; the "
               "failure comes at the first WRITE)", e2);
    uint32_t day3 = (uint32_t)(clock_time_epoch() / 60);
    for (int k = 0; k < 5; k++) {
        clock_time_set_epoch((time_t)(day3 + (uint32_t)k) * 60 + 30, 0);
        hist_push_now(700.0f + k, 21.0f, 40.0f, 150.0f);
    }
    {
        bool ok = sensor_history_storage_ok();
        const char *d = sensor_history_storage_desc();
        size_t n48 = sensor_history_query(SENSOR_HIST_CO2, 48, s_qts,
                                          s_qval, HQ_MAX);
        /* expected: the 48 h query window slides with the CURRENT clock
         * minute — the 5 RAM pushes ran at day3..day3+4, so the cutoff
         * is (day3+4)-2880, not day3-2880 (the session-24 blind
         * formula forgot the slide and overshot by 4 rows). Plus the
         * day-2 marker row (the hst_b_forward 500.0 push at
         * base+1440, still inside 48 h) and the 5 RAM-window minutes.
         */
        uint64_t cutoff = (uint64_t)day3 + 4u - 2880u;
        size_t want = 1 + 5;
        for (uint32_t m = 0; m < 1440; m++) {
            if (day_scd30_ok(m) && s_day_base + m > cutoff) want++;
        }
        assert_log("hst_c_degraded",
                   !ok && strstr(d, "in-RAM window only") != NULL &&
                   n48 == want,
                   "storage_ok=%d desc='%s'; 48h query n=%zu want %zu "
                   "(the ring kept recording after the write failure)",
                   ok, d, n48, want);
        display_lock();
        ui_history_show();          /* back to the history screen */
        display_unlock();
        hist_select(0, 48);
        const char *ro_txt = chip_text("Now ");
        int line = hist_plot_px(HP_X1, HP_X2);
        assert_log("hst_c_ui_honest",
                   ro_txt && strstr(ro_txt, "RAM window only (no SD)") &&
                   line > 300,
                   "readout '%s'; polyline %d px (the graph survives on "
                   "the RAM window and the page says so)",
                   ro_txt ? ro_txt : "(null)", line);
        capture("hst_05_nostorage");
    }
}

/* ---- 13b. reboot warm start ------------------------------------------ */

static void scenario_historywarm(void)
{
    char dir[300], p[512];
    snprintf(dir, sizeof(dir), "%s/hist_day", g_out);
    setenv("SENSOR_HISTORY_DIR", dir, 1);

    /* cold boot: the clock is UNSET (epoch 0, pre-GPS-fix) — the boot
     * backfill must DEFER instead of naming 1970 files (the D3 fix) */
    esp_err_t e = sensor_history_storage_init();
    assert_log("hst_w_deferred",
               e == ESP_OK && sensor_history_storage_ok() &&
               sensor_history_query(SENSOR_HIST_CO2, 48, NULL, NULL, 0) == 0,
               "init at epoch 0 rc=%d ok=%d, rings=%d (backfill deferred)",
               e, sensor_history_storage_ok(),
               (int)sensor_history_query(SENSOR_HIST_CO2, 48, NULL, NULL, 0));
    snprintf(p, sizeof(p), "%s/1970-01-01.csv", dir);
    int no1970 = hist_file_size(p) < 0;
    {
        DIR *d = opendir(dir);
        struct dirent *de;
        while (d && (de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "1970", 4) == 0) {
                no1970 = 0;
            }
        }
        if (d) closedir(d);
    }
    assert_log("hst_w_no_1970_files", no1970,
               "no 1970-*.csv in the store dir (the epoch guard)");

    /* the reboot: 61 s after the day's last sample */
    seed_local(2026, 12, 20, 0, 1, 0);
    s_day_base = (uint32_t)(clock_time_epoch() / 60) - 1441u;
    uint32_t now_min = (uint32_t)(clock_time_epoch() / 60);
    hist_push_now(510.0f, 21.0f, 40.0f, 25.0f);   /* triggers backfill */

    /* the day's committed CO2 rows re-read from the CSV files (count
     * the CO2-nonempty fields, not the file lines: a line exists for
     * any-valid minutes, but the CO2 query returns only CO2-valid
     * minutes — the session-24 blind version compared 1380 file rows
     * against 1260 samples) */
    snprintf(p, sizeof(p), "%s/2026-12-19.csv", dir);
    long committed = hist_count_kind_rows(p, 1);   /* col 1 = co2 */
    snprintf(p, sizeof(p), "%s/2026-12-20.csv", dir);
    long committed2 = hist_count_kind_rows(p, 1);
    size_t n = sensor_history_query(SENSOR_HIST_CO2, 25, s_qts, s_qval,
                                    HQ_MAX);
    assert_log("hst_w_backfill_count",
               n == (size_t)committed + (size_t)committed2 + 1,
               "warm CO2 n=%zu = %ld day-1 rows + %ld day-2 rows + 1 "
               "new push (rings restored before any UI visit)", n,
               committed, committed2);
    assert_log("hst_w_first_last",
               n > 0 && s_qts[0] == s_day_base &&
               s_qts[n - 1] == now_min,
               "oldest ts=%u (00:00), newest ts=%u (the reboot minute)",
               s_qts[0], s_qts[n - 1]);

    /* CSV text round-trip: every value survived the %.1f file format */
    {
        int bad = 0;
        for (size_t j = 0; j < n; j++) {
            uint32_t m = s_qts[j] - s_day_base;
            char want[16], got[16];
            float v = m < 1440 ? day_co2(m) :
                      m == 1440 ? 500.0f : 510.0f;
            snprintf(want, sizeof(want), "%.1f", (double)v);
            snprintf(got, sizeof(got), "%.1f", (double)s_qval[j]);
            if (strcmp(want, got) != 0 || m >= 1442) bad++;
        }
        int gaps;
        uint32_t maxd;
        hist_gap_scan("warm", n, &gaps, &maxd);
        assert_log("hst_w_roundtrip", bad == 0,
                   "%zu rows re-read from CSV text, %d value mismatches",
                   n, bad);
        assert_log("hst_w_gap_preserved", gaps == 1 && maxd == 181,
                   "the 10:00-12:59 offline gap survived the CSV "
                   "round-trip: gaps=%d max delta=%u", gaps, maxd);
    }
    {
        size_t nhr = sensor_history_query(SENSOR_HIST_HR, 25, NULL, NULL, 0);
        size_t nlx = sensor_history_query(SENSOR_HIST_LUX, 25, NULL, NULL, 0);
        size_t ntp = sensor_history_query(SENSOR_HIST_TEMP, 25, NULL, NULL, 0);
        assert_log("hst_w_backfill_kinds",
                   nhr == 839 && nlx == 1322 && ntp == 1262,
                   "HR %zu (want 839), LUX %zu (want 1322), TEMP %zu "
                   "(want 1262)", nhr, nlx, ntp);
    }

    /* the graph is immediately useful after the reboot */
    hist_show_page();
    capture("hst_20_warm_co2");
    {
        int line = hist_plot_px(HP_X1, HP_X2);
        int gap = hist_plot_px(382, 450);
        const char *ro_txt = chip_text("Now ");
        /* window = trailing 25 h at the reboot minute (base+1441):
         * min = the day-2 500.0 ppm marker push, max = day_co2(1320)
         * = 1050 (the evening tail starts AT its max), now = 510 (the
         * reboot push). The session-24 blind values Min 610 / Max
         * 1059 forgot the marker and repeated the 1059 slip. */
        assert_log("hst_w_ui",
                   line > 400 && gap == 0 && ro_txt &&
                   strstr(ro_txt, "Min 500ppm") &&
                   strstr(ro_txt, "Max 1050ppm") &&
                   strstr(ro_txt, "Now 510ppm"),
                   "polyline %d px, gap band %d px, readout '%s'",
                   line, gap, ro_txt ? ro_txt : "(null)");
    }
}

/* ---- 13c. sparse window + all-invalid gaps --------------------------- */

static void scenario_historysparse(void)
{
    char dir[300];
    snprintf(dir, sizeof(dir), "%s/hist_sparse", g_out);
    mkdir(dir, 0777);
    setenv("SENSOR_HISTORY_DIR", dir, 1);
    seed_local(2026, 12, 21, 8, 0, 0);
    uint32_t base = (uint32_t)(clock_time_epoch() / 60);
    esp_err_t e = sensor_history_storage_init();
    assert_log("hst_s_init", e == ESP_OK && sensor_history_storage_ok(),
               "init rc=%d", e);

    /* 6 h of data (08:00..13:59) with a 90-minute all-sensors-invalid
     * stretch 10:00..11:29 inside */
    for (uint32_t m = 0; m < 360; m++) {
        clock_time_set_epoch((time_t)(base + m) * 60 + 30, 0);
        if (m >= 120 && m < 210) {
            /* EVERY sensor disconnected: no valid kind at all */
            hist_world_sane();
            g_world.scd30_connected = false;
            g_world.co2_valid = false;
            g_world.veml_connected = false;
            g_world.ld6003_connected = false;
            g_world.ld2450_connected = false;
            apply_world();
        } else {
            hist_world_sane();
            g_world.person_present = true;
            g_world.hr_valid = true;
            g_world.hr_bpm = (uint8_t)(60 + (m / 90) % 5);
            g_world.co2 = 640.0f + 0.5f * (float)m;
            g_world.temp = 21.5f + 0.01f * (float)(m % 100);
            g_world.hum = 45.0f - 0.01f * (float)(m % 100);
            g_world.lux = 300.0f + 0.5f * (float)m;
            apply_world();
        }
        clock_sensors_t sn;
        clock_sensors_load(&sn);
        sensor_history_push(&sn);
    }
    size_t n = sensor_history_query(SENSOR_HIST_CO2, 48, s_qts, s_qval,
                                    HQ_MAX);
    {
        size_t bad = 0, inval = 0;
        for (size_t j = 0; j < n; j++) {
            uint32_t m = s_qts[j] - base;
            if (m >= 120 && m < 210) inval++;
            if (s_qval[j] != 640.0f + 0.5f * (float)m) bad++;
        }
        int gaps;
        uint32_t maxd;
        hist_gap_scan("sparse", n, &gaps, &maxd);
        assert_log("hst_s_count_values",
                   n == 270 && bad == 0 && inval == 0,
                   "48h window with 6 h of data: n=%zu (want 270 = 360 "
                   "minutes - 90 all-invalid), %d value mismatches, %d "
                   "samples inside the invalid window", n, bad,
                   (int)inval);
        /* valid CO2 minutes end at 09:59 (m=119) and resume 11:30
         * (m=210): 210-119 = 91 min. (The assert originally said 92 —
         * written blind in session 24: the suite segfaulted pre-main
         * before this line ever executed; the measured day and the
         * assert's own "09:59 -> 11:30" text both give 91.) */
        assert_log("hst_s_gap", gaps == 1 && maxd == 91,
                   "gaps=%d max delta=%u (09:59 -> 11:30)", gaps, maxd);
    }

    /* 24 h view: the data occupies only the right quarter */
    hist_show_page();
    capture("hst_30_sparse_24h");
    {
        int left = hist_plot_px(130, 580);
        int data = hist_plot_px(595, 745);
        int gap = hist_plot_px(650, 677);
        const char *ro_txt = chip_text("Now ");
        char exp_lo[24], exp_hi[24], exp_now[24];
        snprintf(exp_lo, sizeof(exp_lo), "Min %.0fppm", 640.0);
        snprintf(exp_hi, sizeof(exp_hi), "Max %.0fppm",
                 (double)(640.0f + 0.5f * 359.0f));
        snprintf(exp_now, sizeof(exp_now), "Now %.0fppm",
                 (double)(640.0f + 0.5f * 359.0f));
        assert_log("hst_s_24h",
                   left == 0 && data > 50 && gap == 0,
                   "left 82%% of the plot: %d px (empty), data band: %d "
                   "px, gap band: %d px", left, data, gap);
        assert_log("hst_s_24h_readout",
                   ro_txt && strstr(ro_txt, exp_lo) &&
                   strstr(ro_txt, exp_hi) && strstr(ro_txt, exp_now),
                   "readout '%s' (want %s / %s / %s)",
                   ro_txt ? ro_txt : "(null)", exp_now, exp_lo, exp_hi);
    }
    /* 48 h view: 6 h of data = the right eighth only */
    hist_select(0, 48);
    capture("hst_31_sparse_48h");
    {
        int left = hist_plot_px(130, 664);
        int data = hist_plot_px(672, 746);
        int gap = hist_plot_px(701, 712);
        int lseg = hist_plot_px(674, 694);
        int rseg = hist_plot_px(718, 746);
        assert_log("hst_s_48h",
                   left == 0 && data > 30 && gap == 0 && lseg > 3 &&
                   rseg > 3,
                   "48 h window, 6 h of data: left %d px (empty), data "
                   "%d px, all-invalid gap %d px (segments %d / %d)",
                   left, data, gap, lseg, rseg);
    }
}


int main(int argc, char **argv)
{
    const char *scn = argc > 1 ? argv[1] : "timeline";
    g_out = argc > 2 ? argv[2] : "/tmp/stress20/run";
    mkdir(g_out, 0755);    /* captures write PPMs there */
    /* Pin the C library to UTC: the product computes local wall time as
     * epoch + tz_offset and then localtime_r's it — on the ESP32 target
     * TZ is never set, so localtime_r is UTC and the sum is local. A
     * host glibc honors $TZ (e.g. Asia/Hong_Kong = UTC+8), which would
     * double-shift every night/day boundary and alarm date and fail
     * 8/11 scenarios. UTC here reproduces the target environment
     * deterministically regardless of the host's zone. */
    setenv("TZ", "UTC", 1);
    tzset();
    signal(SIGSEGV, crash_dump_pool);
    signal(SIGABRT, crash_dump_pool);
    seed_wall0();

    printf("EVT SCENARIO name=%s out=%s\n", scn, g_out);
    boot_face();

    if (strcmp(scn, "timeline") == 0) {
        scenario_timeline();
    } else if (strcmp(scn, "ramp") == 0) {
        scenario_ramp();
    } else if (strcmp(scn, "dropouts") == 0) {
        scenario_dropouts();
    } else if (strcmp(scn, "longrun") == 0) {
        scenario_longrun();
    } else if (strcmp(scn, "staticwake") == 0) {
        scenario_staticwake();
    } else if (strcmp(scn, "nightalarm") == 0) {
        scenario_nightalarm();
    } else if (strcmp(scn, "alarmswitch") == 0) {
        scenario_alarmswitch();
    } else if (strcmp(scn, "historyday") == 0) {
        scenario_historyday();
    } else if (strcmp(scn, "historywarm") == 0) {
        scenario_historywarm();
    } else if (strcmp(scn, "historysparse") == 0) {
        scenario_historysparse();
    } else if (strcmp(scn, "wakeword") == 0) {
        scenario_wakeword();
    } else if (strcmp(scn, "nightescape") == 0) {
        scenario_nightescape();
    } else if (strcmp(scn, "dualalarm") == 0) {
        scenario_dualalarm();
    } else {
        fprintf(stderr, "unknown scenario %s\n", scn);
        return 2;
    }

    printf("EVT SUMMARY asserts=%d failed=%d transitions=%d\n",
           g_asserts, g_asserts_fail, g_transitions);
    printf("%s: %d failed assertion(s) of %d\n",
           g_asserts_fail ? "FAILURES" : "ALL PASS", g_asserts_fail, g_asserts);
    return g_asserts_fail ? 1 : 0;
}
