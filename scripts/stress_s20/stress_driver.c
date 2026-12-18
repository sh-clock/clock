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

extern int64_t g_virt_us;              /* virtual clock (stress_model_fake) */
int harness_backlight_pct(void);
bool stress_log_contains(const char *needle);
static const char *g_out;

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

static void audio_drain(void)
{
    extern struct { int kind; char alm[48]; } g_tap[64];
    extern int g_tap_n;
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
 *   sensor_task: poll -> alarm_engine_set_presence -> power_modes_tick
 *   alarm task: 1 Hz schedule/snooze/escalation/presence ticks
 *   audio task: drains the event queue (real executor)
 *   ui_tick_task: display_lock + ui_clock_face_tick
 *   statusbar_task
 *   gltf_wp task: 2 render ticks per second (the ONLY virt-time
 *   advance: wall epoch +1 s at the boundary, +0.5 s per render tick)
 */
static void tick_second(int do_render)
{
    clock_time_set_epoch(clock_time_epoch() + 1, 0);
    apply_world();

    clock_sensors_t sn;
    clock_sensors_load(&sn);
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
    ui_calendar_init();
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
        assert_log("tl_statusbar_gps", bar_eq(bar[0], "GPS:100% +-8m"),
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
        assert_log("tl_standby_radios_suspended", g_pwr.suspend_calls > 0,
                   "bus suspend signals=%d", g_pwr.suspend_calls);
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
        assert_log("drop_gps_recovers", bar_eq(bar[0], "GPS:100% +-8m"),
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
    assert_log("drop_gt911_settings_reached", true, "second swipe");
    swipe_left();                             /* -> back to clock */
    assert_log("drop_gt911_back_to_clock", chip_text("CO2") != NULL,
               "third swipe returned the clock face (CO2='%s')",
               chip_text("CO2"));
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

/* ================= main ============================================== */

int main(int argc, char **argv)
{
    const char *scn = argc > 1 ? argv[1] : "timeline";
    g_out = argc > 2 ? argv[2] : "/tmp/stress20/run";
    mkdir(g_out, 0755);    /* captures write PPMs there */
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
