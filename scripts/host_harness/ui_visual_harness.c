/*
 * ui_visual_harness.c — host-side visual audit harness: runs the REAL
 * ui_clock_face.c / ui_theme.c / ui_calendar.c / ui_settings.c /
 * status_display.c / status_font.c code against real LVGL (from the
 * managed component), renders at the LOGICAL landscape canvas 800x480,
 * and writes PPM snapshots for pixel peeping.
 *
 * Usage: ./ui_visual_harness <out_prefix>
 * Writes: <prefix>_active.ppm, <prefix>_night.ppm, <prefix>_calendar.ppm,
 *         <prefix>_settings.ppm, <prefix>_settings_qr.ppm,
 *         <prefix>_statusbar.ppm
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
#include "ui_clock_face.h"
#include "ui_calendar.h"
#include "ui_settings.h"
#include "ui_theme.h"
#include "status_display.h"
#include "status_font.h"
#include "sensor_hal.h"

/* fake-app API (ui_model_fake.c) */
extern void harness_set_fake_sensors(void);
extern void harness_set_fake_cal(void);
extern void harness_alarm_set(bool on);
extern bool alarm_is_active(void);
extern void harness_setup_fake_announce(char qr[128], char pass[33]);

static lv_display_t *s_disp;
#define HW_W 800   /* logical landscape canvas (panel: 480x800 portrait) */
#define HW_H 480
static uint8_t s_fb[HW_W * HW_H * 3];
static uint8_t s_draw[HW_W * 16 * 3];

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    /* LVGL RGB888 memory order is B,G,R (verified); swap to R,G,B. */
    const int w = area->x2 - area->x1 + 1;
    const int h = area->y2 - area->y1 + 1;
    if (w > 0 && h > 0) {
        size_t n = (size_t)w * h;
        uint8_t *p = px;
        for (size_t i = 0; i < n; i++, p += 3) {
            uint8_t b0 = p[0];
            p[0] = p[2];
            p[2] = b0;
        }
        for (int row = 0; row < h; row++) {
            if (area->y1 + row >= HW_H) {
                break;
            }
            size_t dst = ((size_t)(area->y1 + row) * HW_W + area->x1) * 3;
            size_t src = ((size_t)row * w) * 3;
            size_t bytes = (size_t)w * 3;
            if (area->x1 + w > HW_W) {
                bytes = (size_t)(HW_W - area->x1) * 3;
            }
            memcpy(s_fb + dst, px + src, bytes);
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

static void write_ppm(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "cannot write %s\n", path);
        exit(1);
    }
    fprintf(f, "P6\n%d %d\n255\n", HW_W, HW_H);
    fwrite(s_fb, 1, sizeof(s_fb), f);
    fclose(f);
    printf("wrote %s\n", path);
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

int main(int argc, char **argv)
{
    const char *prefix = argc > 1 ? argv[1] : "snap";
    char path[256];

    lv_init();
    s_disp = lv_display_create(HW_W, HW_H);
    lv_display_set_flush_cb(s_disp, flush_cb);
    lv_display_set_buffers(s_disp, s_draw, NULL, sizeof(s_draw),
                            LV_DISPLAY_RENDER_MODE_PARTIAL);

    harness_set_fake_sensors();
    harness_set_fake_cal();

    /* ---- 1) ACTIVE mode face ---- */
    seed_time(7, 30, 0);
    power_modes_set(CLOCK_MODE_ACTIVE);
    ui_clock_face_init();
    ui_clock_face_tick();
    pump(500);
    snprintf(path, sizeof(path), "%s_active.ppm", prefix);
    write_ppm(path);

    /* ---- 2) NIGHT_STANDBY mode face (orange-on-black) ---- */
    seed_time(2, 15, 0);
    power_modes_set(CLOCK_MODE_NIGHT_STANDBY);
    ui_clock_face_tick();
    pump(500);
    snprintf(path, sizeof(path), "%s_night.ppm", prefix);
    write_ppm(path);

    /* ---- 3) calendar view (own screen: show + refresh) ---- */
    seed_time(7, 30, 0);
    power_modes_set(CLOCK_MODE_ACTIVE);
    ui_calendar_init();
    ui_calendar_show();
    ui_calendar_refresh();
    pump(500);
    snprintf(path, sizeof(path), "%s_calendar.ppm", prefix);
    write_ppm(path);

    /* ---- 4) settings view (own screen: show) ---- */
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
     * announce lands: QR visible without scrolling). */
    pump(500);
    snprintf(path, sizeof(path), "%s_settings.ppm", prefix);
    write_ppm(path);

#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
    /* ---- 4b) pairing-QR audit snap ----
     * ui_settings.c wraps the 32-char pass label at 300px, so the
     * 100x100 QR fits INSIDE the 460px panel next to it, within the
     * 384px inner height (see the height budget in ui_settings.c's
     * pairing row). Snap 4 above already contains the QR unscrolled;
     * this snap is the dedicated close audit of it. Machine-check the
     * unscrolled invariant first — the QR bbox must lie fully inside
     * the panel's content area — so a layout regression (or a stale
     * snap artifact) cannot pass silently; the scroll_to_view below is
     * a no-op today and is kept only as a belt-and-suspenders
     * guarantee. */
    {
        lv_obj_t *qr = find_qr(lv_screen_active());
        if (!qr) {
            printf("QR widget NOT found on settings screen!\n");
        } else {
            lv_area_t c, pc;
            lv_obj_get_coords(qr, &c);
            printf("QR widget at (%d,%d)-(%d,%d), render_valid=%d%s\n",
                   c.x1, c.y1, c.x2, c.y2, lv_qrcode_is_render_valid(qr),
                   lv_obj_has_flag(qr, LV_OBJ_FLAG_HIDDEN) ? " HIDDEN" : "");
            /* panel = qr -> pairing row2 -> panel; the panel clips its
             * children to its content area (inside the padding), so
             * that is the box the QR must fit in. */
            lv_obj_t *pan = lv_obj_get_parent(lv_obj_get_parent(qr));
            if (pan) {
                lv_obj_get_coords(pan, &pc);
                int pl = lv_obj_get_style_pad_left(pan, 0);
                int pr = lv_obj_get_style_pad_right(pan, 0);
                int pt = lv_obj_get_style_pad_top(pan, 0);
                int pb = lv_obj_get_style_pad_bottom(pan, 0);
                int ok = c.x1 >= pc.x1 + pl && c.x2 <= pc.x2 - pr &&
                         c.y1 >= pc.y1 + pt && c.y2 <= pc.y2 - pb;
                printf("panel (%d,%d)-(%d,%d) pad l/r/t/b=%d/%d/%d/%d; "
                       "QR fully inside panel content area (unscrolled): %s\n",
                       pc.x1, pc.y1, pc.x2, pc.y2, pl, pr, pt, pb,
                       ok ? "YES" : "NO");
            }
#ifdef HARNESS_DEBUG_TREE
            dump_tree(lv_screen_active(), 0);
#endif
            lv_obj_scroll_to_view(qr, LV_ANIM_OFF);
            pump(200);
            snprintf(path, sizeof(path), "%s_settings_qr.ppm", prefix);
            write_ppm(path);
        }
    }
#endif

    /* ---- 5) ACTIVE face + ALARM banner (silence/snooze buttons) ---- */
    power_modes_set(CLOCK_MODE_ACTIVE);
    ui_clock_face_show();
    harness_alarm_set(true);
    ui_clock_face_tick();
    pump(500);
    snprintf(path, sizeof(path), "%s_alarm.ppm", prefix);
    write_ppm(path);
    harness_alarm_set(false);

    /* ---- 6) SSD1306 statusbar (128x64 GDDRAM -> upscale PPM) ---- */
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
        snprintf(path, sizeof(path), "%s_statusbar.ppm", prefix);
        FILE *f = fopen(path, "wb");
        if (!f) {
            return 1;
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
    }

    printf("VISUAL HARNESS COMPLETE\n");
    return 0;
}
