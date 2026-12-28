/*
 * ui_visual_harness.c — host-side visual audit harness: runs the REAL
 * ui_clock_face.c / ui_theme.c / ui_calendar.c / ui_settings.c /
 * status_display.c / status_font.c code against real LVGL (from the
 * managed component), renders at the LOGICAL landscape canvas 800x480,
 * and writes PPM snapshots for pixel peeping.
 *
 * Usage: ./ui_visual_harness <out_prefix> [WxH] [faults]
 *
 *   argv[2] (optional) "WxH": logical canvas size. Default 800x480 (the
 *     P4 DSI landscape panel). "480x320" = the S3 tester's ILI9488
 *     ROTATION_90 logical canvas — audit 2b: the layout was previously
 *     only ever verified at 800x480 while the s3hw panel runs 480x320.
 *     Static buffers are sized for the 800x480 maximum; smaller
 *     canvases render into the same pools. EVERY snapshot page is
 *     layout-gated: each VISIBLE root object of the active screen must
 *     lie fully inside the canvas (s3hw geometry gate).
 *
 *   argv[3] (optional) "faults": run ONLY the sensor-fault scenario
 *     (audit 2c). The REAL main/sensors_sim.c poll path with injected
 *     SCD30 DISCONNECTED + LD6003 TIMEOUT + GPS DISCONNECTED faults:
 *     baseline happy-path poll, honest-snapshot asserts (watchdog
 *     windows, no fabricated data), the clock-face chips falling back
 *     to "----", the statusbar GPS line -> "GPS:---- (disconn)", and a
 *     faults-cleared recovery poll. Renders snap_faults_* PPMs. Run it
 *     into its OWN directory: the golden gate fails on extra pages in
 *     build/render/ (see Makefile render-faults).
 *
 * Writes: <prefix>_active.ppm, <prefix>_night.ppm, <prefix>_calendar.ppm,
 *         <prefix>_settings.ppm (top of the list: SCHEDULE + DISPLAY),
 *         <prefix>_settings_p2/p3/...ppm (each scrolled settings page:
 *         every section reachable by vertical scroll),
 *         <prefix>_settings_almpick.ppm / _almcustom.ppm (per-alarm
 *         picker + customize interactions, real LVGL event round-trip),
 *         <prefix>_settings_display.ppm (wallpaper toggle + brightness
 *         slider: settings round-trip + executor proof),
 *         <prefix>_settings_qr.ppm, <prefix>_settings_nav.ppm (settings
 *         reached via the real two-swipe view cycle),
 *         <prefix>_statusbar.ppm
 *         (+ <prefix>_faults_*.ppm in "faults" mode)
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lvgl.h"

#include "clock_model.h"
#include "clock_app.h"
#include "power_modes.h"
#include "pps_time.h"
#include "alarm_engine.h"
#include "ui_clock_face.h"
#include "ui_calendar.h"
#include "ui_settings.h"
#include "ui_history.h"
#include "ui_theme.h"
#include "status_display.h"
#include "status_font.h"
#include "sensor_hal.h"
#include "sensors_sim.h"

/* fake-app API (ui_model_fake.c) */
extern void harness_set_fake_sensors(void);
extern void harness_set_fake_cal(void);
extern void harness_set_fake_alarms(void);
extern void harness_alarm_set(bool on);
extern bool alarm_is_active(void);
extern void harness_setup_fake_announce(char qr[128], char pass[33]);
extern bool alarm_opts_load(const char *alm_id, alarm_opts_t *out);
extern int harness_backlight_pct(void);
/* fake bus_client §8.5 step-3 confirm (ui_model_fake.c): records the
 * last MATCH/NO-MATCH answer for the SAS lifecycle proof. */
extern bool harness_sas_confirm_last(void);
/* fake sensor-history store (pinned API; ui_model_fake.c) */
extern void harness_history_gen(void);
extern void harness_history_empty(void);
extern void harness_history_no_storage(void);
extern bool sensor_history_storage_ok(void);

/* ---- generic harness assertion -----------------------------------------
 * Aggregated into the exit code (like the layout gate). Used by the
 * golden-run sections whose proofs are C-level (the §8.5 SAS lifecycle
 * + pool-headroom proof in section 4c-2). */
static int s_assert_fail;

static void harness_assert_(const char *what, bool ok)
{
    printf("assert: %s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        s_assert_fail++;
    }
}
#define HARNESS_ASSERT(cond) harness_assert_(#cond, (cond))

static lv_display_t *s_disp;
/* logical landscape canvas, runtime-settable (argv[2] "WxH"; default
 * 800x480 = the P4 DSI panel rotated, physical 480x800 portrait). The
 * static frame/draw buffers are sized for the 800x480 maximum — a
 * smaller canvas (480x320 s3hw ILI9488, 240x160 QEMU sim panel) simply
 * renders into the same pools. */
#define FB_MAX_W 800
#define FB_MAX_H 480
static int hw_w = FB_MAX_W;
static int hw_h = FB_MAX_H;
static uint8_t s_fb[FB_MAX_W * FB_MAX_H * 3];
static uint8_t s_draw[FB_MAX_W * 16 * 3];

/* Frozen-uptime override read by fake_idf/esp_timer.h (-1 = real
 * monotonic clock). sensors_sim.c's scripted timeline (presence, lux
 * day curve, GPS) is derived from esp_timer_get_time(); the fault
 * scenario freezes it so its PPMs are byte-reproducible. */
int64_t g_host_uptime_us = -1;

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    /* LV_COLOR_DEPTH 16 (target-mirrored): the draw buffer is RGB565
     * uint16, native little-endian (LV_COLOR_16_SWAP is unset in every
     * target sdkconfig). Expand each pixel to RGB888 for the PPM with
     * bit replication ((c5<<3)|(c5>>2) / (g6<<2)|(g6>>4)) — the exact
     * expansion the repo's S18 analysis uses (from565 in
     * verify_render_s18.py), so host PPMs and the S18 toolchain share
     * one decode convention and a 565 full-scale pixel decodes to
     * (255,255,255), not 248. Stride is tight: LV_DRAW_BUF_STRIDE_ALIGN
     * is 1 (default; target CONFIG_LV_DRAW_BUF_STRIDE_ALIGN=1), so row
     * stride = w * 2 bytes. */
    const int w = area->x2 - area->x1 + 1;
    const int h = area->y2 - area->y1 + 1;
    if (w > 0 && h > 0) {
        const uint16_t *p16 = (const uint16_t *)px;
        for (int row = 0; row < h; row++) {
            if (area->y1 + row >= hw_h) {
                break;
            }
            uint8_t *dst = s_fb +
                ((size_t)(area->y1 + row) * hw_w + area->x1) * 3;
            int cols = w;
            if (area->x1 + w > hw_w) {
                cols = hw_w - area->x1;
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

/* ---- layout gate (audit 2b fix: "all root objects fit the active
 * canvas") ---------------------------------------------------------------
 * Walks the ACTIVE screen's ROOT children before every snapshot page.
 * LVGL clips children to their parent's box by default
 * (LV_OBJ_FLAG_OVERFLOW_VISIBLE is off), so a deep object that exceeds
 * its parent is handled by that parent — the defect class that can
 * actually corrupt a smaller-canvas render (the s3hw 480x320 ILI9488)
 * is a ROOT object whose box runs past the display edge: the display
 * is the only thing that clips it, so the widget is silently cut off.
 * Hidden objects are skipped (nothing renders). Violations are fatal:
 * the harness exits non-zero, failing the render pass. */
static int s_layout_violations;
static int s_layout_gated_pages;

static void layout_gate(const char *page)
{
    lv_obj_t *scr = lv_screen_active();
    if (!scr) {
        return;
    }
    s_layout_gated_pages++;
    int bad = 0;
    uint32_t n = lv_obj_get_child_count(scr);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *o = lv_obj_get_child(scr, i);
        if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) {
            continue;   /* not rendered — nothing to gate */
        }
        lv_area_t c;
        lv_obj_get_coords(o, &c);
        if (c.x1 < 0 || c.y1 < 0 || c.x2 >= hw_w || c.y2 >= hw_h) {
            printf("LAYOUT VIOLATION [%s]: root child #%u at "
                   "(%d,%d)-(%d,%d) exceeds the %dx%d canvas\n",
                   page, i, c.x1, c.y1, c.x2, c.y2, hw_w, hw_h);
            s_layout_violations++;
            bad++;
        }
    }
    printf("layout gate [%s]: %s (%u root children, canvas %dx%d)\n",
           page, bad ? "FAIL" : "PASS", n, hw_w, hw_h);
}

static void write_ppm(const char *path)
{
    layout_gate(path);   /* every snapshot page is layout-gated */
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "cannot write %s\n", path);
        exit(1);
    }
    fprintf(f, "P6\n%d %d\n255\n", hw_w, hw_h);
    fwrite(s_fb, 1, (size_t)hw_w * hw_h * 3, f);
    fclose(f);
    printf("wrote %s\n", path);
}

/* ---- LVGL heap monitor (builtin TLSF, 64 KB pool = target config) ---
 * The builtin allocator tracks cur_used/max_used (high-water mark) in
 * the global TLSF state (src/stdlib/builtin/lv_tlsf_private.h), and
 * lv_mem_monitor() reports it as mon.max_used. Because it is a running
 * global max, each page's OWN peak is measured by resetting max_used
 * to cur_used at page start (mem_page_begin) and reading it back when
 * the page snap is written (mem_page_end). free_biggest_size is the
 * true OOM-proximity indicator: an lv_malloc fails when it exceeds the
 * biggest free block, even with free_size left. */
#include "core/lv_global.h"   /* private: LV_GLOBAL_DEFAULT()->tlsf_state */

static size_t s_peak_global;

static void mem_page_begin(void)
{
    LV_GLOBAL_DEFAULT()->tlsf_state.max_used =
        LV_GLOBAL_DEFAULT()->tlsf_state.cur_used;   /* reset page peak */
}

static void mem_page_end(const char *page)
{
    lv_mem_monitor_t m;
    lv_mem_monitor(&m);
    if (m.max_used > s_peak_global) {
        s_peak_global = m.max_used;
    }
    printf("memmon[%s]: pool=%u used=%u(%d%%) free=%u biggest_free=%u "
           "page_peak=%u global_peak=%u frag=%d%%\n",
           page, (unsigned)m.total_size,
           (unsigned)(m.total_size - m.free_size), (int)m.used_pct,
           (unsigned)m.free_size, (unsigned)m.free_biggest_size,
           (unsigned)m.max_used, (unsigned)s_peak_global, (int)m.frag_pct);
}

static void seed_time(int hour, int min, int sec)
{
    /* 2026-12-12 07:30:00 +08 style seed, in UTC terms */
    struct tm t = { .tm_year = 126, .tm_mon = 11, .tm_mday = 12,
                    .tm_hour = hour - 8, .tm_min = min, .tm_sec = sec };
    time_t epoch = timegm(&t);
    clock_time_set_epoch(epoch, 8 * 3600);
}

#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
/* Find the lv_qrcode widget anywhere under root (ui_settings.c keeps
 * its pointer static; the class export in lvgl's public lv_qrcode.h
 * lets us identify it). */
static lv_obj_t *find_qr(lv_obj_t *root)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(root); i++) {
        lv_obj_t *c = lv_obj_get_child(root, i);
        if (lv_obj_check_type(c, &lv_qrcode_class)) {
            return c;
        }
        lv_obj_t *q = find_qr(c);
        if (q) {
            return q;
        }
    }
    return NULL;
}
#endif

/* ---- generic tree walkers (settings-section interaction proofs) ---- */

/* Collect up to cap objects of a class (creation order). */
static int collect_class(lv_obj_t *root, const lv_obj_class_t *cls,
                         lv_obj_t **out, int cap, int n)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(root) && n < cap; i++) {
        lv_obj_t *c = lv_obj_get_child(root, i);
        if (lv_obj_check_type(c, cls) && n < cap) {
            out[n++] = c;
        }
        n = collect_class(c, cls, out, cap, n);
    }
    return n;
}

/* Find the `occurrence`-th (0-based) control of `cls` inside a row
 * whose FIRST child is a label starting with `prefix` — the row
 * builders in ui_settings.c put the text label first, so this locates
 * e.g. the "Sound on ring" switch without touching ui_settings'
 * private statics. */
static lv_obj_t *find_ctrl(lv_obj_t *root, const char *prefix,
                           const lv_obj_class_t *cls, int occurrence)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(root); i++) {
        lv_obj_t *c = lv_obj_get_child(root, i);
        if (lv_obj_get_child_count(c) > 0) {
            lv_obj_t *fc = lv_obj_get_child(c, 0);
            if (lv_obj_check_type(fc, &lv_label_class) &&
                strncmp(lv_label_get_text(fc), prefix, strlen(prefix)) == 0 &&
                occurrence-- == 0) {
                for (uint32_t k = 0; k < lv_obj_get_child_count(c); k++) {
                    lv_obj_t *k2 = lv_obj_get_child(c, k);
                    if (lv_obj_check_type(k2, cls)) {
                        return k2;
                    }
                }
            }
        }
        lv_obj_t *r = find_ctrl(c, prefix, cls, occurrence);
        if (r) {
            return r;
        }
    }
    return NULL;
}

/* "Tap" a switch exactly like the input device would: the CHECKED
 * toggle happens in lv_obj's base event handler on LV_EVENT_RELEASED
 * (lv_obj.c: checked = !checked for checkable objects, then it emits
 * LV_EVENT_VALUE_CHANGED) — a bare LV_EVENT_CLICKED does NOT toggle a
 * switch (only buttons handle CLICKED). */
static void tap_switch(lv_obj_t *sw)
{
    lv_obj_send_event(sw, LV_EVENT_PRESSED, NULL);
    lv_obj_send_event(sw, LV_EVENT_RELEASED, NULL);
}

/* The settings panel: the single child of the settings screen. */
static lv_obj_t *settings_panel(void)
{
    return lv_obj_get_child(lv_screen_active(), 0);
}

/* Find the first label whose text starts with `prefix`. */
static lv_obj_t *find_label_starting(lv_obj_t *root, const char *prefix)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(root); i++) {
        lv_obj_t *c = lv_obj_get_child(root, i);
        if (lv_obj_check_type(c, &lv_label_class) &&
            strncmp(lv_label_get_text(c), prefix, strlen(prefix)) == 0) {
            return c;
        }
        lv_obj_t *r = find_label_starting(c, prefix);
        if (r) {
            return r;
        }
    }
    return NULL;
}

/* Find the first label whose text CONTAINS `needle` (the history page's
 * readout label starts with a recolor color code, not with "Now "). */
static lv_obj_t *find_label_containing(lv_obj_t *root, const char *needle)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(root); i++) {
        lv_obj_t *c = lv_obj_get_child(root, i);
        if (lv_obj_check_type(c, &lv_label_class) &&
            strstr(lv_label_get_text(c), needle) != NULL) {
            return c;
        }
        lv_obj_t *r = find_label_containing(c, needle);
        if (r) {
            return r;
        }
    }
    return NULL;
}


#ifdef HARNESS_DEBUG_TREE
/* debug: dump object tree with coords + hidden flags (-DHARNESS_DEBUG_TREE) */
#include "core/lv_obj_class_private.h"
static void dump_tree(lv_obj_t *o, int d)
{
    for (int i = 0; i < d; i++) printf("  ");
    lv_area_t c;
    lv_obj_get_coords(o, &c);
    printf("%s pos=(%d,%d)-(%d,%d) %dx%d%s\n", lv_obj_get_class(o)->name,
           c.x1, c.y1, c.x2, c.y2, (int)lv_obj_get_width(o),
           (int)lv_obj_get_height(o),
           lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) ? " HIDDEN" : "");
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
        dump_tree(lv_obj_get_child(o, i), d + 1);
    }
}
#endif

/* ---- SSD1306 statusbar renderer (128x32 GDDRAM -> 4x upscale PPM) ----
 * Shared by the golden page (section 6 below) and the fault scenario
 * (which renders it twice: healthy baseline + faulted snapshot).
 * Deterministic: the same status seed every call, sensors from the
 * CURRENT clock_sensors_load() snapshot. gddram_out (optional) receives
 * the raw GDDRAM so callers can compare two renders in C. */
static void render_statusbar_ppm(const char *path, uint8_t *gddram_out)
{
    clock_status_t st = {
        .net = CLOCK_NET_UP,
        .wifi_rssi = -58,
        .c61_up = true,
        /* ~7h in the future so the ALARM:HH:MM countdown branch
         * renders (0 would show "ALARM:none"). */
        .next_alarm_ts = (uint32_t)(clock_time_epoch() + 7 * 3600),
    };
    clock_sensors_t sn;
    clock_sensors_load(&sn);
    /* This 0.91" module is 128x32 = 4 pages (see status_display.c).
     * The render function needs a target GDDRAM; provide one here. */
    uint8_t gddram[128 * 4] = { 0 };
    extern void status_display_target_gddram_set(uint8_t *g);
    status_display_target_gddram_set(gddram);
    status_display_render(&st, &sn);
    /* 128x32 1bpp -> PPM with 4x upscale (512x128) for visibility */
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "cannot write %s\n", path);
        exit(1);
    }
    fprintf(f, "P6\n512 128\n255\n");
    for (int y = 0; y < 32; y++) {
        for (int rep = 0; rep < 4; rep++) {
            for (int x = 0; x < 128; x++) {
                uint8_t page_byte = gddram[(y / 8) * 128 + x];
                int on = (page_byte >> (y % 8)) & 1;
                /* Initialize ALL THREE channels ({v,v,v}): the old
                 * single-element initializer left px[1]/px[2] at 0
                 * and rendered the statusbar background RED
                 * (235,0,0). */
                unsigned char v = (unsigned char)(on ? 0 : 235);
                unsigned char px[3] = { v, v, v };
                for (int r = 0; r < 4; r++) {
                    fwrite(px, 1, 3, f);
                }
            }
        }
    }
    fclose(f);
    printf("wrote %s\n", path);
    if (gddram_out) {
        memcpy(gddram_out, gddram, sizeof(gddram));
    }
}

/* ---- sensor-fault scenario (audit 2c fix; argv[3] == "faults") -------
 * Runs the REAL main/sensors_sim.c poll path with its fault-injection
 * knobs (sensors_sim_inject_fault) and proves the honest degraded
 * states end to end:
 *   - the snapshot flags the drivers' failure paths produce (probe
 *     fail = immediate disconnect; TIMEOUT = the real watchdog window
 *     first — connected but no data — then the honest disconnect);
 *   - the clock-face chips falling back to "----" (no fabricated data);
 *   - the statusbar GPS line switching to "GPS:---- (disconn)".
 * The sim timeline is FROZEN (g_host_uptime_us, t=400 s: day window,
 * person present) so every value and PPM is byte-reproducible. */
static int s_fault_fail;

static void fault_assert_(const char *what, bool ok)
{
    printf("fault-assert: %s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        s_fault_fail++;
    }
}
#define FAULT_ASSERT(cond) fault_assert_(#cond, (cond))

static void run_fault_scenario(const char *prefix)
{
    char path[256];
    /* the chip label prefixes ui_clock_face.c builds ("CO2 <val>"...) */
    static const char *const chip_prefix[4] = { "CO2 ", "HR ", "TMP ", "HUM " };
    printf("== fault scenario: REAL sensors_sim.c poll path "
           "(frozen t=400 s: day, present) ==\n");

    /* ACTIVE day face, seeded time — the same seed the golden ACTIVE
     * page uses, so the only variable is the sensor state. */
    seed_time(7, 30, 0);
    power_modes_set(CLOCK_MODE_ACTIVE);
    g_host_uptime_us = 400 * 1000000LL;
    ui_clock_face_init();

    /* (1) baseline: one poll with NO fault injected — the pre-existing
     * happy path (the knobs are no-ops unless used): everything
     * connected and valid, and the I2C probe succeeds. */
    sensor_hal_poll_all();
    clock_sensors_t sn;
    clock_sensors_load(&sn);
    FAULT_ASSERT(sn.scd30_connected && sn.co2_valid);
    FAULT_ASSERT(sn.ld6003_connected && sn.presence && sn.hr_valid);
    FAULT_ASSERT(sn.veml7700_connected && sn.lux_valid);
    FAULT_ASSERT(sn.ld2450_connected && sn.ld2450_present);
    FAULT_ASSERT(sn.gps_connected && sn.gps_fix);
    FAULT_ASSERT(sensor_hal_probe_i2c_devices());
    ui_clock_face_tick();
    pump(500);
    mem_page_begin();
    snprintf(path, sizeof(path), "%s_faults_baseline.ppm", prefix);
    write_ppm(path);
    mem_page_end("faults_baseline");

    /* chips BEFORE faults: live values, no "----" placeholders */
    for (int i = 0; i < 4; i++) {
        lv_obj_t *l = find_label_starting(lv_screen_active(), chip_prefix[i]);
        const char *t = l ? lv_label_get_text(l) : NULL;
        printf("chips before faults: [%d] \"%s\"\n", i, t ? t : "(missing)");
        FAULT_ASSERT(t && !strstr(t, "----"));
    }

    /* baseline statusbar: GPS line with a live fix */
    mem_page_begin();
    uint8_t gd_ok[128 * 4];
    snprintf(path, sizeof(path), "%s_faults_statusbar_ok.ppm", prefix);
    render_statusbar_ppm(path, gd_ok);
    mem_page_end("faults_statusbar_ok");

    /* (2) inject the three failure classes (audit 2c): SCD30 absent
     * since boot (probe fails), LD6003 wire cut (3-poll watchdog then
     * disconnect), GPS module missing (probe fails). */
    sensors_sim_inject_fault(SENSORS_SIM_SCD30,
                             SENSORS_SIM_FAULT_DISCONNECTED);
    sensors_sim_inject_fault(SENSORS_SIM_LD6003,
                             SENSORS_SIM_FAULT_TIMEOUT);
    sensors_sim_inject_fault(SENSORS_SIM_GPS,
                             SENSORS_SIM_FAULT_DISCONNECTED);
    FAULT_ASSERT(sensors_sim_fault_of(SENSORS_SIM_SCD30) ==
                 SENSORS_SIM_FAULT_DISCONNECTED);
    FAULT_ASSERT(sensors_sim_fault_of(SENSORS_SIM_LD6003) ==
                 SENSORS_SIM_FAULT_TIMEOUT);
    FAULT_ASSERT(sensors_sim_fault_of(SENSORS_SIM_GPS) ==
                 SENSORS_SIM_FAULT_DISCONNECTED);
    FAULT_ASSERT(!sensor_hal_probe_i2c_devices());

    /* (3) first poll after injection: the DISCONNECTED faults are
     * immediate (probe fail); the LD6003 TIMEOUT is still INSIDE its
     * 3-poll watchdog window — connected but honestly no data (the
     * real ld6003.c "link up, nothing parseable" state). */
    sensor_hal_poll_all();
    clock_sensors_load(&sn);
    FAULT_ASSERT(!sn.scd30_connected && !sn.co2_valid);
    FAULT_ASSERT(!sn.gps_connected && !sn.gps_fix && sn.gps_signal == 0);
    FAULT_ASSERT(sn.ld6003_connected && !sn.presence && !sn.hr_valid);

    /* (4) polls 2..4: the watchdog window elapses -> the honest
     * disconnect ld6003.c reports (no fabricated presence/HR). */
    for (int i = 0; i < 3; i++) {
        sensor_hal_poll_all();
    }
    clock_sensors_load(&sn);
    FAULT_ASSERT(!sn.ld6003_connected && !sn.presence && !sn.hr_valid
                 && sn.heart_rate_bpm == 0);
    /* un-faulted sensors keep reporting live data */
    FAULT_ASSERT(sn.veml7700_connected && sn.lux_valid);
    FAULT_ASSERT(sn.ld2450_connected);

    /* (5) the face renders the honest "----" chips: CO2/TMP/HUM are
     * fed by the SCD30 and HR by the LD6003, so ALL FOUR must fall
     * back to "----" — none may keep a stale number. */
    ui_clock_face_tick();
    pump(500);
    for (int i = 0; i < 4; i++) {
        lv_obj_t *l = find_label_starting(lv_screen_active(), chip_prefix[i]);
        const char *t = l ? lv_label_get_text(l) : NULL;
        printf("chips with faults: [%d] \"%s\"\n", i, t ? t : "(missing)");
        FAULT_ASSERT(t && strstr(t, "----"));
    }
    mem_page_begin();
    snprintf(path, sizeof(path), "%s_faults_face.ppm", prefix);
    write_ppm(path);
    mem_page_end("faults_face");

    /* (6) statusbar with the fault snapshot: the GPS line switches to
     * its honest "GPS:---- (disconn)" branch (status_display.c) — the
     * C-level proof is the GDDRAM delta vs the baseline; the pixel
     * checks compare the bands of the two PPMs. */
    mem_page_begin();
    uint8_t gd_bad[128 * 4];
    snprintf(path, sizeof(path), "%s_faults_statusbar.ppm", prefix);
    render_statusbar_ppm(path, gd_bad);
    mem_page_end("faults_statusbar");
    FAULT_ASSERT(memcmp(gd_ok, gd_bad, sizeof(gd_ok)) != 0);

    /* (7) faults cleared + one poll: the happy path returns exactly. */
    sensors_sim_inject_fault(SENSORS_SIM_SCD30, SENSORS_SIM_FAULT_NONE);
    sensors_sim_inject_fault(SENSORS_SIM_LD6003, SENSORS_SIM_FAULT_NONE);
    sensors_sim_inject_fault(SENSORS_SIM_GPS, SENSORS_SIM_FAULT_NONE);
    sensor_hal_poll_all();
    clock_sensors_load(&sn);
    FAULT_ASSERT(sn.scd30_connected && sn.co2_valid && sn.gps_connected
                 && sn.gps_fix && sn.ld6003_connected && sn.hr_valid
                 && sensor_hal_probe_i2c_devices());

    /* (8) recovery is bidirectional: one tick after the faults clear,
     * the chips must show LIVE values again — no latched "----" (the
     * same find_label path that proved the faulted state; pixel level:
     * the next baseline-vs-recovered render would be identical again). */
    ui_clock_face_tick();
    pump(500);
    for (int i = 0; i < 4; i++) {
        lv_obj_t *l = find_label_starting(lv_screen_active(), chip_prefix[i]);
        const char *t = l ? lv_label_get_text(l) : NULL;
        printf("chips after recovery: [%d] \"%s\"\n", i, t ? t : "(missing)");
        FAULT_ASSERT(t && !strstr(t, "----"));
    }

    g_host_uptime_us = -1;   /* restore the real monotonic clock */
    printf("fault assertions: %d failure(s)\n", s_fault_fail);
}

int main(int argc, char **argv)
{
    const char *prefix = argc > 1 ? argv[1] : "snap";
    char path[256];

    /* Pin the C library to UTC (same rationale as stress_driver.c):
     * the product computes local wall time as epoch + tz_offset and
     * localtime_r's the sum — on the ESP32 target TZ is never set, so
     * localtime_r is UTC. A host glibc honors $TZ, which double-shifts
     * every night/day-dependent page (active/alarm/night) and drifts
     * the goldens on non-UTC hosts even though CI (UTC) is green. */
    setenv("TZ", "UTC", 1);
    tzset();

    /* argv[2] (optional) "WxH": logical canvas (default 800x480). */
    if (argc > 2) {
        int w = 0, h = 0;
        if (sscanf(argv[2], "%dx%d", &w, &h) != 2 ||
            w < 16 || h < 16 || w > FB_MAX_W || h > FB_MAX_H) {
            fprintf(stderr,
                    "bad canvas \"%s\" (want WxH, 16..%d x 16..%d)\n",
                    argv[2], FB_MAX_W, FB_MAX_H);
            return 2;
        }
        hw_w = w;
        hw_h = h;
    }
    /* argv[3] (optional) "faults": run ONLY the sensor-fault scenario. */
    bool faults_mode = argc > 3 && strcmp(argv[3], "faults") == 0;
    if (argc > 3 && !faults_mode) {
        fprintf(stderr, "unknown mode \"%s\" (the only mode is \"faults\")\n",
                argv[3]);
        return 2;
    }
    printf("harness canvas: %dx%d%s\n", hw_w, hw_h,
           faults_mode ? " (fault scenario)" : "");

    lv_init();
    s_disp = lv_display_create(hw_w, hw_h);
    lv_display_set_flush_cb(s_disp, flush_cb);
    lv_display_set_buffers(s_disp, s_draw, NULL, sizeof(s_draw),
                            LV_DISPLAY_RENDER_MODE_PARTIAL);

    harness_set_fake_sensors();
    harness_set_fake_cal();
    harness_set_fake_alarms();

    if (faults_mode) {
        /* fault scenario ONLY: the REAL sensors_sim.c poll path + fault
         * PPMs, rendered into its own output directory (the golden
         * gate fails on extra pages in build/render/). */
        run_fault_scenario(prefix);
        printf("layout gate: %d page(s) checked, %d violation(s)\n",
               s_layout_gated_pages, s_layout_violations);
        printf("VISUAL HARNESS COMPLETE\n");
        printf("LVGL heap: peak ever used %zu of %zu bytes (%.1f%%)\n",
               s_peak_global, (size_t)LV_MEM_SIZE,
               100.0 * (double)s_peak_global / (double)LV_MEM_SIZE);
        return (s_fault_fail || s_layout_violations) ? 1 : 0;
    }

    /* ---- 1) ACTIVE mode face ---- */
    mem_page_begin();
    seed_time(7, 30, 0);
    power_modes_set(CLOCK_MODE_ACTIVE);
    ui_clock_face_init();
    ui_clock_face_tick();
    pump(500);
    snprintf(path, sizeof(path), "%s_active.ppm", prefix);
    write_ppm(path);
    mem_page_end("active");

    /* ---- 2) NIGHT_STANDBY mode face (orange-on-black) ---- */
    mem_page_begin();
    seed_time(2, 15, 0);
    power_modes_set(CLOCK_MODE_NIGHT_STANDBY);
    ui_clock_face_tick();
    pump(500);
    snprintf(path, sizeof(path), "%s_night.ppm", prefix);
    write_ppm(path);
    mem_page_end("night");

    /* ---- 3) calendar view (own screen: show + refresh) ---- */
    mem_page_begin();
    seed_time(7, 30, 0);
    power_modes_set(CLOCK_MODE_ACTIVE);
    ui_calendar_init();
    ui_calendar_show();
    ui_calendar_refresh();
    pump(500);
    snprintf(path, sizeof(path), "%s_calendar.ppm", prefix);
    write_ppm(path);
    mem_page_end("calendar");

    /* ---- 4) settings view (own screen: show) ---- */
    mem_page_begin();
    ui_settings_init();
    ui_settings_show();
#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
    /* Unpaired setup-channel state (state 1) with a REAL announce-
     * shaped payload: harness_setup_fake_announce() builds the exact
     * 106-char string setup_channel.c builds from the C61's announce
     * ("shclock1|<pass32>|<pub64hex>" — QR encodes password AND
     * pubkey) plus the 32-char pass shown as text, then feeds them
     * to ui_settings_setup_update(1, qr, pass) — the same call the
     * bus rx task makes via ui_notify(). */
    {
        char qr[128], pass[33];
        harness_setup_fake_announce(qr, pass);
        printf("setup QR payload (%d chars): %s\n", (int)strlen(qr), qr);
        ui_settings_setup_update(1, qr, pass);
    }
#endif
    /* Order invariant: the unpaired announce is applied BEFORE this
     * snap — snap 4 is the state a real user sees (settings open,
     * announce lands: QR listed in the Device pairing section, below
     * the fold of the scrollable card). */
    pump(500);
    snprintf(path, sizeof(path), "%s_settings.ppm", prefix);
    write_ppm(path);
    mem_page_end("settings");

    /* ---- 4a) settings page walk: prove EVERY section is reachable by
     * scrolling the settings card (LVGL native scroll; the screen-level
     * swipe gesture that cycles views only reacts to left/right, so a
     * vertical drag scrolls the card). Page 1 is the unscrolled top
     * snap above; further pages at 420 px steps (< the 444 px viewport
     * so nothing between pages is skipped) until the scroll position
     * stops advancing (LVGL clamps at the content end). */
    {
        lv_obj_t *pan = settings_panel();
        /* Scroll step from the LIVE content viewport: content height
         * (panel box minus its padding) minus a 12 px overlap so no
         * section is ever skipped between two pages. On the classic
         * 800x480 card: 460 - 8 - 20 = 432 px viewport - 12 = 420 —
         * the exact old hardcoded value, so the goldens stay
         * byte-identical (the session-26 "canvas-aware" rewrite used
         * `lv_obj_get_height(pan) - 24` = 436: lv_obj_get_height is
         * the OUTER box (460), so p2 scrolled 16 px past the golden
         * viewport — caught now that the F1 segfault no longer hides
         * the gate). Proportionally less on a smaller canvas (e.g.
         * 480x320) for the same no-skip guarantee. */
        int step = lv_obj_get_content_height(pan) - 12;
        if (step < 40) {
            step = 40;
        }
        int prev_y = -1;
        for (int page = 2; page <= 12; page++) {
            mem_page_begin();
            lv_obj_scroll_to_y(pan, (page - 1) * step, LV_ANIM_OFF);
            pump(100);
            int y = lv_obj_get_scroll_y(pan);
            if (y == prev_y) {
                break;   /* clamped: no more content */
            }
            prev_y = y;
            printf("settings page %d: scrolled to y=%d\n", page, y);
            snprintf(path, sizeof(path), "%s_settings_p%d.ppm", prefix, page);
            write_ppm(path);
            mem_page_end("settings_scroll");
        }
    }

    /* ---- 4b) per-alarm overrides: real LVGL event round-trip ----
     * Exercise the section exactly like a user: picker ">" click,
     * "Customize this alarm" arm, per-alarm volume slider, per-alarm
     * sound switch (light-only alarm). Each step reads the record
     * back through the same alarm_opts_load() the RING executor
     * (audio_alarm.c) uses — proof the UI writes what the executor
     * reads. */
    {
        mem_page_begin();
        const char *alm2 = "alm:22222222-2222-4222-8222-222222222222";
        lv_obj_t *btns[4];
        int nbtn = collect_class(lv_screen_active(), &lv_button_class,
                                 btns, 4, 0);
        printf("settings picker buttons found: %d\n", nbtn);

        /* picker label: the only label in the picker row. */
        lv_obj_t *pickrow = nbtn >= 2 ? lv_obj_get_parent(btns[0]) : NULL;
        lv_obj_t *plbl = NULL;
        if (pickrow) {
            for (uint32_t k = 0; k < lv_obj_get_child_count(pickrow); k++) {
                lv_obj_t *c = lv_obj_get_child(pickrow, k);
                if (lv_obj_check_type(c, &lv_label_class)) {
                    plbl = c;
                }
            }
        }
        if (plbl) {
            printf("picker before: \"%s\"\n", lv_label_get_text(plbl));
        }
        if (nbtn >= 2) {
            lv_obj_send_event(btns[1], LV_EVENT_CLICKED, NULL);
            pump(100);
        }
        if (plbl) {
            printf("picker after '>': \"%s\"\n", lv_label_get_text(plbl));
        }
        if (pickrow) {
            lv_obj_scroll_to_view(pickrow, LV_ANIM_OFF);
            pump(100);
        }
        snprintf(path, sizeof(path), "%s_settings_almpick.ppm", prefix);
        write_ppm(path);
        mem_page_end("almpick");
        mem_page_begin();

        /* Arm the per-alarm record via the Customize switch. */
        lv_obj_t *custom = find_ctrl(lv_screen_active(), "Customize",
                                     &lv_switch_class, 0);
        if (custom) {
            tap_switch(custom);
            pump(100);
        }
        alarm_opts_t o;
        bool armed = alarm_opts_load(alm2, &o);
        printf("record after Customize ON: armed=%d vol=%d%% ramp=%ds "
               "flags=0x%02x\n", armed, o.volume, o.ramp_s, o.flags);

        /* Per-alarm volume to 85% (row "Max volume"; the GLOBAL row is
         * labelled "Alarm volume" — distinct labels, unambiguous). */
        lv_obj_t *vol = find_ctrl(lv_screen_active(), "Max volume",
                                  &lv_slider_class, 0);
        if (vol) {
            lv_slider_set_value(vol, 85, LV_ANIM_OFF);
            lv_obj_send_event(vol, LV_EVENT_VALUE_CHANGED, NULL);
            pump(100);
        }
        armed = alarm_opts_load(alm2, &o);
        printf("record after volume slider 85: vol=%d%% armed=%d\n",
               o.volume, armed);

        /* Per-alarm sound off = light-only alarm. */
        lv_obj_t *snd = find_ctrl(lv_screen_active(), "Sound on ring",
                                  &lv_switch_class, 0);
        if (snd) {
            tap_switch(snd);
            pump(100);
        }
        armed = alarm_opts_load(alm2, &o);
        printf("record after sound off: armed=%d flags=0x%02x "
               "(SOUND bit %s)\n", armed, o.flags,
               (o.flags & 0x08) ? "SET" : "CLEAR");
        snprintf(path, sizeof(path), "%s_settings_almcustom.ppm", prefix);
        write_ppm(path);
        mem_page_end("almcustom");
    }

#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
    /* ---- 4c) pairing-QR audit snap ----
     * ui_settings.c wraps the 32-char pass label at 300px, so the
     * 100x100 QR fits INSIDE the 720px panel next to it. The settings
     * list is scrollable (4a); the QR row sits below the fold, so
     * scroll it into view first and THEN machine-check the invariant
     * that matters: the QR bbox must lie fully inside the panel's
     * content area (a clipped/partial QR would be unusable as the
     * out-of-channel pairing artifact). */
    {
        mem_page_begin();
        lv_obj_t *qr = find_qr(lv_screen_active());
        if (!qr) {
            printf("QR widget NOT found on settings screen!\n");
        } else {
            lv_obj_scroll_to_view(qr, LV_ANIM_OFF);
            pump(200);
            lv_area_t c, pc;
            lv_obj_get_coords(qr, &c);
            printf("QR widget at (%d,%d)-(%d,%d), render_valid=%d%s\n",
                   c.x1, c.y1, c.x2, c.y2, lv_qrcode_is_render_valid(qr),
                   lv_obj_has_flag(qr, LV_OBJ_FLAG_HIDDEN) ? " HIDDEN" : "");
            /* panel = qr -> pairing row2 -> panel. LVGL clips children
             * at the panel's BOX (the padding is breathing room, not a
             * clip): the invariant that matters is that the QR bbox
             * lies fully inside the panel box — a QR clipped at any
             * edge would be unusable as the pairing artifact. (The
             * padded-content variant was over-strict: scroll_to_view
             * may leave the last row within a few px of the card
             * edge, still fully drawn.) */
            lv_obj_t *pan = lv_obj_get_parent(lv_obj_get_parent(qr));
            if (pan) {
                lv_obj_get_coords(pan, &pc);
                int pl = lv_obj_get_style_pad_left(pan, 0);
                int pr = lv_obj_get_style_pad_right(pan, 0);
                int pt = lv_obj_get_style_pad_top(pan, 0);
                int pb = lv_obj_get_style_pad_bottom(pan, 0);
                int ok = c.x1 >= pc.x1 && c.x2 <= pc.x2 &&
                         c.y1 >= pc.y1 && c.y2 <= pc.y2;
                printf("panel (%d,%d)-(%d,%d) pad l/r/t/b=%d/%d/%d/%d; "
                       "QR fully inside panel box (not clipped): %s\n",
                       pc.x1, pc.y1, pc.x2, pc.y2, pl, pr, pt, pb,
                       ok ? "YES" : "NO");
            }
            snprintf(path, sizeof(path), "%s_settings_qr.ppm", prefix);
            write_ppm(path);
            mem_page_end("settings_qr");
        }
    }

    /* ---- 4c-2) §8.5 step-3 SAS lifecycle + pool-headroom proof -----
     * The SAS comparison surface is LAZY (session-28 pool fix for the
     * F1 exhaustion): the label + MATCH/NO-MATCH buttons must NOT
     * exist until the engine relays digits, must be DELETED (not
     * hidden) once answered, and the settings screen must leave the
     * 64 KB pool with >=3000 B free — the eager always-resident
     * surface left free=48 B here and the golden gate then SEGV'd in
     * lv_flex.c:463 (children_repos dereferenced the NULL grow_dsc a
     * failed lv_realloc returns). All steps use the real §8.5 calls
     * (the same ones setup_channel.c's bus-rx path makes); the state
     * is restored afterwards so every later settings golden page is
     * unaffected. */
    {
        lv_mem_monitor_t mm;
        lv_mem_monitor(&mm);
        size_t free_before = mm.free_size;
        printf("pool after settings init: free=%u biggest_free=%u "
               "(gate: >=3000 free)\n",
               (unsigned)mm.free_size, (unsigned)mm.free_biggest_size);
        HARNESS_ASSERT(mm.free_size >= 3000);

        /* (a) digits arrive: the surface is built lazily, visible. */
        ui_settings_setup_sas("123456");
        pump(200);
        lv_obj_t *sas = find_label_starting(lv_screen_active(),
                                             "Pairing code:");
        HARNESS_ASSERT(sas != NULL
                       && strcmp(lv_label_get_text(sas),
                                 "Pairing code: 123456") == 0);
        HARNESS_ASSERT(sas != NULL
                       && !lv_obj_has_flag(sas, LV_OBJ_FLAG_HIDDEN));
        lv_mem_monitor(&mm);
        printf("pool with SAS surface live: free=%u biggest_free=%u "
               "(~2.4 KB transient; steady-state biggest_free with all "
               "screens is ~2 KB — the S3 wallpaper transform's 4800 B "
               "fits only at boot/face-only moments, as at the "
               "session-22 baseline this fix restores)\n",
               (unsigned)mm.free_size, (unsigned)mm.free_biggest_size);
        /* window floor: the pending-SAS pool must still service
         * small allocations (label text, flex relayout) — a second
         * accidental build or a ballooned surface drops this below
         * the floor. */
        HARNESS_ASSERT(mm.free_size >= 1500
                       && mm.free_biggest_size >= 1024);

        /* (b) MATCH via a REAL button event (the same CLICKED
         * dispatch the touch indev performs): the confirm reaches
         * bus_client with the answer TRUE (the old wiring inverted
         * the buttons — MATCH reported a mismatch) and the surface
         * is deleted, not hidden. */
        lv_obj_t *btns[16];
        int nb = collect_class(lv_screen_active(), &lv_button_class,
                               btns, 16, 0);
        lv_obj_t *match = NULL;
        for (int i = 0; i < nb && !match; i++) {
            lv_obj_t *fc = lv_obj_get_child(btns[i], 0);
            if (fc && lv_obj_check_type(fc, &lv_label_class)
                && strcmp(lv_label_get_text(fc), "MATCH") == 0) {
                match = btns[i];
            }
        }
        HARNESS_ASSERT(match != NULL);
        if (match) {
            lv_obj_send_event(match, LV_EVENT_CLICKED, NULL);
            pump(100);
        }
        HARNESS_ASSERT(harness_sas_confirm_last());
        HARNESS_ASSERT(find_label_starting(lv_screen_active(),
                                           "Pairing code:") == NULL);
        lv_mem_monitor(&mm);
        printf("pool after SAS teardown (deleted): free=%u "
               "biggest_free=%u\n",
               (unsigned)mm.free_size, (unsigned)mm.free_biggest_size);
        /* the lazy surface must be FULLY transient: teardown gives
         * every byte back (no permanent residency — the F1 defect). */
        HARNESS_ASSERT(mm.free_size >= free_before);

        /* (c) restore the unpaired announce state (state 1) so the
         * later settings goldens are pixel-unaffected. */
        char qr2[128], pass2[33];
        harness_setup_fake_announce(qr2, pass2);
        ui_settings_setup_update(1, qr2, pass2);
        pump(100);
        HARNESS_ASSERT(find_label_starting(lv_screen_active(),
                                            "Pairing code:") == NULL);
    }
#endif

    /* ---- 5) ACTIVE face + ALARM banner (silence/snooze buttons) ---- */
    mem_page_begin();
    power_modes_set(CLOCK_MODE_ACTIVE);
    ui_clock_face_show();
    harness_alarm_set(true);
    ui_clock_face_tick();
    pump(500);
    snprintf(path, sizeof(path), "%s_alarm.ppm", prefix);
    write_ppm(path);
    mem_page_end("alarm");
    /* Tick the face ONCE more with the alarm cleared — exactly what the
     * real 1 Hz task does within a second of the alarm ending: the
     * banner (and its shadowed SILENCE/SNOOZE buttons) must hide again.
     * Without this tick the banner lingers visible for the rest of the
     * run, and its box-shadow corner buffers (~2.5 KB transient, see
     * lv_draw_sw_box_shadow) later fail to allocate once the history
     * page is resident — an OOM the LVGL 9.6 shadow path turns into a
     * NULL-deref (lv_draw_sw_mask_radius_init's unchecked INVALID in
     * shadow_draw_corner_buf). Steady state on target has no banner
     * after an alarm; the harness must model that. */
    harness_alarm_set(false);
    ui_clock_face_tick();

    /* ---- 6) SSD1306 statusbar (128x32 GDDRAM -> upscale PPM) ----
     * (render_statusbar_ppm: the shared renderer — the golden page
     * renders the healthy fake-sensor snapshot; the fault scenario
     * renders it for its baseline + faulted snapshots.) */
    {
        mem_page_begin();
        snprintf(path, sizeof(path), "%s_statusbar.ppm", prefix);
        render_statusbar_ppm(path, NULL);
        mem_page_end("statusbar");
    }

    /* ---- 7) settings navigation proof: reach the settings screen via
     * the REAL view switcher (clock -> calendar -> settings == the two
     * left-swipe cycles the screen gesture performs; ui_view_next is
     * the gesture handler itself). The "Settings" title label only
     * exists on the settings screen — finding it on the ACTIVE screen
     * after the cycle proves the swipe navigation reaches the
     * settings sections. */
    {
        mem_page_begin();
        ui_clock_face_show();
        pump(100);
        ui_view_next();   /* -> calendar */
        pump(100);
        ui_view_next();   /* -> settings */
        pump(100);
        lv_obj_t *title = find_label_starting(lv_screen_active(), "Settings");
        printf("settings reached by view cycle (clock->calendar->settings): %s\n",
               title ? "YES" : "NO");
        snprintf(path, sizeof(path), "%s_settings_nav.ppm", prefix);
        write_ppm(path);
        mem_page_end("settings_nav");
    }

    /* ---- 7b) DISPLAY section: wallpaper toggle + brightness slider,
     * driven exactly like a user (real LVGL event round-trip).
     *  - Wallpaper OFF proves the settings round-trip through the SAME
     *    accessor (ui_clock_face_wallpaper_wanted) build_face() gates
     *    the glTF pipeline on. The face-rebuild path itself is
     *    CONFIG_CLOCK_GLT_WALLPAPER-gated and this harness builds with
     *    it off (no cgltf on host); it is verified by the on-target
     *    builds + code reading.
     *  - Brightness 40 proves the FULL UI -> executor round-trip: the
     *    slider callback calls display_set_backlight() (the LEDC duty
     *    call on P4/S3); the fake records the last percent. */
    {
        mem_page_begin();
        printf("wallpaper setting before: %s\n",
               ui_clock_face_wallpaper_wanted() ? "ON" : "OFF");
        lv_obj_t *wp = find_ctrl(lv_screen_active(), "Wallpaper",
                                 &lv_switch_class, 0);
        if (wp) {
            lv_area_t c;
            lv_obj_get_coords(wp, &c);
            printf("wallpaper switch bbox (%d,%d)-(%d,%d)\n",
                   c.x1, c.y1, c.x2, c.y2);
            tap_switch(wp);
            pump(100);
        }
        printf("wallpaper setting after tap: %s\n",
               ui_clock_face_wallpaper_wanted() ? "ON" : "OFF");

        lv_obj_t *br = find_ctrl(lv_screen_active(), "Brightness",
                                 &lv_slider_class, 0);
        if (br) {
            lv_area_t c;
            lv_obj_get_coords(br, &c);
            printf("brightness slider bbox (%d,%d)-(%d,%d)\n",
                   c.x1, c.y1, c.x2, c.y2);
            lv_slider_set_value(br, 40, LV_ANIM_OFF);
            lv_obj_send_event(br, LV_EVENT_VALUE_CHANGED, NULL);
            pump(100);
        }
        clock_settings_t s;
        clock_settings_load(&s);
        printf("brightness after slider 40: setting=%d%% executor=%d%%\n",
               s.display_brightness, harness_backlight_pct());

        /* Snap the DISPLAY section itself (scrolled into view). */
        lv_obj_t *hdr = find_label_starting(lv_screen_active(), "DISPLAY");
        if (hdr) {
            lv_obj_scroll_to_view(hdr, LV_ANIM_OFF);
            pump(100);
        }
        snprintf(path, sizeof(path), "%s_settings_display.ppm", prefix);
        write_ppm(path);
        mem_page_end("settings_display");
    }

    /* ---- 8) history view: sensor history graph page (own screen;
     * synthetic minute samples pushed through the pinned store API by
     * ui_model_fake.c — the RAM window IS the fake store). Covers the
     * default CO2 24 h view, the HR 48 h interaction (real LVGL event
     * round-trip on the choice chips), the LUX 2 h offline gap (the
     * polyline must BREAK, not zero-interpolate), the empty state and
     * the no-storage state ("RAM window only (no SD)"). */
    {
        /* 8a) default view: CO2, 24 h window */
        mem_page_begin();
        seed_time(7, 30, 0);
        harness_history_gen();
        printf("history: fake store filled (%d samples), storage=%s\n",
               48 * 60, sensor_history_storage_ok() ? "SD" : "none");
        ui_history_init();
        ui_history_show();
        pump(500);
        snprintf(path, sizeof(path), "%s_history_co2.ppm", prefix);
        write_ppm(path);
        mem_page_end("history_co2");

        /* 8b) HR + 48 h: driven through ui_history_select — the same
         * path the chip-matrix callbacks route into. The readout label
         * text starts with a recolor code, so search by containment. */
        mem_page_begin();
        {
            ui_history_select(1, 48);
            pump(200);
            lv_obj_t *now = find_label_containing(lv_screen_active(),
                                                  "Now ");
            printf("HR 48h readout: \"%s\"\n",
                   now ? lv_label_get_text(now) : "(no Now label)");
        }
        snprintf(path, sizeof(path), "%s_history_hr48.ppm", prefix);
        write_ppm(path);
        mem_page_end("history_hr48");

        /* 8c) LUX: the 2 h offline gap must break the polyline */
        mem_page_begin();
        ui_history_select(4, 24);
        pump(200);
        snprintf(path, sizeof(path), "%s_history_lux_gap.ppm", prefix);
        write_ppm(path);
        mem_page_end("history_lux_gap");

        /* 8d) empty history: friendly empty state, not a blank box */
        mem_page_begin();
        harness_history_empty();
        ui_history_show();
        pump(300);
        snprintf(path, sizeof(path), "%s_history_empty.ppm", prefix);
        write_ppm(path);
        mem_page_end("history_empty");

        /* 8e) no storage: in-RAM window + honest degradation label */
        mem_page_begin();
        harness_history_gen();
        harness_history_no_storage();
        ui_history_show();
        pump(300);
        snprintf(path, sizeof(path), "%s_history_nostorage.ppm", prefix);
        write_ppm(path);
        mem_page_end("history_nostorage");

        /* restore the normal state for later sections */
        harness_history_gen();
    }

    /* ---- 9) history navigation proof: reach the history page via the
     * REAL view cycle (ui_view_next — the gesture handler) AND via the
     * settings OPEN button (ui_settings.c HISTORY section). The view
     * cursor s_view PERSISTS across harness sections (section 7 left it
     * at VIEW_SETTINGS; section 8's direct ui_history_show() does not
     * move it), so a fixed number of cycles would land somewhere else.
     * Cycle — exactly what repeated swipes do — until the "History"
     * title label (which exists only on the history screen) is on the
     * active screen; bounded by the view count so a broken cycle fails
     * loudly instead of looping. */
    {
        mem_page_begin();
        ui_clock_face_show();
        pump(100);
        lv_obj_t *title = NULL;
        int cycles = 0;
        while (cycles < 5 && !(title = find_label_starting(lv_screen_active(),
                                                           "History"))) {
            ui_view_next();
            pump(100);
            cycles++;
        }
        printf("history reached by view cycle (%d swipe%s from the clock "
               "face): %s\n", cycles, cycles == 1 ? "" : "s",
               title ? "YES" : "NO");
        snprintf(path, sizeof(path), "%s_history_nav.ppm", prefix);
        write_ppm(path);
        mem_page_end("history_nav");
    }

    printf("layout gate: %d page(s) checked, %d violation(s)\n",
           s_layout_gated_pages, s_layout_violations);
    printf("assert gate: %d failure(s)\n", s_assert_fail);
    printf("VISUAL HARNESS COMPLETE\n");
    printf("LVGL heap: peak ever used %zu of %zu bytes (%.1f%%)\n",
           s_peak_global, (size_t)LV_MEM_SIZE, 100.0 * (double)s_peak_global / (double)LV_MEM_SIZE);
    return (s_layout_violations || s_assert_fail) ? 1 : 0;
}
