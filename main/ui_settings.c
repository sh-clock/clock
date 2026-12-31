/*
 * ui_settings.c — local settings UI (Material Design 3 style list).
 * Sections: schedule (night/day start, lux threshold, absence timeout),
 * display (wallpaper on/off, backlight brightness), alarm (global
 * volume/ramp + night-override), per-alarm overrides (volume/ramp/
 * override/light/sound via the device-side alarm_opts NVS record), and
 * device pairing. Two-way sync: edits persist to NVS and are reflected
 * on the phone at next sync (phone owns rows; local settings are
 * device-side only per the plan's "The user has the option to set ALL
 * options ... local ui to set alarms and events").
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <string.h>
#include <lvgl.h>
#include <esp_log.h>

#include "ui_settings.h"
#include "ui_theme.h"
#include "ui_clock_face.h"
#include "ui_history.h"
#include "clock_app.h"
#include "alarm_engine.h"
#include "display.h"
#include "bus_client.h"   /* bus_client_send_sas_confirm (§8.5 step 3) */
#include "wake_word.h"

static lv_obj_t *scr;
static lv_obj_t *panel;

#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
/* §8.5 setup channel widgets (created in ui_settings_init). */
static lv_obj_t *s_setup_status;
static lv_obj_t *s_setup_pass;
static lv_obj_t *s_setup_qr;
/* The pairing column the lazy SAS surface is parented to (kept so
 * digits arriving later can build into it). */
static lv_obj_t *s_setup_col;
/* §8.5 step 3: the SAS comparison surface — the engine's 6 digits
 * (BUS_T_SAS_SHOW, via setup_channel_on_sas) plus the user's
 * MATCH/NO-MATCH buttons (BUS_T_SAS_CONFIRM via bus_client).
 * LAZY (session-28 pool fix, F1): the two widgets are created ONLY
 * when digits actually arrive (ui_settings_setup_sas) and DELETED —
 * not hidden — once answered or superseded (sas_teardown). The eager
 * hidden-but-resident surface cost ~3.3 KB of the 64 KB LVGL pool
 * for the whole app lifetime (pool hit free=48 B after
 * ui_settings_init; the golden gate then SEGV'd in lv_flex.c:463 —
 * a failed lv_realloc returns NULL grow_dsc — and on target the
 * first wallpaper render needs a transform buffer bigger than the
 * biggest free block). Absent == hidden for pixels: no golden page
 * has digits pending, so every golden stays byte-identical. */
static lv_obj_t *s_setup_sas;
static lv_obj_t *s_setup_sas_btns;
#endif

/* ---- slider value labels ----------------------------------------------
 * M3 sliders show the active value next to the track. The registry
 * maps a small integer tag (the event user_data) to the value label
 * and its formatter so the callbacks can refresh the text on every
 * change. Tags: 0..5 globals, 6..7 per-alarm (see below). */

typedef const char *(*slider_fmt_t)(int v);

#define SLIDER_TAGS 10

static struct {
    lv_obj_t    *lbl;
    slider_fmt_t fmt;
} s_slval[SLIDER_TAGS];

static void slider_val_show(intptr_t tag, int v)
{
    if (tag >= 0 && tag < SLIDER_TAGS && s_slval[tag].lbl) {
        lv_label_set_text(s_slval[tag].lbl,
                          s_slval[tag].fmt ? s_slval[tag].fmt(v) : "");
    }
}

static const char *fmt_lx(int v)
{
    static char b[16];
    snprintf(b, sizeof(b), "%d lx", v);
    return b;
}

static const char *fmt_pct(int v)
{
    static char b[16];
    snprintf(b, sizeof(b), "%d %%", v);
    return b;
}

static const char *fmt_min(int v)
{
    static char b[16];
    snprintf(b, sizeof(b), "%d min", v);
    return b;
}

/* v is 5-minute units since midnight (0..287) -> "HH:MM". */
static const char *fmt_hhmm(int v)
{
    static char b[16];
    snprintf(b, sizeof(b), "%02d:%02d", v / 12, (v % 12) * 5);
    return b;
}

/* v is 30-second units (0..120) -> "N s" (0..3600 s, Kconfig range). */
static const char *fmt_sens(int v)
{
    static char b[16];
    snprintf(b, sizeof(b), "%d", v);
    return b;
}

static const char *fmt_s30(int v)
{
    static char b[16];
    snprintf(b, sizeof(b), "%d s", v * 30);
    return b;
}

/* ---- global settings callbacks ----------------------------------------
 * Tags: 0 = night lux threshold, 1 = alarm volume, 2 = absence timeout,
 * 3 = night start, 4 = day start, 5 = alarm ramp duration,
 * 8 = display brightness. The night/day sliders work in 5-minute units
 * (0..287) and the ramp in 30-second units so the knob snaps to a sane
 * step instead of a raw 0..3600 drag. */

static void slider_cb(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    int v = (int)lv_slider_get_value(slider);
    intptr_t tag = (intptr_t)lv_event_get_user_data(e);
    slider_val_show(tag, v);
    clock_settings_t s;
    clock_settings_load(&s);
    switch (tag) {
    case 0: s.night_lux_threshold = (uint16_t)v; break;
    case 1: s.alarm_volume_max = (uint8_t)v; break;
    case 2: s.absence_timeout_min = (uint16_t)v; break;
    case 3: s.night_start_hh = (uint8_t)(v / 12);
            s.night_start_mm = (uint8_t)((v % 12) * 5); break;
    case 4: s.day_start_hh = (uint8_t)(v / 12);
            s.day_start_mm = (uint8_t)((v % 12) * 5); break;
    case 5: s.alarm_ramp_seconds = (uint16_t)(v * 30); break;
    case 8: s.display_brightness = (uint8_t)v; break;
    case 9: s.wake_word_sensitivity = (uint8_t)v; break;
    default: return;
    }
    clock_settings_store(&s);
    /* Brightness is the one setting with an immediate hardware effect:
     * the LEDC duty (P4/S3) follows the drag. The power paths re-apply
     * the saved percent on every screen on/off (display.c). */
    if (tag == 8) {
        display_set_backlight((uint8_t)v);
    }
}

static void switch_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    intptr_t tag = (intptr_t)lv_event_get_user_data(e);
    clock_settings_t s;
    clock_settings_load(&s);
    switch (tag) {
    case 1:
        s.wallpaper_on = lv_obj_has_state(sw, LV_STATE_CHECKED);
        break;
    case 2:
        s.wake_word_enabled = lv_obj_has_state(sw, LV_STATE_CHECKED);
        break;
    case 0:
    default:
        s.alarm_override_schedule = lv_obj_has_state(sw, LV_STATE_CHECKED);
        break;
    }
    clock_settings_store(&s);
}

/* ---- row builders (same borderless transparent-row idiom as
 * ui_calendar's add_day(): keeps the default theme's white card bg +
 * 2px gray border off the dark surface; text color set so labels
 * don't inherit the theme's dark card text) --------------------------- */

static lv_obj_t *row_new(lv_obj_t *parent)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(row, 8, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_color(row, ui_theme_palette()->on_surface, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    return row;
}

/* Returns the SLIDER widget (callers need it for disabled state). */
static lv_obj_t *row_slider(lv_obj_t *parent, const char *label,
                            int min, int max, int val, intptr_t tag,
                            slider_fmt_t fmt, lv_event_cb_t cb)
{
    lv_obj_t *row = row_new(parent);

    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, label);
    lv_obj_set_flex_grow(l, 1);

    lv_obj_t *vl = lv_label_create(row);
    lv_obj_set_width(vl, 72);
    lv_obj_set_style_text_align(vl, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_font(vl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(vl, ui_theme_palette()->on_surface, 0);

    lv_obj_t *slider = lv_slider_create(row);
    lv_slider_set_range(slider, min, max);
    lv_slider_set_value(slider, val, LV_ANIM_OFF);
    lv_obj_set_width(slider, 220);
    lv_obj_add_event_cb(slider, cb, LV_EVENT_VALUE_CHANGED, (void *)tag);

    if (tag >= 0 && tag < SLIDER_TAGS) {
        s_slval[tag].lbl = vl;
        s_slval[tag].fmt = fmt;
        slider_val_show(tag, val);
    }
    return slider;
}

static lv_obj_t *row_switch(lv_obj_t *parent, const char *label,
                             bool checked, lv_event_cb_t cb, intptr_t tag)
{
    lv_obj_t *row = row_new(parent);
    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, label);
    lv_obj_set_flex_grow(l, 1);
    lv_obj_t *sw = lv_switch_create(row);
    if (checked) {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(sw, cb, LV_EVENT_VALUE_CHANGED, (void *)tag);
    return sw;
}

static lv_obj_t *section_hdr(lv_obj_t *parent, const char *txt)
{
    /* Same idiom as ui_calendar's date labels: montserrat_14 primary on
     * the dark surface — a section header, not a second page title. */
    lv_obj_t *h = lv_label_create(parent);
    lv_label_set_text(h, txt);
    lv_obj_set_style_text_font(h, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(h, ui_theme_palette()->primary, 0);
    return h;
}

/* ---- per-alarm overrides -----------------------------------------------
 * The phone-owned row payload (§11) has no per-alarm option fields, so
 * overrides are a device-side alarm_opts NVS record (alarm_state.c,
 * same hashed-key scheme as last_fired). UI state: the row-cache
 * snapshot, the selected index, the working record, and the widgets
 * that render it. All of this runs on the LVGL pump task (event
 * callbacks, ui_settings_show) or under display_lock (the bus-rx
 * refresh), like every other LVGL call site in the app. */

static clock_alarm_t s_alarms[CLOCK_ALARM_MAX];
static size_t s_alm_n;
static size_t s_sel;
static alarm_opts_t s_cur;          /* shown values (record if armed, else globals) */
static bool s_armed;

static lv_obj_t *s_pick_lbl;
static lv_obj_t *s_pick_prev;
static lv_obj_t *s_pick_next;
static lv_obj_t *s_customize;       /* switch widget (state read in cb) */
static lv_obj_t *s_alm_slider[2];   /* [0] ramp, [1] volume */
static lv_obj_t *s_alm_switch[4];   /* [0] override, [1] light, [2] sound, [3] hw switch */

/* Enable/disable the six per-alarm controls (greyed while the picker
 * shows an uncustomized alarm — they then display the globals the
 * alarm would inherit, per the M3 disabled-control pattern). */
static void alm_set_enabled(bool en)
{
    for (int i = 0; i < 2; i++) {
        if (!s_alm_slider[i]) {
            continue;
        }
        if (en) {
            lv_obj_clear_state(s_alm_slider[i], LV_STATE_DISABLED);
        } else {
            lv_obj_add_state(s_alm_slider[i], LV_STATE_DISABLED);
        }
    }
    for (int i = 0; i < 4; i++) {
        if (!s_alm_switch[i]) {
            continue;
        }
        if (en) {
            lv_obj_clear_state(s_alm_switch[i], LV_STATE_DISABLED);
        } else {
            lv_obj_add_state(s_alm_switch[i], LV_STATE_DISABLED);
        }
    }
}

/* Reload the whole per-alarm section from the row cache + NVS. Called
 * at init, on ui_settings_show (rows may have synced since), from the
 * bus-rx ROWS_BATCH hook (ui_settings_alarms_refresh) and after every
 * picker / customize interaction. */
static void alm_reload(void)
{
    if (!panel) {
        return;
    }
    s_alm_n = clock_row_cache_alarms(s_alarms, CLOCK_ALARM_MAX);
    if (s_sel >= s_alm_n) {
        s_sel = 0;
    }
    bool have = s_alm_n > 0;

    clock_settings_t g;
    clock_settings_load(&g);
    alarm_opts_t o;
    s_armed = have && alarm_opts_load(s_alarms[s_sel].id, &o);
    if (s_armed) {
        s_cur = o;
    } else {
        /* Not customized: preview the globals this alarm inherits. */
        s_cur.volume = g.alarm_volume_max;
        s_cur.ramp_s = g.alarm_ramp_seconds;
        s_cur.flags = ALARM_OPT_ARMED |
                      (g.alarm_override_schedule ? ALARM_OPT_OVERRIDE : 0) |
                      ALARM_OPT_LIGHT | ALARM_OPT_SOUND;
    }

    if (s_pick_lbl) {
        if (!have) {
            lv_label_set_text(s_pick_lbl, "No alarms yet - sync from the phone");
        } else {
            const clock_alarm_t *a = &s_alarms[s_sel];
            char lbl[CLOCK_ALARM_LABEL_MAX + 32];
            snprintf(lbl, sizeof(lbl), "%02u:%02u %s%s", a->hh, a->mm,
                     a->label, s_armed ? "  [custom]" : "");
            lv_label_set_text(s_pick_lbl, lbl);
        }
    }
    if (s_pick_prev) {
        if (have) {
            lv_obj_clear_state(s_pick_prev, LV_STATE_DISABLED);
        } else {
            lv_obj_add_state(s_pick_prev, LV_STATE_DISABLED);
        }
    }
    if (s_pick_next) {
        if (have) {
            lv_obj_clear_state(s_pick_next, LV_STATE_DISABLED);
        } else {
            lv_obj_add_state(s_pick_next, LV_STATE_DISABLED);
        }
    }
    if (s_customize) {
        if (have) {
            lv_obj_clear_state(s_customize, LV_STATE_DISABLED);
            if (s_armed) {
                lv_obj_add_state(s_customize, LV_STATE_CHECKED);
            } else {
                lv_obj_clear_state(s_customize, LV_STATE_CHECKED);
            }
        } else {
            lv_obj_add_state(s_customize, LV_STATE_DISABLED);
            lv_obj_clear_state(s_customize, LV_STATE_CHECKED);
        }
    }
    /* Slider values in control units (30-s steps / percent). A stored
     * value that is not a multiple of 30 (only possible from a corrupt
     * record) rounds UP so the displayed step covers it. */
    if (s_alm_slider[0]) {
        int ramp = (s_cur.ramp_s + 29) / 30;
        if (ramp > 120) {
            ramp = 120;
        }
        lv_slider_set_value(s_alm_slider[0], ramp, LV_ANIM_OFF);
        slider_val_show(6, ramp);
    }
    if (s_alm_slider[1]) {
        int vol = s_cur.volume > 100 ? 100 : s_cur.volume;
        lv_slider_set_value(s_alm_slider[1], vol, LV_ANIM_OFF);
        slider_val_show(7, vol);
    }
    if (s_alm_switch[0]) {
        if (s_cur.flags & ALARM_OPT_OVERRIDE) {
            lv_obj_add_state(s_alm_switch[0], LV_STATE_CHECKED);
        } else {
            lv_obj_clear_state(s_alm_switch[0], LV_STATE_CHECKED);
        }
    }
    if (s_alm_switch[1]) {
        if (s_cur.flags & ALARM_OPT_LIGHT) {
            lv_obj_add_state(s_alm_switch[1], LV_STATE_CHECKED);
        } else {
            lv_obj_clear_state(s_alm_switch[1], LV_STATE_CHECKED);
        }
    }
    if (s_alm_switch[2]) {
        if (s_cur.flags & ALARM_OPT_SOUND) {
            lv_obj_add_state(s_alm_switch[2], LV_STATE_CHECKED);
        } else {
            lv_obj_clear_state(s_alm_switch[2], LV_STATE_CHECKED);
        }
    }
    if (s_alm_switch[3]) {
        if (s_cur.flags & ALARM_OPT_SWITCH) {
            lv_obj_add_state(s_alm_switch[3], LV_STATE_CHECKED);
        } else {
            lv_obj_clear_state(s_alm_switch[3], LV_STATE_CHECKED);
        }
    }
    alm_set_enabled(have && s_armed);
}

/* Picker prev/next: cycle the selection and reload the section. */
static void pick_prev_cb(lv_event_t *e)
{
    (void)e;
    if (s_alm_n == 0) {
        return;
    }
    s_sel = (s_sel + s_alm_n - 1) % s_alm_n;
    alm_reload();
}

static void pick_next_cb(lv_event_t *e)
{
    (void)e;
    if (s_alm_n == 0) {
        return;
    }
    s_sel = (s_sel + 1) % s_alm_n;
    alm_reload();
}

/* Customize switch: ON arms a record seeded from the values currently
 * shown (the inherited globals); OFF erases it — the alarm falls back
 * to the global settings again. */
static void customize_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    if (s_alm_n == 0) {
        return;
    }
    if (lv_obj_has_state(sw, LV_STATE_CHECKED)) {
        s_cur.flags |= ALARM_OPT_ARMED;
        alarm_opts_store(s_alarms[s_sel].id, &s_cur);
    } else {
        alarm_opts_clear(s_alarms[s_sel].id);
    }
    alm_reload();
}

/* Per-alarm sliders (registry tags: 6 = ramp in 30-s units,
 * 7 = volume percent). Disabled unless armed (alm_set_enabled). */
static void alm_slider_cb(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    int v = (int)lv_slider_get_value(slider);
    intptr_t tag = (intptr_t)lv_event_get_user_data(e);
    slider_val_show(tag, v);
    if (!s_armed || s_alm_n == 0) {
        return;   /* preview mode: nothing to persist */
    }
    if (tag == 6) {
        s_cur.ramp_s = (uint16_t)(v * 30);
    } else if (tag == 7) {
        s_cur.volume = (uint8_t)v;
    } else {
        return;
    }
    alarm_opts_store(s_alarms[s_sel].id, &s_cur);
}

/* Per-alarm switches: 0 = cross night/day boundary, 1 = LED flash,
 * 2 = sound. */
static void alm_switch_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    intptr_t tag = (intptr_t)lv_event_get_user_data(e);
    if (!s_armed || s_alm_n == 0) {
        return;   /* preview mode: nothing to persist */
    }
    bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    switch (tag) {
    case 0:
        if (on) {
            s_cur.flags |= ALARM_OPT_OVERRIDE;
        } else {
            s_cur.flags &= ~ALARM_OPT_OVERRIDE;
        }
        break;
    case 1:
        if (on) {
            s_cur.flags |= ALARM_OPT_LIGHT;
        } else {
            s_cur.flags &= ~ALARM_OPT_LIGHT;
        }
        break;
    case 2:
        if (on) {
            s_cur.flags |= ALARM_OPT_SOUND;
        } else {
            s_cur.flags &= ~ALARM_OPT_SOUND;
        }
        break;
    case 3:
        if (on) {
            s_cur.flags |= ALARM_OPT_SWITCH;
        } else {
            s_cur.flags &= ~ALARM_OPT_SWITCH;
        }
        break;
    default:
        return;
    }
    alarm_opts_store(s_alarms[s_sel].id, &s_cur);
}

#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
/* Delete the SAS surface (free its pool bytes — do NOT just hide it:
 * the widgets must not stay resident between pairing sessions). */
static void sas_teardown(void)
{
    if (s_setup_sas) {
        lv_obj_del(s_setup_sas);
        s_setup_sas = NULL;
    }
    if (s_setup_sas_btns) {
        lv_obj_del(s_setup_sas_btns);
        s_setup_sas_btns = NULL;
    }
}

/* §8.5 step 3: the MATCH / NO-MATCH answer buttons — one answer per
 * SAS (the engine ignores late confirms in its state machine; tearing
 * the surface down keeps a double-tap from answering twice as well).
 * LVGL 9.6 supports deleting the event's own target inside its
 * callback (lv_event_mark_deleted + the backed-up event-array header
 * unwind, lv_event.c) — the button row is freed cleanly here. */
static void sas_answer_cb(lv_event_t *e)
{
    intptr_t ok = (intptr_t)lv_event_get_user_data(e);
    bus_client_send_sas_confirm(ok != 0);
    sas_teardown();
}

/* Reset the SAS surface. Called for a fresh pairing session (state 1)
 * and on paired (state 2). */
static void sas_reset(void)
{
    sas_teardown();
}

/* Build the SAS comparison surface into the pairing column — only
 * called when digits actually arrive (ui_settings_setup_sas), so the
 * ~3.3 KB the label + flex row + 2 buttons + 2 labels cost is spent
 * ONLY while a comparison is actually pending. */
static void sas_build(void)
{
    if (!s_setup_col || s_setup_sas) {
        return;
    }
    s_setup_sas = lv_label_create(s_setup_col);
    lv_obj_set_style_text_font(s_setup_sas, &lv_font_montserrat_20, 0);
    s_setup_sas_btns = lv_obj_create(s_setup_col);
    lv_obj_set_size(s_setup_sas_btns, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(s_setup_sas_btns, 0, 0);
    lv_obj_set_style_border_width(s_setup_sas_btns, 0, 0);
    lv_obj_set_style_bg_opa(s_setup_sas_btns, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(s_setup_sas_btns, LV_FLEX_FLOW_ROW);
    {
        /* Same button idiom as the HISTORY OPEN button. */
        static const char *const names[2] = { "MATCH", "NO MATCH" };
        for (intptr_t i = 0; i < 2; i++) {
            lv_obj_t *btn = lv_button_create(s_setup_sas_btns);
            lv_obj_set_size(btn, 110, 40);
            lv_obj_set_style_radius(btn, 20, 0);
            lv_obj_set_style_bg_color(
                btn, i == 0 ? ui_theme_palette()->primary
                            : ui_theme_palette()->error, 0);
            lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
            lv_obj_t *bl = lv_label_create(btn);
            lv_obj_set_style_text_color(bl, lv_color_hex(0x131318), 0);
            lv_obj_center(bl);
            lv_label_set_text(bl, names[i]);
            /* user_data = the ANSWER, not the button index: MATCH
             * (i==0) -> ok=1. BUS_T_SAS_CONFIRM's u8 is 1 = match
             * confirmed / 0 = mismatch (setup_channel_on_confirm tears
             * the session down) — the old `(void *)i` wired the two
             * buttons INVERTED (MATCH reported a mismatch, and NO
             * MATCH confirmed the session): a user comparing an
             * attacker's mismatched digits and honestly tapping NO
             * MATCH would have CONFIRMED the attacker's key. Caught
             * by the harness 4c-2 SAS lifecycle proof (click MATCH,
             * assert the recorded answer). */
            lv_obj_add_event_cb(btn, sas_answer_cb, LV_EVENT_CLICKED,
                                (void *)(i == 0));
        }
    }
}

/* Called from the bus rx task (and the P4's ota task for the enroll
 * result) via setup_channel.c WITH display_lock held (same pattern as
 * ui_calendar_refresh). state: 1 = QR active (unpaired), 2 = paired,
 * 3 = paired but the v5.11 K_ota_bus enroll failed on this side — the
 * clock syncs, but OTA control frames will not authenticate until a
 * re-pair (surfaced so a "paired" panel never hides a dead OTA path);
 * qr/pass are NULL until an announce lands. */
void ui_settings_setup_update(int state, const char *qr, const char *pass)
{
    if (!scr) {
        return;   /* UI not initialized (degraded boot) */
    }
    if (s_setup_status) {
        /* ASCII hyphen: the built-in montserrat fonts do not carry
         * U+2014, an em-dash here rendered as a missing-glyph box. */
        if (state == 2) {
            lv_label_set_text(s_setup_status, "Paired - sync active");
        } else if (state == 3) {
            lv_label_set_text(s_setup_status,
                              "Paired - OTA key enroll failed, "
                              "re-pair to update");
        } else {
            lv_label_set_text(s_setup_status, "Scan to pair this clock");
        }
    }
    if (s_setup_pass && pass) {
        lv_label_set_text(s_setup_pass, pass);
    }
    /* state 2/3: the pairing surface (incl. any SAS leftovers) is
     * done; state 1 on a NEW announce session: a previous session's
     * SAS must not linger next to a fresh ephemeral's QR. */
    sas_reset();
#if LV_USE_QRCODE
    if (s_setup_qr) {
        if (state >= 2) {
            /* Paired: the QR served its out-of-channel purpose. */
            lv_obj_add_flag(s_setup_qr, LV_OBJ_FLAG_HIDDEN);
        } else if (qr && lv_qrcode_update(s_setup_qr, qr, strlen(qr))
                            == LV_RESULT_OK) {
            lv_obj_clear_flag(s_setup_qr, LV_OBJ_FLAG_HIDDEN);
        }
    }
#else
    (void)qr;
#endif
}

/* §8.5 step 3: the engine's 6 SAS digits (BUS_T_SAS_SHOW) — show them
 * with the comparison hint and reveal the answer buttons. Called from
 * the bus rx task via setup_channel.c WITH display_lock held. The
 * digits are public by design; the secret (K_setup) never leaves the
 * engine. Lazy surface: the widgets are built HERE, on first digits —
 * a settings screen that never gets digits never pays for them. */
void ui_settings_setup_sas(const char digits[7])
{
    if (!scr) {
        return;   /* UI not initialized (degraded boot) */
    }
    sas_build();
    if (!s_setup_sas) {
        return;
    }
    lv_label_set_text_fmt(s_setup_sas, "Pairing code: %s", digits);
}
#endif

/* History view entry: opens the sensor history graph page (own screen,
 * swipe or the settings OPEN button both land there; ui_history owns
 * the back path via the same view cycle). */
static void hist_open_cb(lv_event_t *e)
{
    (void)e;
    ui_history_show();
}

void ui_settings_show(void)
{
    if (scr) {
        /* Rows may have synced since the last visit (the bus-rx hook
         * refreshes live while shown; this covers rows that landed
         * while another view was active). */
        alm_reload();
        lv_scr_load(scr);
    }
}

/* Bus-rx hook (ROWS_BATCH lands): refresh the per-alarm picker so a
 * just-synced alarm appears without leaving the screen. Caller holds
 * display_lock (same contract as ui_calendar_refresh). */
void ui_settings_alarms_refresh(void)
{
    alm_reload();
}

static void ww_btn_cb(lv_event_t *e);

void ui_settings_init(void)
{
    clock_settings_t s;
    clock_settings_load(&s);

    /* Own screen: hidden until ui_settings_show(). */
    scr = lv_obj_create(NULL);
    /* Themed screen bg: without this the LVGL default theme paints its
     * light #F5F5F5 screen color around the dark panel. */
    ui_theme_apply(scr);
    panel = lv_obj_create(scr);
    /* M3 card, same width idiom as ui_calendar's 720x420 panel
     * (canvas-aware, audit 2b / s3hw layout gate: the classic 720x460
     * card is kept byte-identically at >=800x480 — the golden gate
     * pins it; a smaller canvas derives the card from the live display
     * so it never runs past the panel edge). The settings list is
     * longer than one card, so the card is taller and LVGL scrolls it
     * natively (vertical drag; the screen-level swipe that cycles
     * views only reacts to left/right). */
    {
        int32_t pw = 720, ph = 460;
        lv_display_t *d = lv_display_get_default();
        if (d) {
            int32_t w = lv_display_get_horizontal_resolution(d);
            int32_t h = lv_display_get_vertical_resolution(d);
            if (w < 800 || h < 480) {
                pw = w - 32;
                ph = h - 20;
                if (pw > 720) { pw = 720; }
                if (ph > 460) { ph = 460; }
            }
        }
        lv_obj_set_size(panel, pw, ph);
    }
    lv_obj_align(panel, LV_ALIGN_BOTTOM_MID, 0, -10);
    lv_obj_set_style_bg_color(panel, ui_theme_palette()->surface, 0);
    lv_obj_set_style_radius(panel, 24, 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    /* Column layout (same pattern as ui_calendar's panel): without it
     * every row defaults to the top-left corner and they stack, leaving
     * the lower ~80% of the panel blank. M3 list: top-aligned, rows
     * separated by a small gap. */
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_all(panel, 8, 0);
    /* End-of-list breathing room: the pairing QR is the last row, and
     * scroll_to_view aligns the last row's bottom with the card's
     * bottom edge — an 8px pad bottom leaves the QR flush with the
     * padded content boundary instead of touching the card edge. */
    lv_obj_set_style_pad_bottom(panel, 20, 0);
    lv_obj_set_style_pad_row(panel, 4, 0);

    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text(title, "Settings");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    /* Primary header color, matching the calendar title (the default
     * theme's card text color would be illegible on the dark surface). */
    lv_obj_set_style_text_color(title, ui_theme_palette()->primary, 0);

    /* ---- SCHEDULE (power-automaton inputs; consumers: power_modes.c
     * in_night_window for the two times, the lux + absence rules in
     * its 1 Hz tick) ---- */
    section_hdr(panel, "SCHEDULE");
    row_slider(panel, "Night starts", 0, 287,
               s.night_start_hh * 12 + s.night_start_mm / 5, 3,
               fmt_hhmm, slider_cb);
    row_slider(panel, "Day starts", 0, 287,
               s.day_start_hh * 12 + s.day_start_mm / 5, 4,
               fmt_hhmm, slider_cb);
    row_slider(panel, "Night lux threshold", 0, 100,
               s.night_lux_threshold, 0, fmt_lx, slider_cb);
    row_slider(panel, "Absence timeout", 1, 240,
               s.absence_timeout_min, 2, fmt_min, slider_cb);

    /* ---- DISPLAY (wallpaper render + backlight; consumers:
     * ui_clock_face.c build_face gates the glTF wallpaper on
     * wallpaper_on (no init/parse/2fps task while off), display.c
     * applies display_brightness to the LEDC backlight on every
     * screen on/off + at boot) ---- */
    section_hdr(panel, "DISPLAY");
    row_switch(panel, "Wallpaper", s.wallpaper_on, switch_cb, 1);
    row_slider(panel, "Brightness", 10, 100,
               s.display_brightness, 8, fmt_pct, slider_cb);

    /* ---- ALARM (globals; consumer: audio_alarm.c RING path loads
     * clock_settings_t per ring) ---- */
    section_hdr(panel, "ALARM");
    row_slider(panel, "Alarm volume", 0, 100,
               s.alarm_volume_max, 1, fmt_pct, slider_cb);
    row_slider(panel, "Ramp duration", 0, 120,
               s.alarm_ramp_seconds / 30, 5, fmt_s30, slider_cb);
    row_switch(panel, "Alarm may cross night/day boundary",
               s.alarm_override_schedule, switch_cb, 0);

    /* ---- PER-ALARM OVERRIDES (device-side record; consumer:
     * audio_alarm.c RING path applies an armed record over the
     * globals) ---- */
    section_hdr(panel, "PER-ALARM OVERRIDES");
    {
        /* Picker row: [<] selected alarm [>] — the button idiom of the
         * ALARM banner (radius-24 filled primary buttons, dark label
         * text). */
        lv_obj_t *row = row_new(panel);
        s_pick_prev = lv_button_create(row);
        lv_obj_set_size(s_pick_prev, 48, 48);
        lv_obj_set_style_radius(s_pick_prev, 24, 0);
        lv_obj_set_style_bg_color(s_pick_prev, ui_theme_palette()->primary, 0);
        lv_obj_set_style_bg_opa(s_pick_prev, LV_OPA_COVER, 0);
        lv_obj_t *pl = lv_label_create(s_pick_prev);
        lv_obj_set_style_text_color(pl, lv_color_hex(0x131318), 0);
        lv_obj_center(pl);
        lv_label_set_text(pl, "<");
        lv_obj_add_event_cb(s_pick_prev, pick_prev_cb, LV_EVENT_CLICKED, NULL);

        s_pick_lbl = lv_label_create(row);
        lv_obj_set_flex_grow(s_pick_lbl, 1);
        lv_label_set_long_mode(s_pick_lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(s_pick_lbl, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(s_pick_lbl, ui_theme_palette()->on_surface, 0);

        s_pick_next = lv_button_create(row);
        lv_obj_set_size(s_pick_next, 48, 48);
        lv_obj_set_style_radius(s_pick_next, 24, 0);
        lv_obj_set_style_bg_color(s_pick_next, ui_theme_palette()->primary, 0);
        lv_obj_set_style_bg_opa(s_pick_next, LV_OPA_COVER, 0);
        lv_obj_t *nl = lv_label_create(s_pick_next);
        lv_obj_set_style_text_color(nl, lv_color_hex(0x131318), 0);
        lv_obj_center(nl);
        lv_label_set_text(nl, ">");
        lv_obj_add_event_cb(s_pick_next, pick_next_cb, LV_EVENT_CLICKED, NULL);

        /* Customize toggle + the six controls. While the shown alarm
         * has no record the controls are greyed and display the
         * inherited globals (alm_reload). */
        s_customize = row_switch(panel, "Customize this alarm",
                                 false, customize_cb, 0);
        s_alm_slider[0] = row_slider(panel, "Ramp duration", 0, 120, 0, 6,
                                     fmt_s30, alm_slider_cb);
        s_alm_slider[1] = row_slider(panel, "Max volume", 0, 100, 0, 7,
                                     fmt_pct, alm_slider_cb);
        s_alm_switch[0] = row_switch(panel, "Cross night/day boundary",
                                     false, alm_switch_cb, 0);
        s_alm_switch[1] = row_switch(panel, "LED flash on ring",
                                     false, alm_switch_cb, 1);
        s_alm_switch[2] = row_switch(panel, "Sound on ring",
                                     false, alm_switch_cb, 2);
        s_alm_switch[3] = row_switch(panel, "HW switch",
                                     false, alm_switch_cb, 3);

        /* Initial state from the (NVS-restored) row cache + records. */
        alm_reload();
    }

    /* ---- WAKE WORD (S35 INMP441 mic; consumer: wake_word.c) ---- */
    section_hdr(panel, "WAKE WORD");
    row_switch(panel, "Enabled", s.wake_word_enabled, switch_cb, 2);
    row_slider(panel, "Sensitivity", 0, 100,
               s.wake_word_sensitivity, 9, fmt_sens, slider_cb);
    {
        /* per-slot rows: REC / TEST / CLEAR + status label each */
        static const char *const names[2] = { "ON word", "OFF word" };
        for (intptr_t w = 0; w < WW_WORD_COUNT; w++) {
            lv_obj_t *row = row_new(panel);
            lv_obj_t *l = lv_label_create(row);
            lv_label_set_text(l, names[w]);
            lv_obj_set_flex_grow(l, 1);
            const char *btns[3] = { "REC", "TEST", "CLEAR" };
            for (intptr_t b = 0; b < 3; b++) {
                lv_obj_t *btn = lv_button_create(row);
                lv_obj_set_size(btn, 76, 40);
                lv_obj_set_style_radius(btn, 20, 0);
                lv_obj_set_style_bg_color(btn, ui_theme_palette()->primary, 0);
                lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
                lv_obj_t *bl = lv_label_create(btn);
                lv_obj_set_style_text_color(bl, lv_color_hex(0x131318), 0);
                lv_obj_center(bl);
                lv_label_set_text(bl, btns[b]);
                lv_obj_add_event_cb(btn, ww_btn_cb, LV_EVENT_CLICKED,
                                     (void *)(w * 4 + b));
            }
        }
    }

    /* ---- HISTORY (sensor history graph view; ui_history.c) ----
     * Section placed AFTER the per-alarm picker so the visual harness's
     * settings-walk (collect_class button order) still finds the picker
     * buttons as the first two buttons on the screen. */
    section_hdr(panel, "HISTORY");
    {
        lv_obj_t *row = row_new(panel);
        lv_obj_t *l = lv_label_create(row);
        lv_label_set_text(l, "Sensor graph");
        lv_obj_set_flex_grow(l, 1);

        lv_obj_t *btn = lv_button_create(row);
        lv_obj_set_size(btn, 96, 40);
        /* Same button idiom as the per-alarm picker: radius-24 filled
         * primary with dark label text. */
        lv_obj_set_style_radius(btn, 20, 0);
        lv_obj_set_style_bg_color(btn, ui_theme_palette()->primary, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_t *bl = lv_label_create(btn);
        lv_obj_set_style_text_color(bl, lv_color_hex(0x131318), 0);
        lv_obj_center(bl);
        lv_label_set_text(bl, "OPEN");
        lv_obj_add_event_cb(btn, hist_open_cb, LV_EVENT_CLICKED, NULL);
    }

#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
    /* v5.2 setup channel: pairing panel — QR of the C61's X25519 pub +
     * password (out-of-channel artifact, NOT encrypted; format per
     * bus_proto.h). Real QR via lv_qrcode (LVGL 9.2+/9.6 libs/qrcode,
     * CONFIG_LV_USE_QRCODE); payload fallback as text if the lib is off. */
    {
        lv_obj_t *row2 = lv_obj_create(panel);
        lv_obj_set_size(row2, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_style_pad_all(row2, 8, 0);
        lv_obj_set_style_border_width(row2, 0, 0);
        lv_obj_set_style_bg_opa(row2, LV_OPA_TRANSP, 0);
        lv_obj_set_style_text_color(row2, ui_theme_palette()->on_surface, 0);
        lv_obj_set_flex_flow(row2, LV_FLEX_FLOW_ROW);

        lv_obj_t *col = lv_obj_create(row2);
        lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_all(col, 0, 0);
        lv_obj_set_style_border_width(col, 0, 0);
        lv_obj_set_style_bg_opa(col, LV_OPA_TRANSP, 0);
        lv_obj_set_style_text_color(col, ui_theme_palette()->on_surface, 0);
        lv_obj_t *t2 = lv_label_create(col);
        lv_label_set_text(t2, "Device pairing");
        lv_obj_set_style_text_font(t2, &lv_font_montserrat_20, 0);
        s_setup_status = lv_label_create(col);
        lv_label_set_text(s_setup_status, "Waiting for engine...");
        s_setup_pass = lv_label_create(col);
        lv_label_set_text(s_setup_pass, "");
        /* §8.5 step 3: the SAS digits + answer buttons are NOT built
         * here — they are created lazily by ui_settings_setup_sas when
         * the engine relays digits (BUS_T_SAS_SHOW) and deleted again
         * once answered or superseded (sas_teardown). An always-on
         * hidden surface used to hold ~3.3 KB of the 64 KB LVGL pool
         * resident for the whole app lifetime (F1: pool exhaustion —
         * free=48 B after this init). */
        s_setup_col = col;
        /* Real announce pass is a 32-char base32 string: at montserrat_20
         * it measures ~446 px, which would overflow the ~700 px inner
         * panel and push the QR past the panel edge where LVGL clips it
         * (the QR is the out-of-channel pairing artifact: it must
         * render complete once scrolled into view; the settings list
         * scrolls vertically, see the panel comment in ui_settings_init).
         * Wrap at 300 px so it stays beside the 100 px QR. */
        lv_label_set_long_mode(s_setup_pass, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(s_setup_pass, 300);
#if LV_USE_QRCODE
        s_setup_qr = lv_qrcode_create(row2);
        lv_qrcode_set_size(s_setup_qr, 100);
        lv_qrcode_set_dark_color(s_setup_qr, lv_color_hex(0x000000));
        lv_qrcode_set_light_color(s_setup_qr, lv_color_hex(0xFFFFFF));
        lv_obj_add_flag(s_setup_qr, LV_OBJ_FLAG_HIDDEN);
#else
        s_setup_qr = NULL;
#endif
    }
#endif

    /* Swipe anywhere on the view cycles to the next one. */
    ui_view_attach_gesture(scr);
}


/* ---- WAKE WORD buttons (S35): REC/TEST/CLEAR per slot ------------------
 * tag = word*4 + button. REC: simulate 3 utterances in sim builds
 * (host/sim: synthesized words; hw: live capture through the engine —
 * v1 keeps it one-shot honest: hw REC prompts via log). SHORT. */
static void ww_btn_cb(lv_event_t *e)
{
    intptr_t tag = (intptr_t)lv_event_get_user_data(e);
    ww_word_t w = (ww_word_t)(tag / 4);
    int b = (int)(tag % 4);
    if (b == 0) {
        wake_word_record_begin(w);
        clock_settings_t s;
        clock_settings_load(&s);
        s.wake_word_enabled = true;   /* training implies use */
        clock_settings_store(&s);
    } else if (b == 1) {
        float d = wake_word_test(w);
        ESP_LOGI("wakeword", "test '%s': d=%.3f %s",
                 w == WW_WORD_ON ? "on" : "off", d,
                 d >= 0.0f ? "(match)" : "(no audio/template)");
    } else {
        wake_word_clear(w);
    }
}
