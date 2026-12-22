/*
 * ui_clock_face.c — main display: HH:MM:SS clock with sensor chips in
 * the right-hand corner (CO2, heart rate, temperature, humidity per the
 * plan). Wallpaper slot renders the glTF scene in ACTIVE mode only;
 * NIGHT_STANDBY forces a pure black background.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <string.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_app.h"
#include "power_modes.h"
#include "alarm_engine.h"
#include "ui_clock_face.h"
#include "ui_calendar.h"
#include "ui_settings.h"
#include "ui_history.h"
#include "ui_theme.h"
#include "pps_time.h"
#include "display.h"
#if CONFIG_CLOCK_GLT_WALLPAPER
#include "gltf_wallpaper.h"
/* S29 pool-P0 fix (declared here, not in the private-ish header, so
 * the CONFIG-off build never sees it): attach variant that hands the
 * widget a display-sized PRE-SCALED buffer (built with LVGL's own
 * lv_draw_sw_transform — byte-identical pixels) so the draw is 1:1
 * and the SW renderer never allocates a transform chunk. */
extern bool gltf_wallpaper_attach_scaled(lv_obj_t *wp, const lv_point_t *pivot);
#endif

static lv_obj_t *scr;
static lv_obj_t *time_label;
static lv_obj_t *chips[4];
static lv_obj_t *wallpaper;
static lv_obj_t *alarm_banner;
static char chip_texts[4][32];
/* Icon prefixes at file scope so the 1 Hz tick can rebuild the FULL
 * chip label ("<icon> <value>") with the same format build_face() used
 * — refreshing only the value would drop the icon prefix. */
static const char *const chip_icons[4] = {"CO2", "HR", "TMP", "HUM"};

/* ---- wallpaper setting (local UI DISPLAY section) ---------------------
 * build_face() gates the glTF attach on it; the 1 Hz tick applies a
 * change with <=1 s latency — immediately when the clock view is the
 * active screen, otherwise deferred to the next ui_clock_face_show()
 * (never rebuild+lv_scr_load out from under another view). */
static bool s_wp_attached;    /* last decision build_face() applied */
static bool s_face_dirty;     /* pending rebuild while another view is up */

/* The wallpaper setting itself (settings switch + host harness read
 * this back through the same accessor build_face() consults). */
bool ui_clock_face_wallpaper_wanted(void)
{
    clock_settings_t s;
    clock_settings_load(&s);
    return s.wallpaper_on;
}

/* Wallpaper visibility decision: renderer compiled in AND user-on AND
 * ACTIVE mode (every other mode is pure black per the spec). With the
 * renderer compiled out (sim harness builds) the answer is always
 * false — no spurious face rebuilds. */
static bool wallpaper_visible_wanted(void)
{
#if CONFIG_CLOCK_GLT_WALLPAPER
    return ui_clock_face_wallpaper_wanted() &&
           power_modes_get() == CLOCK_MODE_ACTIVE;
#else
    return false;
#endif
}

/* ---- ALARM banner (M3 style): "ALARM - tap to silence / hold to
 * snooze" with SILENCE / SNOOZE buttons, wired to the alarm engine
 * user API. Shown only while an alarm actually rings. The callbacks
 * fire inside the LVGL pump task (event processing), so no extra
 * display_lock is needed here; every other LVGL call site in this file
 * runs under ui_tick_task's existing display_lock()/display_unlock(). */

static void silence_btn_cb(lv_event_t *e)
{
    (void)e;
    alarm_user_silence();
}

static void snooze_btn_cb(lv_event_t *e)
{
    (void)e;
    alarm_user_snooze(CONFIG_CLOCK_ALARM_SNOOZE_MIN);
}

static void build_alarm_banner(void)
{
    const ui_palette_t *p = ui_theme_palette();

    alarm_banner = lv_obj_create(scr);
    ui_style_chip(alarm_banner);
    lv_obj_set_size(alarm_banner, lv_pct(84), LV_SIZE_CONTENT);
    lv_obj_align(alarm_banner, LV_ALIGN_BOTTOM_MID, 0, -16);
    lv_obj_set_flex_flow(alarm_banner, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(alarm_banner, 10, 0);

    lv_obj_t *title = lv_label_create(alarm_banner);
    lv_obj_set_width(title, lv_pct(100));
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(title, p->error, 0);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(title, "ALARM");

    lv_obj_t *hint = lv_label_create(alarm_banner);
    lv_obj_set_width(hint, lv_pct(100));
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(hint, p->on_surface, 0);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(hint, "tap to silence / hold to snooze");

    lv_obj_t *row = lv_obj_create(alarm_banner);
    lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_all(row, 4, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    /* Transparent row container: the default theme would otherwise
     * paint its white card bg here — a light 648x56 frame plus an
     * 11px seam between the two buttons inside the dark banner. The
     * banner's own surface shows through instead. */
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);

    lv_obj_t *btn_silence = lv_button_create(row);
    lv_obj_set_flex_grow(btn_silence, 1);
    lv_obj_set_height(btn_silence, 48);
    lv_obj_set_style_radius(btn_silence, 24, 0);
    lv_obj_set_style_bg_color(btn_silence, p->error, 0);
    lv_obj_set_style_bg_opa(btn_silence, LV_OPA_COVER, 0);
    lv_obj_t *ls = lv_label_create(btn_silence);
    lv_obj_set_style_text_font(ls, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(ls, lv_color_hex(0x131318), 0);
    lv_obj_center(ls);
    lv_label_set_text(ls, "SILENCE");
    lv_obj_add_event_cb(btn_silence, silence_btn_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *btn_snooze = lv_button_create(row);
    lv_obj_set_flex_grow(btn_snooze, 1);
    lv_obj_set_height(btn_snooze, 48);
    lv_obj_set_style_radius(btn_snooze, 24, 0);
    lv_obj_set_style_bg_color(btn_snooze, p->primary, 0);
    lv_obj_set_style_bg_opa(btn_snooze, LV_OPA_COVER, 0);
    lv_obj_t *lz = lv_label_create(btn_snooze);
    lv_obj_set_style_text_font(lz, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lz, lv_color_hex(0x131318), 0);
    lv_obj_center(lz);
    lv_label_set_text(lz, "SNOOZE");
    lv_obj_add_event_cb(btn_snooze, snooze_btn_cb, LV_EVENT_CLICKED, NULL);

    /* Hidden until an alarm actually rings (ui_clock_face_tick). */
    lv_obj_add_flag(alarm_banner, LV_OBJ_FLAG_HIDDEN);
}

/* ---- view switcher (touch-driven) ------------------------------------- */

typedef enum {
    VIEW_CLOCK = 0,
    VIEW_CALENDAR,
    VIEW_SETTINGS,
    VIEW_HISTORY,
    VIEW_COUNT,
} clock_view_t;

static clock_view_t s_view = VIEW_CLOCK;

/* Restore the clock face as the active screen. build_face() deletes
 * and recreates its screen on power-mode changes; when returning from
 * calendar/settings/history the existing screen is simply loaded again
 * (it was never deleted — only lv_scr_load moved away from it). If the
 * face was torn down (mode change while another view was active),
 * rebuild.
 */
static void build_face(void);

void ui_clock_face_show(void)
{
    if (scr) {
        if (s_face_dirty) {
            /* A settings change (wallpaper toggle) landed while another
             * view was up: the face was left dirty — rebuild now that
             * showing it is exactly what the user asked for. */
            build_face();
        } else {
            lv_scr_load(scr);
        }
    } else {
        build_face();
    }
}

/* Cycle: clock face -> calendar -> settings -> history -> clock face.
 * Called from LVGL event callbacks (already inside the LVGL task/lock
 * context of the pump) and from the touch swipe handler; callers that
 * are not the pump task must hold display_lock()/display_unlock().
 * (History is also reachable directly from the settings list — see the
 * OPEN button in ui_settings.c's HISTORY section.) */
void ui_view_next(void)
{
    s_view = (clock_view_t)((s_view + 1) % VIEW_COUNT);
    switch (s_view) {
    case VIEW_CLOCK:
        ui_clock_face_show();
        break;
    case VIEW_CALENDAR:
        ui_calendar_refresh();
        ui_calendar_show();
        break;
    case VIEW_SETTINGS:
        ui_settings_show();
        break;
    case VIEW_HISTORY:
    default:
        ui_history_show();
        break;
    }
}

/* Swipe/tap gesture on the current screen cycles the view. Attached to
 * every screen so the whole face is one large hit area (no small
 * buttons to hunt on a 4.3" clock). */
static void view_gesture_cb(lv_event_t *e)
{
    lv_dir_t dir = lv_indev_get_gesture_dir(lv_event_get_indev(e));
    if (dir == LV_DIR_LEFT || dir == LV_DIR_RIGHT) {
        ui_view_next();
    }
}

void ui_view_attach_gesture(lv_obj_t *screen)
{
    if (!screen) {
        return;
    }
    lv_obj_add_event_cb(screen, view_gesture_cb, LV_EVENT_GESTURE, NULL);
    /* One view cycle per physical swipe. A swipe that lands on a bare
     * screen area (no widget: the history page's plot region, the
     * calendar/settings card margins) presses the SCREEN itself, which
     * LVGL leaves press_lock=0 (lv_obj_constructor only sets
     * press_lock when a parent exists). When the first gesture cycles
     * the view mid-press, LVGL re-searches the still-pressed pointer on
     * the newly loaded screen (indev_proc_press: act_obj != NULL &&
     * !press_lock -> pointer_search_obj) and that re-target RESETS the
     * gesture latch (gesture_sent=0, gesture_sum=0) — the rest of the
     * same swipe then fires a SECOND LV_EVENT_GESTURE on the new
     * screen and the view advances twice (measured: history swipe ->
     * clock -> calendar in one gesture, the S29 finding). Press-locking
     * the gesture screens keeps the press on the screen it started on,
     * so the latch survives and one swipe cycles exactly one view.
     * (Parented widgets already default to press_lock=1; taps and the
     * settings panel's own vertical scroll are unaffected.) */
    lv_obj_set_press_lock(screen, true);
}

/* Set label to the current wall time (HH:MM:SS). Used by the 1 Hz tick
 * AND by build_face() so a face rebuilt on a mode change never flashes
 * the "00:00:00" placeholder for up to 1 s (same ordering-fix pattern
 * as the ALARM banner visibility block at the bottom of the tick). */
static void time_label_set_now(lv_obj_t *label)
{
    time_t local = clock_time_epoch() + clock_time_tz_offset();
    struct tm tmv;
    localtime_r(&local, &tmv);
    char buf[16];
    strftime(buf, sizeof(buf), "%H:%M:%S", &tmv);
    lv_label_set_text(label, buf);
}

static void build_face(void)
{
    s_face_dirty = false;
#if CONFIG_CLOCK_GLT_WALLPAPER
    /* Detach the renderer BEFORE lv_obj_del() frees the screen its
     * lv_image lives in — build_face runs under display_lock() (UI tick
     * task / pump), and the render task re-reads the target under the
     * same lock, so this closes the dangling-pointer window. */
    gltf_wallpaper_attach(NULL);
#endif
    if (scr) {
        lv_obj_del(scr);
    }
    scr = lv_obj_create(NULL);
    ui_theme_apply(scr);

    /* Wallpaper layer: in ACTIVE the glTF scene draws here (runtime
     * attaches); every other mode is pure black. Not SCROLLABLE: it is
     * a fixed fullscreen backdrop holding exactly one centered image.
     * The default theme's card style puts 20 px of padding on every
     * plain lv_obj, and the S29 pre-scaled wallpaper image (797x477 —
     * the exact transformed area of the 200x120 bake) overflows the
     * padded 800x480 container by 19 px in each axis, so a horizontal
     * swipe used to become a container SCROLL: LVGL suppresses
     * LV_EVENT_GESTURE once scroll_obj is set (lv_indev.c
     * indev_gesture: "if(indev->pointer.scroll_obj) return;") and the
     * view never cycled — the dropouts GT911 swipe failure. The legacy
     * 200x120-scaled image left the same container unscrollable, which
     * is why the swipe worked before WP_PRESCALE. */
    wallpaper = lv_obj_create(scr);
    lv_obj_set_size(wallpaper, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(wallpaper, lv_color_hex(0x000000), 0);
    lv_obj_set_style_border_width(wallpaper, 0, 0);
    lv_obj_clear_flag(wallpaper, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(wallpaper);

    s_wp_attached = false;
#if CONFIG_CLOCK_GLT_WALLPAPER
    /* glTF wallpaper: parse the embedded room.glb once (idempotent) and
     * spawn the 2 fps render task. In ACTIVE a 200x120 lv_image child is
     * scaled to exactly fill the wallpaper obj — the scale is derived
     * from the actual display resolution, so it fills the 800x480 panel
     * as well as any smaller sim canvas (240x160 small-screen sim).
     * The user's wallpaper setting (DISPLAY section) gates the whole
     * pipeline: off = no init parse, no PSRAM bake, no render task
     * output and a pure black surface. */
    if (ui_clock_face_wallpaper_wanted()) {
        gltf_wallpaper_init();
        if (power_modes_get() == CLOCK_MODE_ACTIVE) {
            lv_obj_t *wp = lv_image_create(wallpaper);
            lv_image_set_src(wp, &gltf_wallpaper_image_dsc);
            lv_image_set_antialias(wp, false);
            /* S29 pool P0: a scaled lv_image forces lv_draw_sw_transform
             * to lv_malloc a temp chunk (up to 6400 B at 800x480 RGB565)
             * from the 64 KB pool on EVERY draw — boot-fatal with the
             * product 4-screen boot (free 4544 / biggest 3280 B).
             * Instead the module pre-scales the bake into a display-
             * sized buffer with the same transform call (byte-identical
             * pixels) and this widget draws it 1:1: the identity path
             * allocates nothing. Fallback when the display buffer
             * can't be allocated: the legacy on-the-fly scale-up. */
            lv_point_t pivot_px;
            lv_image_get_pivot(wp, &pivot_px);
            if (gltf_wallpaper_attach_scaled(wp, &pivot_px)) {
                lv_obj_center(wp);
            } else {
                lv_display_t *disp = lv_display_get_default();
                int32_t dw = lv_display_get_horizontal_resolution(disp);
                int32_t dh = lv_display_get_vertical_resolution(disp);
                lv_obj_center(wp);
                /* 256 = LV_ZOOM_IMAGE_NONE: scale up 200->disp_w /
                 * 120->disp_h around the image center pivot. */
                lv_image_set_scale_x(wp, (uint32_t)dw * 256u / 200u);
                lv_image_set_scale_y(wp, (uint32_t)dh * 256u / 120u);
            }
            gltf_wallpaper_attach(wp);
            s_wp_attached = true;
        }
    }
#endif

    /* Time: HH:MM:SS, display-large. Seeded from the CURRENT time (not
     * a placeholder) — build_face() runs mid-tick on mode changes and
     * the next 1 Hz update may be up to 1 s away. */
    time_label = lv_label_create(scr);
    ui_style_time_label(time_label);
    lv_obj_align(time_label, LV_ALIGN_CENTER, 0, -40);
    time_label_set_now(time_label);

    /* Sensor chips, canvas-aware (s3hw layout gate / audit 2b):
     *  - classic (canvas >= 800x480, the P4 DSI logical panel): the
     *    original top-right column, byte-identical to the previous
     *    layout — the golden gate pins it.
     *  - compact (smaller canvas: the S3 tester's 480x320 ILI9488, the
     *    240x160 QEMU sim panel): a 2x2 grid in the top-right corner
     *    sized from the live display so the column never runs past the
     *    time label or off the canvas; below 400x300 the chips move to
     *    one bottom row (everything stays inside the canvas). */
    lv_display_t *disp_l = lv_display_get_default();
    int32_t cvw = disp_l ? lv_display_get_horizontal_resolution(disp_l) : 800;
    int32_t cvh = disp_l ? lv_display_get_vertical_resolution(disp_l) : 480;
    for (int i = 0; i < 4; i++) {
        chips[i] = lv_obj_create(scr);
        ui_style_chip(chips[i]);
        if (cvw >= 800 && cvh >= 480) {
            lv_obj_set_size(chips[i], 128, 44);
            lv_obj_align(chips[i], LV_ALIGN_TOP_RIGHT, -12, 8 + i * 52);
        } else if (cvw >= 400 && cvh >= 300) {
            /* compact 2x2: chip 0,2 right column, 1,3 left of it */
            int32_t w = (cvw - 12 - 6) / 2;
            if (w > 128) {
                w = 128;
            }
            int col = i % 2;
            int row = i / 2;
            lv_obj_set_size(chips[i], w, 36);
            lv_obj_align(chips[i], LV_ALIGN_TOP_RIGHT,
                         -12 - (1 - col) * (w + 6), 8 + row * (36 + 6));
        } else {
            /* micro canvas (240x160 QEMU sim): one bottom row */
            int32_t w = (cvw - 2 * 6 - 3 * 4) / 4;
            lv_obj_set_size(chips[i], w, 30);
            lv_obj_align(chips[i], LV_ALIGN_BOTTOM_LEFT,
                         6 + i * (w + 4), -6);
        }
        lv_obj_t *l = lv_label_create(chips[i]);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 4, 0);
        lv_label_set_text_fmt(l, "%s %s", chip_icons[i], chip_texts[i]);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
    }

    build_alarm_banner();

    lv_scr_load(scr);
    ui_view_attach_gesture(scr);
}

void ui_clock_face_init(void)
{
    memset(chip_texts, 0, sizeof(chip_texts));
    build_face();
}

/* Called once per second (from the LVGL timer / second tick). */
void ui_clock_face_tick(void)
{
    if (!time_label) {
        return;
    }
    time_label_set_now(time_label);

    clock_sensors_t sn;
    clock_sensors_load(&sn);
    /* CO2: honest "----" when disconnected (user requirement) */
    if (!sn.scd30_connected || !sn.co2_valid) {
        strncpy(chip_texts[0], "----", sizeof(chip_texts[0]));
    } else {
        snprintf(chip_texts[0], sizeof(chip_texts[0]), "%dppm",
                 (int)sn.co2_ppm);
    }
    if (!sn.ld6003_connected) {
        strncpy(chip_texts[1], "----", sizeof(chip_texts[1]));
    } else if (sn.hr_valid) {
        snprintf(chip_texts[1], sizeof(chip_texts[1]), "%dbpm",
                 sn.heart_rate_bpm);
    } else {
        strncpy(chip_texts[1], "----", sizeof(chip_texts[1]));
    }
    if (!sn.scd30_connected) {
        strncpy(chip_texts[2], "----", sizeof(chip_texts[2]));
    } else {
        snprintf(chip_texts[2], sizeof(chip_texts[2]), "%.1fC",
                 (double)sn.temperature_c);
    }
    if (!sn.scd30_connected) {
        strncpy(chip_texts[3], "----", sizeof(chip_texts[3]));
    } else {
        snprintf(chip_texts[3], sizeof(chip_texts[3]), "%.0f%%",
                 (double)sn.humidity_pct);
    }

    /* Refresh chips: label is first child. Re-set the FULL label
     * ("<icon> <value>", same format as build_face()) — setting only
     * the value would blank the icon on the first tick after build. */
    for (int i = 0; i < 4; i++) {
        lv_obj_t *l = lv_obj_get_child(chips[i], 0);
        if (l) {
            lv_label_set_text_fmt(l, "%s %s", chip_icons[i], chip_texts[i]);
        }
    }

    /* Mode re-theme (black+orange night face) FIRST: build_face()
     * recreates the ALARM banner hidden, so the banner-visibility block
     * below must run AFTER the rebuild — otherwise the fresh banner
     * stays hidden until the next 1 Hz tick (verified via the visual
     * harness: alarm banner absent from the alarm snapshot).
     * The wallpaper setting joins the same rebuild condition: a toggle
     * applies within 1 s. While ANOTHER view is active the rebuild is
     * deferred (s_face_dirty) instead of lv_scr_load-ing the face out
     * from under the user; ui_clock_face_show() applies it on return. */
    static clock_mode_t last_mode;
    clock_mode_t m = power_modes_get();
    bool wp_want = wallpaper_visible_wanted();
    if (m != last_mode || !alarm_banner || wp_want != s_wp_attached) {
        if (wp_want != s_wp_attached && scr && lv_screen_active() != scr) {
            s_wp_attached = wp_want;
            s_face_dirty = true;
        } else {
            last_mode = m;
            build_face();
        }
    }

    /* ALARM banner: visible only while an alarm actually rings (the
     * SILENCE / SNOOZE buttons live on it). */
    if (alarm_banner) {
        if (alarm_is_active()) {
            lv_obj_clear_flag(alarm_banner, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(alarm_banner, LV_OBJ_FLAG_HIDDEN);
        }
    }
}
