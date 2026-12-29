#pragma once
/*
 * gt911.h — GT911 capacitive touch (Waveshare 4.3-DSI-TOUCH-A FPC) as an
 * LVGL pointer indev, on the shared I2C0 bus (IO16 SDA / IO17 SCL,
 * 100 kHz).
 *
 * I2C addresses (GT911 datasheet): 0x5D (INT=0 at reset) or 0x14
 * (INT=1 at reset). We probe 0x5D first, then 0x14 — both documented
 * because the panel FPC routes INT/RST loosely (no GPIO control from the
 * P4 in this build: pure polling, no INT pin wired, addr follows
 * whatever the FPC strap produced).
 *
 * COORDINATE TRANSFORM (portrait-native touch -> landscape app canvas):
 * The panel is 480x800 PORTRAIT-native; the clock is mounted
 * HORIZONTALLY so the app logical canvas is 800x480 LANDSCAPE. The
 * real-hw P4 display path creates the LVGL display at the native
 * portrait scan and then applies lv_display_set_rotation(
 * LV_DISPLAY_ROTATION_90) — the LVGL equivalent of the esp_lcd
 * swap_xy=true + mirror_y=true flag pair in display_p4.inc (that flag
 * pair == 90-deg rotation in the MADCTL/MV+MY convention).
 *
 * With LV_DISPLAY_ROTATION_90 the flush path (esp_lvgl_port 2.9.3
 * lvgl_port_rotate_area, identical to LVGL lv_display_rotate_area)
 * maps every logical pixel (x,y) onto the native scan at
 *
 *   native (X, Y) = (y, VRES-1-x)   with VRES=800 (native vertical)
 *
 * Corner check: logical (0,0) [top-left, landscape] -> native (0,799)
 * [bottom of the portrait scan]; logical (799,0) -> native (0,0)
 * [top of the portrait scan]. The logical landscape canvas is the
 * portrait glass rotated 90 deg.
 *
 * The GT911 reports points in NATIVE panel space (raw_x in 0..479,
 * raw_y in 0..799). Inverting the display mapping for a touch at
 * native (X,Y) so it hits the logical pixel the user SEES there:
 *   from X = y            =>  logical_y = raw_x
 *   from Y = 799 - x      =>  logical_x = 799 - raw_y
 *
 * The implemented mapping (ONE shared mapping — hw indev, sim indev
 * and host tests all use gt911_touch_map):
 *
 *   logical_x = 799 - raw_y   (0..799, clamped)
 *   logical_y = raw_x        (0..479, clamped)
 *
 * and it is validated by a runtime self-check in gt911_init() that
 * feeds the four native corners through gt911_touch_map() and
 * requires exactly this pairing: native(0,0)->logical(799,0),
 * native(479,0)->logical(799,479), native(0,799)->logical(0,0),
 * native(479,799)->logical(0,479) — a mismatch aborts init so a
 * mis-mapping can never ship silently.
 *
 * LANDSCAPE_DOC VARIANT (CONFIG_CLOCK_DSI_TIMING_LANDSCAPE_DOC, see
 * display_p4.inc): the documented Waveshare timing drives the panel
 * in its native LANDSCAPE 800x480 scan with NO LVGL rotation — the
 * display_p4.inc path creates the LVGL display directly at 800x480,
 * rotation 0. The logical canvas IS the native scan, and the GT911
 * raw points are already in that space (Raspberry Pi evidence: the
 * vc4-kms-dsi-waveshare-800x480 overlay drives exactly this timing
 * and its touch works 1:1 in the panel's native orientation) — so
 * the mapping is the IDENTITY:
 *
 *   logical_x = raw_x        (0..799, clamped)
 *   logical_y = raw_y        (0..479, clamped)
 *
 * and the runtime self-check pairs every native corner 1:1
 * (native(0,0)->logical(0,0) ... native(799,479)->logical(799,479)).
 * The two variants share ONE mapping per build (the same transform is
 * compiled into the hw poll path and the sim path of gt911_touch.c).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>
#include <lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

/* GT911 I2C addresses (7-bit): primary strap and its backup. */
#define GT911_I2C_ADDR_PRIMARY   0x5D
#define GT911_I2C_ADDR_BACKUP    0x14

/* GT911 register map (datasheet conventions, verified against the
 * espressif/esp_lcd_touch_gt911 v1.2.2 driver):
 *   0x814E status: bit7=buffer ready, bit6=overflow, bit5..4=proximity,
 *                  bit4=key event, bit3..0=number of points
 *   0x814F.. point data, 8 bytes per point, LITTLE-endian 16-bit fields
 *                  (esp_lcd_touch_gt911 + Linux goodix.c): +0 track id,
 *                  +1..2 X, +3..4 Y, +5..6 size/strength, +7 reserved.
 *                  (Register ADDRESSES are BE; the point fields are LE.)
 *   Reading the point data is acknowledged by writing 0 to 0x814E. */
#define GT911_REG_STATUS        0x814E
#define GT911_REG_POINT_DATA    0x814F
#define GT911_REG_PRODUCT_ID    0x8140
#define GT911_MAX_POINTS        5

/* Raw -> logical transform constants (see the derivation above). */
#define GT911_LOGICAL_W         800     /* landscape app canvas */
#define GT911_LOGICAL_H         480
#if CONFIG_CLOCK_DSI_TIMING_LANDSCAPE_DOC
#define GT911_NATIVE_W          800     /* native landscape glass scan */
#define GT911_NATIVE_H          480
#else
#define GT911_NATIVE_W          480     /* portrait glass scan */
#define GT911_NATIVE_H          800
#endif

/* One touch sample in LOGICAL coordinates (what the indev consumes). */
typedef struct {
    int32_t x;              /* logical x, 0..799 (clamped) */
    int32_t y;              /* logical y, 0..479 (clamped) */
    bool    pressed;        /* at least one contact */
    uint8_t points;         /* contact count (1..5, 0=released) */
} gt911_sample_t;

/**
 * @brief Init the GT911 on the already-running shared I2C bus.
 *
 * Probes 0x5D then 0x14, reads the product id for an honest log,
 * validates the coordinate self-check, and starts the 20 Hz polling
 * task. Safe to call once after sensors_hw_init(); display init must
 * have happened (the indev is created against the active display).
 *
 * @param bus handle from sensors_i2c_bus() (i2c_master_bus_handle_t),
 *            or NULL to build the bus here (standalone bring-up).
 * @return ESP_OK, ESP_ERR_NOT_FOUND (no controller ACKed), or an
 *         i2c/param error.
 */
esp_err_t gt911_init(void *bus);

/** Map a native-portrait touch point to the logical landscape canvas.
 *  Exposed for tests + the sim path so both use ONE transform. */
void gt911_touch_map(int32_t raw_x, int32_t raw_y,
                     int32_t *logical_x, int32_t *logical_y);

/** Latest sample (thread-safe snapshot); used by the LVGL read cb. */
void gt911_get_sample(gt911_sample_t *out);

/** Inject a sample — the SIM touch source (QEMU/harness) calls this
 *  with logical coordinates already mapped; hw builds never do. */
void gt911_inject_sample(const gt911_sample_t *in);

/** True when the polling task is running and the chip answered. */
bool gt911_ready(void);

#ifdef __cplusplus
}
#endif
