/*
 * ui_history.c — sensor history graph page (user requirement: "a
 * historical graph of the sensor readings"), styled by the repo's M3
 * theme (ui_theme.c palette; settings/calendar panel idioms).
 *
 * Layout (M3 panel idiom, 800x480 landscape canvas):
 *
 *   History                          montserrat_20, primary
 *   [CO2|HR|TMP|HUM|LUX]   [24 h|48 h]  M3 choice chips (ONE
 *   +--------------------------------+  buttonmatrix, hidden 1-unit
 *   |  y labels + gridlines          |  separator between the groups)
 *   |  polyline + x tick labels      |
 *   +--------------------------------+
 *   Now 815ppm    Min 612ppm    Max 1103ppm     one label, two lines
 *   Storage: SD card / RAM window only (no SD)  (recolor: second line
 *                                               muted)
 *
 * ---- 64 KB TLSF pool budget (the constraint) ------------------------
 * All views keep their screens alive in the pool and app_main inits
 * every page at boot, so this page gets only what is LEFT after the
 * clock face (~16 KB), calendar (+2 KB) and settings (+31 KB):
 * ~4.3 KB of the 56.7 KB usable pool, refresh transients included.
 * The previous 11-widget draft (one lv_obj + label per chip row) was
 * measured at 4.36 KB steady state — exactly the whole remainder — so
 * the first flex relayout hit the pool wall: LVGL 9.6's
 * find_track_end() (src/layouts/flex/lv_flex.c) increments
 * grow_item_cnt BEFORE the lv_realloc() of the grow-descriptor array,
 * and on allocation failure returns early with grow_dsc == NULL while
 * grow_item_cnt > 0 — children_repos() then dereferences the NULL
 * grow_dsc (offset 0x18, the clamped bitfield) and the host harness
 * died with SIGSEGV in lv_flex.c:463. The pool exhaustion was the page's
 * real bug; the NULL-deref is LVGL's crash mode for it. (Disproven on
 * the way: the LV_DRAW_LINE_POINT_NONE gap sentinels in ONE
 * lv_draw_line are fine — lv_draw_line.c skips them in the bbox pass
 * and lv_draw_line_iterate skips their segments, the same primitive
 * lv_chart itself feeds; the probe renders confirmed it.)
 * The final tree is FOUR widgets: the title, ONE merged chip
 * buttonmatrix (sensor group + range group, hidden separator), and ONE
 * two-line readout label (recolor mutes the storage line). The M3
 * card, axes, gridlines, empty state and the polyline are custom draw
 * tasks from STATIC arrays — zero steady-state pool cost, ~1.9 KB
 * total for the page.
 *
 * ---- graph rendering decision ---------------------------------------
 * LV_USE_CHART is on in every target sdkconfig (CONFIG_LV_USE_CHART=y)
 * so lv_chart is legal — but this page draws its own polyline in ONE
 * lv_obj draw event instead, because every lv_chart pool cost is
 * avoidable here:
 *   - per-series point arrays: lv_chart_add_series mallocs y_points
 *     (and x_points), lv_chart.c:482/486;
 *   - a per-refresh scratch array: draw_series_line mallocs
 *     (w + 2*extra)*3 or point_cnt points EVERY refresh,
 *     lv_chart.c:1096/1099 — at this page's 642 px plot that is a
 *     single ~16 KB allocation, unservable at the settings page's ~93%
 *     pool usage where the biggest free block is ~2 KB (a REAL OOM the
 *     harness memmon would surface);
 *   - lv_chart_set_point_count / tick arrays realloc (lv_chart.c:1910+).
 * The custom widget renders from STATIC .bss arrays only: ONE
 * lv_draw_line task for the whole polyline (LVGL 9.6 polyline API with
 * LV_DRAW_LINE_POINT_NONE break sentinels — the same primitive
 * lv_chart itself uses), plus one draw task per axis label / gridline
 * and one rect task for the M3 card. Point coordinates are computed in
 * reload() as absolute canvas pixels (value -> plot-pixel mapping; the
 * first draft passed raw sensor values as y, which drew the line off
 * the bottom of the screen — caught by the probe pixel scans).
 * Decimation: the store's minute data is bucketed to at most one point
 * per 6 px (~107 points for 48 h) — never a widget per sample.
 *
 * ---- pinned store contract (agent A's sensor_history.h) -----------
 * This file codes against the pinned API below. If the header has
 * landed, it is included; otherwise these declarations are the
 * contract (kept verbatim from the pin). Semantics this page relies
 * on (the query contract for the integration; the host harness fake
 * implements the same semantics):
 *   - sensor_history_query(kind, hours, out_ts_min, out_val, max_n)
 *     returns the samples of the LAST `hours` hours, OLDEST FIRST,
 *     newest last, at most max_n. Minute resolution: one sample per
 *     minute the sensor was valid; the UI always asks with capacity
 *     >= hours*60 so truncation never applies. A minute with a
 *     DISCONNECTED sensor has NO row — gaps are missing minutes,
 *     never zero values (a zero-line would be a lie). If a future
 *     store revision writes NaN for offline minutes instead, the
 *     isfinite() gate below breaks the polyline identically.
 *   - out_ts_min[i] = sample time as UTC epoch minutes (epoch / 60).
 *   - sensor_history_storage_ok(): persistent storage available;
 *     false = only the in-RAM window survives.
 *   - sensor_history_storage_desc(): short human string for the
 *     status line ("SD card" / "no SD card mounted").
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <lvgl.h>

#include "ui_history.h"
#include "ui_theme.h"
#include "ui_clock_face.h"
#include "clock_app.h"
#include "pps_time.h"

#if __has_include("sensor_history.h")
#include "sensor_history.h"   /* agent A's landed store header */
#else
/* Pinned store API (see the contract comment in the file header).
 * The <real snapshot type> is clock_sensors_t (clock_model.h), the
 * snapshot the sensor task produces. */
#include "clock_model.h"
typedef enum {
    SENSOR_HIST_CO2,
    SENSOR_HIST_HR,
    SENSOR_HIST_TEMP,
    SENSOR_HIST_HUM,
    SENSOR_HIST_LUX,
    SENSOR_HIST_KIND_COUNT
} sensor_hist_kind_t;
void sensor_history_push(const clock_sensors_t *snap);
size_t sensor_history_query(sensor_hist_kind_t kind, uint32_t hours,
                            uint32_t *out_ts_min, float *out_val,
                            size_t max_n);
bool sensor_history_storage_ok(void);
const char *sensor_history_storage_desc(void);
#endif

/* ---- per-kind UI metadata (labels/units match the clock-face corner
 * chips in ui_clock_face.c: chip_icons CO2/HR/TMP/HUM and the formats
 * "%dppm", "%dbpm", "%.1fC", "%.0f%%"; LUX is the statusbar's sensor,
 * labeled "LUX" in the same style, unit "lx" as the settings slider) */

typedef struct {
    const char *chip;      /* selector label + empty-state name       */
    const char *live_fmt;  /* value format, same values as the face
                            * chips; %.0f so EVERY kind takes a double
                            * argument (a %d fed a double is varargs
                            * UB and printed garbage)                  */
    const char *axis_fmt;  /* y-axis label format                      */
} hist_kind_meta_t;

static const hist_kind_meta_t s_meta[SENSOR_HIST_KIND_COUNT] = {
    [SENSOR_HIST_CO2]  = { .chip = "CO2", .live_fmt = "%.0fppm",
                           .axis_fmt = "%.0f" },
    [SENSOR_HIST_HR]   = { .chip = "HR",  .live_fmt = "%.0fbpm",
                           .axis_fmt = "%.0f" },
    [SENSOR_HIST_TEMP] = { .chip = "TMP", .live_fmt = "%.1fC",
                           .axis_fmt = "%.1f" },
    [SENSOR_HIST_HUM]  = { .chip = "HUM", .live_fmt = "%.0f%%",
                           .axis_fmt = "%.0f" },
    [SENSOR_HIST_LUX]  = { .chip = "LUX", .live_fmt = "%.0flx",
                           .axis_fmt = "%.0f" },
};

/* Live "Now" value with the SAME validity gates the clock face uses
 * (honest "----" when a sensor is disconnected — see the chip code in
 * ui_clock_face_tick). */
static void live_value(sensor_hist_kind_t kind, char *out, size_t cap)
{
    clock_sensors_t sn;
    clock_sensors_load(&sn);
    bool ok = false;
    float v = 0;
    switch (kind) {
    case SENSOR_HIST_CO2:
        ok = sn.scd30_connected && sn.co2_valid;
        v = sn.co2_ppm;
        break;
    case SENSOR_HIST_HR:
        ok = sn.ld6003_connected && sn.hr_valid;
        v = (float)sn.heart_rate_bpm;
        break;
    case SENSOR_HIST_TEMP:
        ok = sn.scd30_connected;
        v = sn.temperature_c;
        break;
    case SENSOR_HIST_HUM:
        ok = sn.scd30_connected;
        v = sn.humidity_pct;
        break;
    case SENSOR_HIST_LUX:
        ok = sn.veml7700_connected && sn.lux_valid;
        v = sn.lux;
        break;
    default:
        break;
    }
    if (!ok) {
        snprintf(out, cap, "----");
    } else {
        snprintf(out, cap, s_meta[kind].live_fmt, (double)v);
    }
}

/* ---- widgets (FOUR total — see the budget comment) ------------------
 * Fixed absolute layout on the screen (deterministic plot math, no
 * flex relayout = no grow-descriptor allocations, and no layout
 * dependency between the tree and the custom-draw plot rect). */

/* ---- canvas-aware layout (s3hw 480x320 gate / audit 2b) --------------
 * The classic 800x480 geometry below is EXACTLY the previous
 * compile-time constants (the golden gate pins those PPMs
 * byte-identically); a smaller canvas (the S3 tester's 480x320 ILI9488
 * landscape panel, the 240x160 QEMU sim panel) gets a compact M3 card
 * derived from the live display resolution — the hardcoded 720-800 px
 * values used to overflow/clip on those. The macros below keep their
 * names so every draw/decimation site reads the runtime values. */

static struct {
    int32_t card_x1, card_y1, card_x2, card_y2;
    int32_t pad_l;
    int32_t title_y;
    int32_t chips_x, chips_y, chips_w, chips_h;
    int32_t plot_x1, plot_y1, plot_x2, plot_y2, plot_w, plot_h;
    int32_t read_y;
} L;

static void hist_layout_init(void)
{
    lv_display_t *d = lv_display_get_default();
    int32_t w = d ? lv_display_get_horizontal_resolution(d) : 800;
    int32_t h = d ? lv_display_get_vertical_resolution(d) : 480;
    if (w >= 800 && h >= 480) {
        /* classic 800x480 card — byte-identical to the old constants */
        L = (typeof(L)){
            .card_x1 = 40, .card_y1 = 10, .card_x2 = 759, .card_y2 = 469,
            .pad_l = 56, .title_y = 24,
            .chips_x = 56, .chips_y = 62, .chips_w = 688, .chips_h = 44,
            .plot_x1 = 108, .plot_y1 = 124, .plot_x2 = 749, .plot_y2 = 404,
            .read_y = 426,
        };
    } else {
        /* compact M3 card: same four-widget tree, tighter margins; the
         * plot fills what is left between the chips row and the
         * readout, clamped to the canvas. */
        L = (typeof(L)){
            .card_x1 = 8, .card_y1 = 6,
            .card_x2 = w - 1 - 8, .card_y2 = h - 1 - 6,
            .pad_l = 16, .title_y = 14,
            .chips_x = 14, .chips_y = 36,
            .chips_w = w - 2 * 14, .chips_h = 36,
            .plot_x1 = 58, .plot_y1 = 36 + 36 + 8,
            .plot_x2 = w - 1 - 8 - 10, .plot_y2 = h - 1 - 6 - 34,
            .read_y = h - 1 - 6 - 26,
        };
        if (L.plot_y2 - L.plot_y1 < 40) {   /* very small canvas guard */
            L.plot_y2 = L.plot_y1 + 40;
            if (L.plot_y2 > h - 12) {
                L.plot_y2 = h - 12;
            }
        }
        if (L.plot_x2 - L.plot_x1 < 40) {
            L.plot_x2 = L.plot_x1 + 40;
            if (L.plot_x2 > w - 4) {
                L.plot_x2 = w - 4;
            }
        }
    }
    L.plot_w = L.plot_x2 - L.plot_x1 + 1;
    L.plot_h = L.plot_y2 - L.plot_y1 + 1;
}

#define H_CARD_X1 (L.card_x1)  /* M3 card, canvas-aware (see above) */
#define H_CARD_Y1 (L.card_y1)
#define H_CARD_X2 (L.card_x2)
#define H_CARD_Y2 (L.card_y2)
#define H_PAD_L   (L.pad_l)   /* card inner left for title/chips    */

#define H_TITLE_Y (L.title_y)
#define H_CHIPS_X (L.chips_x)
#define H_CHIPS_Y (L.chips_y)
#define H_CHIPS_W (L.chips_w)
#define H_CHIPS_H (L.chips_h)

#define H_PLOT_X1 (L.plot_x1)  /* y-label gutter left of it          */
#define H_PLOT_Y1 (L.plot_y1)  /* chips bottom + spacing             */
#define H_PLOT_X2 (L.plot_x2)
#define H_PLOT_Y2 (L.plot_y2)  /* readout top - spacing               */
#define H_PLOT_W (L.plot_w)
#define H_PLOT_H (L.plot_h)

#define H_READ_Y (L.read_y)

static lv_obj_t *scr;
static lv_obj_t *s_chip_mat;    /* CO2..LUX + 24 h/48 h, ONE matrix    */
static lv_obj_t *s_read_lbl;   /* Now/Min/Max + Storage (2 lines)     */

static sensor_hist_kind_t s_kind = SENSOR_HIST_CO2;
static uint32_t s_hours = 24;    /* default window: last 24 h         */

/* ---- decimated draw data (STATIC, not the 64 KB pool) -------------
 * Full window at minute resolution (48 h cap) for exact Min/Max plus
 * the decimated polyline: 48 h * 60 samples * (4+4) B = 23 KB .bss +
 * 2 KB points — NOT one widget per sample and NOT one pool byte. */
#define HIST_WINDOW_MAX 2880u    /* 48 h of minute samples            */
#define HIST_PX_PER_POINT 6     /* decimation target: 1 pt / 6 px    */
#define HIST_PTS_MAX 256         /* buckets (<=107) + gap sentinels   */

static uint32_t s_ts[HIST_WINDOW_MAX];
static float    s_val[HIST_WINDOW_MAX];
static size_t   s_n;             /* samples returned by the query    */
static size_t   s_valid_n;       /* isfinite samples (Min/Max base)  */

static lv_point_precise_t s_draw[HIST_PTS_MAX];  /* ABS canvas px    */
static int  s_draw_n;
static float s_ymin, s_ymax;     /* padded y range the axis shows     */
static bool  s_has_data;

/* text buffers that must outlive the DEFERRED draw tasks */
static char s_ytxt[3][16];
static char s_xtxt[5][8];
static char s_empty_txt[96];

/* ---- reload: query -> decimate -> pixel-map -> refresh --------------- */

static void reload(void)
{
    if (!scr) {
        return;
    }
    const hist_kind_meta_t *meta = &s_meta[s_kind];
    uint32_t window_min = s_hours * 60u;

    s_n = sensor_history_query(s_kind, s_hours, s_ts, s_val,
                               HIST_WINDOW_MAX);

    /* exact window Min/Max over the raw samples (decimation would hide
     * spikes); NaN entries (a store that writes them for offline
     * minutes) are skipped, not treated as zero. */
    float vmin = 0, vmax = 0;
    s_valid_n = 0;
    for (size_t i = 0; i < s_n; i++) {
        if (!isfinite(s_val[i])) {
            continue;
        }
        if (s_valid_n == 0 || s_val[i] < vmin) {
            vmin = s_val[i];
        }
        if (s_valid_n == 0 || s_val[i] > vmax) {
            vmax = s_val[i];
        }
        s_valid_n++;
    }
    s_has_data = s_valid_n > 0;

    /* y range with breathing room; flat data (single sample) gets a
     * +-1 unit window so the line sits mid-plot instead of on an edge.
     * All five kinds are non-negative quantities: never pad the axis
     * below zero (a "-80 lx" floor reads as nonsense). */
    float span = vmax - vmin;
    if (span < 1.0f) {
        span = 1.0f;
    }
    s_ymin = vmin - span * 0.08f;
    if (vmin >= 0.0f && s_ymin < 0.0f) {
        s_ymin = 0.0f;
    }
    s_ymax = vmax + span * 0.08f;

    if (s_has_data) {
        /* Decimate: one point per HIST_PX_PER_POINT px. Bucket by
         * absolute time (ts / bucket_min), keeping the LAST valid
         * sample of each bucket; an EMPTY bucket between two drawn
         * points means the sensor was offline — insert an
         * LV_DRAW_LINE_POINT_NONE break so the polyline visibly breaks
         * instead of zero-interpolating across the gap. Points are
         * stored as absolute canvas pixels (x from window-relative
         * time, y from the value->plot mapping). */
        int max_pts = H_PLOT_W / HIST_PX_PER_POINT;   /* 107 */
        uint32_t bucket_min = (window_min + (uint32_t)max_pts - 1)
                              / (uint32_t)max_pts;
        if (bucket_min < 1) {
            bucket_min = 1;
        }
        uint32_t now_min = (uint32_t)(clock_time_epoch() / 60);
        int64_t t0 = (int64_t)now_min - (int64_t)window_min;  /* left edge */
        const float yspan = s_ymax - s_ymin;

        s_draw_n = 0;
        int32_t last_bucket = -1;   /* bucket of the last APPENDED point */
        bool have_pt = false;
        lv_point_precise_t pending = { 0, 0 };
        int32_t pending_bucket = -1;
        for (size_t i = 0; i < s_n && s_draw_n < HIST_PTS_MAX - 2; i++) {
            if (!isfinite(s_val[i])) {
                continue;
            }
            int32_t b = (int32_t)(s_ts[i] / bucket_min);
            if (b == pending_bucket) {
                /* same bucket: keep the newest sample */
                pending.x = (int32_t)(H_PLOT_X1
                                      + (float)(((int64_t)s_ts[i] - t0)
                                                * H_PLOT_W)
                                      / (float)window_min + 0.5f);
                pending.y = (int32_t)(H_PLOT_Y2
                                       - (s_val[i] - s_ymin)
                                       * (float)H_PLOT_H / yspan + 0.5f);
                if (pending.y < H_PLOT_Y1) {
                    pending.y = H_PLOT_Y1;
                }
                if (pending.y > H_PLOT_Y2) {
                    pending.y = H_PLOT_Y2;
                }
                continue;
            }
            if (have_pt) {
                /* close the previous bucket: append its newest sample */
                if (pending.x >= H_PLOT_X1 && pending.x <= H_PLOT_X2) {
                    s_draw[s_draw_n++] = pending;
                    last_bucket = pending_bucket;
                }
                if (s_draw_n > 0 && b - last_bucket > 1) {
                    /* bucket(s) with no valid sample between two drawn
                     * points -> the sensor was offline there: break the
                     * polyline instead of interpolating a zero-line lie */
                    s_draw[s_draw_n].x = pending.x;
                    s_draw[s_draw_n].y = LV_DRAW_LINE_POINT_NONE;
                    s_draw_n++;
                }
            }
            pending.x = (int32_t)(H_PLOT_X1
                                  + (float)(((int64_t)s_ts[i] - t0)
                                            * H_PLOT_W)
                                  / (float)window_min + 0.5f);
            pending.y = (int32_t)(H_PLOT_Y2
                                   - (s_val[i] - s_ymin)
                                   * (float)H_PLOT_H / yspan + 0.5f);
            if (pending.y < H_PLOT_Y1) {
                pending.y = H_PLOT_Y1;
            }
            if (pending.y > H_PLOT_Y2) {
                pending.y = H_PLOT_Y2;
            }
            pending_bucket = b;
            have_pt = true;
        }
        if (have_pt && s_draw_n < HIST_PTS_MAX
                && pending.x >= H_PLOT_X1 && pending.x <= H_PLOT_X2) {
            s_draw[s_draw_n++] = pending;
        }
    } else {
        s_draw_n = 0;
    }

    /* ---- widget refresh --------------------------------------------
     * One two-line label (Now/Min/Max + Storage). A single text color:
     * the first draft muted line 2 via label recolor codes, but the
     * LVGL 9.6 label draw path does not honor LV_TEXT_FLAG_RECOLOR
     * from the widget (the codes rendered as literal "cac4d0"
     * GLYPHS — caught by the VLM audit), and a second label costs
     * ~360 pool bytes this page does not have. */
    char now_s[24], lo[24], hi[24];
    live_value(s_kind, now_s, sizeof(now_s));
    if (s_valid_n > 0) {
        snprintf(lo, sizeof(lo), meta->live_fmt, (double)vmin);
        snprintf(hi, sizeof(hi), meta->live_fmt, (double)vmax);
    } else {
        snprintf(lo, sizeof(lo), "----");
        snprintf(hi, sizeof(hi), "----");
    }
    char stor[48];
    if (sensor_history_storage_ok()) {
        snprintf(stor, sizeof(stor), "Storage: %s",
                 sensor_history_storage_desc());
    } else {
        snprintf(stor, sizeof(stor), "RAM window only (no SD)");
    }
    lv_label_set_text_fmt(s_read_lbl,
                          "Now %s    Min %s    Max %s\n%s",
                          now_s, lo, hi, stor);

    /* empty-state text (drawn as a task by scr's draw event): friendly
     * two-line message, never a blank box. */
    snprintf(s_empty_txt, sizeof(s_empty_txt),
             "No %s data yet\nreadings appear here as the sensors "
             "collect them", meta->chip);

    lv_obj_invalidate(scr);
}

/* ---- merged M3 choice chips (ONE buttonmatrix) -----------------------
 * Sensor group [CO2..LUX] and range group [24 h|48 h] live in ONE
 * lv_buttonmatrix separated by a HIDDEN 1-unit button (hidden buttons
 * keep their slot in the layout but draw nothing — a clean gap). The
 * two groups are independent, so one_checked is OFF: LVGL toggles the
 * pressed CHECKABLE button's ctrl bit on release, and this page's
 * VALUE_CHANGED handler re-derives the canonical ctrl map (exactly one
 * CHECKED chip per group) via ui_history_select — the state never
 * drifts. One checked button per GROUP is the M3 single-choice idiom. */

static const char *s_chip_map[10] = {
    "CO2", "HR", "TMP", "HUM", "LUX", " ", "24 h", "48 h", ""
};
#define CHIPS_N 8                                  /* incl. separator */
#define CHIPS_SEP 5                                /* hidden gap idx   */
#define CHIPS_RANGE0 6                             /* "24 h" idx       */

static lv_buttonmatrix_ctrl_t s_chip_ctrl[CHIPS_N];

static void mat_style(lv_obj_t *mat)
{
    /* M3 segmented control on the dark surface: transparent track,
     * rounded buttons; CHECKED button = filled primary with dark text
     * (same checked idiom as the picker/OPEN buttons). */
    const ui_palette_t *p = ui_theme_palette();
    lv_obj_set_style_bg_opa(mat, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(mat, 0, 0);
    lv_obj_set_style_pad_all(mat, 0, 0);
    lv_obj_set_style_shadow_width(mat, 0, 0);
    lv_obj_set_style_radius(mat, 0, 0);
    lv_obj_set_style_bg_opa(mat, LV_OPA_TRANSP, LV_PART_ITEMS);
    lv_obj_set_style_border_width(mat, 0, LV_PART_ITEMS);
    lv_obj_set_style_shadow_width(mat, 0, LV_PART_ITEMS);
    lv_obj_set_style_radius(mat, 12, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(mat, p->surface, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(mat, p->primary,
                               LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(mat, p->on_surface, LV_PART_ITEMS);
    lv_obj_set_style_text_color(mat, lv_color_hex(0x131318),
                                LV_PART_ITEMS | LV_STATE_CHECKED);
}

static void chip_mat_cb(lv_event_t *e)
{
    uint32_t id = lv_buttonmatrix_get_selected_button(
        lv_event_get_target(e));
    if (id < CHIPS_SEP) {
        ui_history_select((int)id, (int)s_hours);
    } else if (id >= CHIPS_RANGE0) {
        ui_history_select((int)s_kind,
                          id == CHIPS_RANGE0 ? 24 : 48);
    }
}

/* canonical ctrl map: width-2 checkable chips, hidden 1-unit separator,
 * CHECKED on the active sensor + active range */
static void chip_ctrl_rebuild(void)
{
    for (int i = 0; i < CHIPS_N; i++) {
        s_chip_ctrl[i] = 2 /* width: 2 units */ | LV_BUTTONMATRIX_CTRL_CHECKABLE
                         | LV_BUTTONMATRIX_CTRL_NO_REPEAT;
    }
    s_chip_ctrl[CHIPS_SEP] = 1 /* width: 1 unit */
                             | LV_BUTTONMATRIX_CTRL_HIDDEN;
    s_chip_ctrl[(int)s_kind] |= LV_BUTTONMATRIX_CTRL_CHECKED;
    s_chip_ctrl[CHIPS_RANGE0 + (s_hours == 48 ? 1 : 0)]
        |= LV_BUTTONMATRIX_CTRL_CHECKED;
}

/* ---- custom draw (card + graph) ---------------------------------------
 * Attached to the SCREEN object's LV_EVENT_DRAW_MAIN: the class
 * handler posts the opaque screen bg first, then this cb posts the
 * card + graph tasks, then the children (title/chips/readout) draw on
 * top — so the card sits under its content. Everything is drawn from
 * static state; no pool allocation. */
static void scr_draw_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_DRAW_MAIN) {
        return;
    }
    lv_layer_t *layer = lv_event_get_layer(e);
    const ui_palette_t *p = ui_theme_palette();

    /* M3 card (same geometry the settings panel uses) */
    lv_draw_rect_dsc_t card;
    lv_draw_rect_dsc_init(&card);
    card.base.layer = layer;
    card.bg_color = p->surface;
    card.bg_opa = LV_OPA_COVER;
    card.radius = 24;
    lv_area_t ca = { H_CARD_X1, H_CARD_Y1, H_CARD_X2, H_CARD_Y2 };
    lv_draw_rect(layer, &card, &ca);

    if (!s_has_data) {
        /* empty state: the message is the whole plot area (two lines,
         * centered, muted — the same copy the old label showed) */
        lv_draw_label_dsc_t ed;
        lv_draw_label_dsc_init(&ed);
        ed.base.layer = layer;
        ed.font = &lv_font_montserrat_14;
        ed.color = p->secondary;
        ed.align = LV_TEXT_ALIGN_CENTER;
        ed.text = s_empty_txt;
        lv_area_t ea = { H_PLOT_X1 - 40, H_PLOT_Y1 + H_PLOT_H / 2 - 18,
                         H_PLOT_X2 + 40, H_PLOT_Y1 + H_PLOT_H / 2 + 18 };
        lv_draw_label(layer, &ed, &ea);
        return;
    }

    const hist_kind_meta_t *meta = &s_meta[s_kind];

    /* horizontal gridlines at min / mid / max of the y range */
    lv_draw_rect_dsc_t grid;
    lv_draw_rect_dsc_init(&grid);
    grid.base.layer = layer;
    grid.bg_color = p->secondary;
    grid.bg_opa = LV_OPA_20;
    grid.radius = 0;
    for (int i = 0; i < 3; i++) {
        lv_area_t a = { H_PLOT_X1, H_PLOT_Y1 + i * H_PLOT_H / 2,
                        H_PLOT_X2, H_PLOT_Y1 + i * H_PLOT_H / 2 + 1 };
        lv_draw_rect(layer, &grid, &a);
    }

    /* y-axis labels: max / mid / min, right-aligned in the gutter */
    lv_draw_label_dsc_t yd;
    lv_draw_label_dsc_init(&yd);
    yd.base.layer = layer;
    yd.font = &lv_font_montserrat_14;
    yd.color = p->secondary;
    yd.align = LV_TEXT_ALIGN_RIGHT;
    for (int i = 0; i < 3; i++) {
        float v = s_ymax - (s_ymax - s_ymin) * i / 2.0f;
        char *txt = s_ytxt[i];
        snprintf(txt, 16, meta->axis_fmt, (double)v);
        /* the MIN label sits one line ABOVE the bottom gridline: centered
         * on the bottom edge it collided with the first x-tick "HH:MM"
         * glyph box in the bottom-left corner (VLM + pixel-verified). */
        int32_t y = H_PLOT_Y1 + i * H_PLOT_H / 2;
        if (i == 2) {
            y -= 16;
        }
        lv_area_t a = { H_PAD_L, y - 8, H_PLOT_X1 - 6, y + 8 };
        if (a.y1 < H_CARD_Y1) {
            a.y1 = H_CARD_Y1;
            a.y2 = H_CARD_Y1 + 16;
        }
        yd.text = txt;
        lv_draw_label(layer, &yd, &a);
    }

    /* x-axis labels: 5 ticks across the window, local wall time (the
     * clock's own timezone — pps_time), right tick = now */
    lv_draw_label_dsc_t xd;
    lv_draw_label_dsc_init(&xd);
    xd.base.layer = layer;
    xd.font = &lv_font_montserrat_14;
    xd.color = p->secondary;
    xd.align = LV_TEXT_ALIGN_CENTER;
    time_t tz = clock_time_tz_offset();
    uint32_t now_min = (uint32_t)(clock_time_epoch() / 60);
    uint32_t window_min = s_hours * 60u;
    for (int i = 0; i < 5; i++) {
        int32_t back = (int32_t)(window_min - window_min * i / 4u);
        time_t t = (time_t)((now_min - (uint32_t)back) * 60u)
                   + (time_t)tz;
        struct tm tmv;
        gmtime_r(&t, &tmv);
        char *txt = s_xtxt[i];
        strftime(txt, 8, "%H:%M", &tmv);
        int32_t tick_x = H_PLOT_X1 + H_PLOT_W * i / 4;
        lv_area_t a = { tick_x - 28, H_PLOT_Y2 + 4, tick_x + 28,
                        H_PLOT_Y2 + 22 };
        if (a.x2 > H_CARD_X2 - 8) {
            a.x1 -= a.x2 - (H_CARD_X2 - 8);
            a.x2 = H_CARD_X2 - 8;
        }
        if (a.x1 < H_PAD_L) {
            a.x1 = H_PAD_L;
        }
        xd.text = txt;
        lv_draw_label(layer, &xd, &a);
    }

    /* the polyline itself: one draw task, breaks at gaps (sentinel
     * points are skipped by lv_draw_line's bbox pass and by
     * lv_draw_line_iterate's segment loop — verified against the
     * 9.6.0 source and by the rendered probes) */
    if (s_draw_n >= 2) {
        lv_draw_line_dsc_t line;
        lv_draw_line_dsc_init(&line);
        line.base.layer = layer;
        line.color = p->primary;
        line.width = 2;
        line.round_start = true;
        line.round_end = true;
        line.points = s_draw;
        line.point_cnt = s_draw_n;
        /* p1/p2 are ignored when points are set (lv_draw_line.h) */
        lv_draw_line(layer, &line);
    }
}

/* ---- screen --------------------------------------------------------- */

void ui_history_init(void)
{
    /* Own screen: hidden until ui_history_show() (calendar/settings
     * idiom — the clock-face screen is rebuilt on mode changes and
     * anything parented to it would be deleted). Absolute layout
     * (no flex): the fixed plot geometry doubles as the draw-event
     * coordinate system, and no flex relayout means no grow-descriptor
     * pool allocations for this tree. */
    hist_layout_init();
    scr = lv_obj_create(NULL);
    ui_theme_apply(scr);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(scr, scr_draw_cb, LV_EVENT_DRAW_MAIN, NULL);

    lv_obj_t *title = lv_label_create(scr);
    lv_obj_set_pos(title, H_PAD_L, H_TITLE_Y);
    lv_label_set_text(title, "History");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(title, ui_theme_palette()->primary, 0);

    /* merged choice chips (ONE widget — see the budget comment) */
    chip_ctrl_rebuild();
    s_chip_mat = lv_buttonmatrix_create(scr);
    lv_obj_set_pos(s_chip_mat, H_CHIPS_X, H_CHIPS_Y);
    lv_obj_set_size(s_chip_mat, H_CHIPS_W, H_CHIPS_H);
    lv_buttonmatrix_set_map(s_chip_mat, s_chip_map);
    lv_buttonmatrix_set_ctrl_map(s_chip_mat, s_chip_ctrl);
    mat_style(s_chip_mat);
    lv_obj_add_event_cb(s_chip_mat, chip_mat_cb,
                        LV_EVENT_VALUE_CHANGED, NULL);

    /* readout + storage lines (ONE label — see the budget comment) */
    s_read_lbl = lv_label_create(scr);
    lv_obj_set_pos(s_read_lbl, H_PAD_L, H_READ_Y);
    lv_obj_set_width(s_read_lbl, H_CHIPS_W);
    lv_obj_set_style_text_font(s_read_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_read_lbl,
                                ui_theme_palette()->on_surface, 0);

    reload();

    /* Swipe anywhere on the view cycles to the next one. */
    ui_view_attach_gesture(scr);
}

void ui_history_show(void)
{
    if (scr) {
        /* data may have accumulated since the last visit */
        reload();
        lv_scr_load(scr);
    }
}

/* Select sensor + window from code (sensor_idx == sensor_hist_kind_t
 * order: CO2, HR, TMP, HUM, LUX; hours 24 or 48). The event callbacks
 * route through the same path; the host harness drives its snapshots
 * this way too. */
void ui_history_select(int sensor_idx, int hours)
{
    if (!scr) {
        return;
    }
    if (sensor_idx >= 0 && sensor_idx < (int)SENSOR_HIST_KIND_COUNT) {
        s_kind = (sensor_hist_kind_t)sensor_idx;
    }
    if (hours == 24 || hours == 48) {
        s_hours = (uint32_t)hours;
    }
    /* canonical chip state (one CHECKED per group) */
    chip_ctrl_rebuild();
    lv_buttonmatrix_set_ctrl_map(s_chip_mat, s_chip_ctrl);

    reload();
}
