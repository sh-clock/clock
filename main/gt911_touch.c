/*
 * gt911_touch.c — GT911 capacitive touch driver as an LVGL pointer
 * indev (real-hw path). The chip sits on the shared I2C0 bus behind
 * the Waveshare 4.3-DSI-TOUCH-A FPC; we poll the status register at
 * 20 Hz (no INT pin wired on the WT99 board in this build — the pin
 * map has no touch-int entry, so polling is the honest choice).
 *
 * Register conventions per the GT911 datasheet (and verified against
 * espressif/esp_lcd_touch_gt911 v1.2.2):
 *   - status 0x814E: bit7 buffer-ready, bit3..0 point count
 *     (bit4 = key event on key-panel variants; unused here)
 *   - point data from 0x814F, 8 bytes/point, LITTLE-endian 16-bit
 *     (esp_lcd_touch_gt911 + Linux goodix.c): +0 track id,
 *     +1..2 X, +3..4 Y, +5..6 size
 *   - the host ACKs a read by writing 0 back to 0x814E
 *   - I2C addr 0x5D (INT low at reset) or 0x14 (INT high)
 *
 * The raw points are in NATIVE scan space (max ~480 x ~800 portrait;
 * with the landscape_doc timing profile, CONFIG_CLOCK_DSI_TIMING_
 * LANDSCAPE_DOC, the panel is driven in its native 800x480 landscape
 * scan instead and the raw space is ~800 x ~480). The transform to
 * the 800x480 landscape logical canvas is documented in gt911.h and
 * implemented once in gt911_touch_map() — it follows the same
 * CLOCK_DSI_TIMING choice as the display timing in display_p4.inc.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>
#include <esp_check.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/i2c_master.h>

#include "gt911.h"
#include "sensor_hal.h"
#include "display.h"

static const char *TAG = "gt911";

#if CONFIG_IDF_TARGET_ESP32P4 && !CONFIG_CLOCK_SENSOR_SIM

/* ---------------- state ------------------------------------------------ */

static i2c_master_dev_handle_t s_dev;
static i2c_master_bus_handle_t s_bus;   /* bus behind s_dev (re-probe) */
static uint8_t s_addr;                  /* address s_dev is bound to */
static bool s_ready;                 /* chip found + poll task running */
static gt911_sample_t s_sample;      /* last mapped sample */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

/* Hang detection (gt911_poll_task): consecutive failed status reads
 * and the stamp of the last error log (rate limit for re-logs). */
static int s_err_streak;
static int64_t s_err_log_us;

/* ---------------- raw <-> logical transform --------------------------- */

void gt911_touch_map(int32_t raw_x, int32_t raw_y,
                     int32_t *logical_x, int32_t *logical_y)
{
#if CONFIG_CLOCK_DSI_TIMING_LANDSCAPE_DOC
    /* landscape_doc: the panel is driven in its NATIVE 800x480
     * landscape scan with NO LVGL rotation (display_p4.inc), so the
     * logical canvas IS the native scan and raw points map 1:1
     * (derivation + RPi-overlay evidence in gt911.h). */
    int32_t lx = raw_x;
    int32_t ly = raw_y;
#else
    /* Native portrait (raw_x in 0..479, raw_y in 0..799) -> logical
     * landscape. Derived in gt911.h from the display rotation
     * (LVGL ROTATION_90 == swap_xy+mirror_y intent in display_p4.inc):
     * the display maps logical (x,y) onto the native scan at
     * (X,Y) = (y, 799-x); inverting that for a touch at native
     * (X,Y) gives y = X and x = 799 - Y: */
    int32_t lx = (GT911_LOGICAL_W - 1) - raw_y;
    int32_t ly = raw_x;
#endif
    if (lx < 0) { lx = 0; }
    if (lx > GT911_LOGICAL_W - 1) { lx = GT911_LOGICAL_W - 1; }
    if (ly < 0) { ly = 0; }
    if (ly > GT911_LOGICAL_H - 1) { ly = GT911_LOGICAL_H - 1; }
    *logical_x = lx;
    *logical_y = ly;
}

void gt911_get_sample(gt911_sample_t *out)
{
    if (!out) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    *out = s_sample;
    portEXIT_CRITICAL(&s_lock);
}

void gt911_inject_sample(const gt911_sample_t *in)
{
    if (!in) {
        return;
    }
    gt911_sample_t s = *in;
    if (s.x < 0) { s.x = 0; }
    if (s.x > GT911_LOGICAL_W - 1) { s.x = GT911_LOGICAL_W - 1; }
    if (s.y < 0) { s.y = 0; }
    if (s.y > GT911_LOGICAL_H - 1) { s.y = GT911_LOGICAL_H - 1; }
    portENTER_CRITICAL(&s_lock);
    s_sample = s;
    portEXIT_CRITICAL(&s_lock);
}

bool gt911_ready(void)
{
    return s_ready;
}

/* ---------------- i2c helpers ------------------------------------------ */

static esp_err_t gt911_read(uint16_t reg, uint8_t *data, size_t len)
{
    uint8_t reg_be[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };
    return i2c_master_transmit_receive(s_dev, reg_be, 2, data, len, 100);
}

static esp_err_t gt911_write(uint16_t reg, uint8_t val)
{
    uint8_t buf[3] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF), val };
    return i2c_master_transmit(s_dev, buf, 3, 100);
}

/* Mid-run recovery probe: both documented addresses, 0x5D then 0x14
 * (same order as init) — a probe transaction also nudges a wedged bus.
 * Returns the address that answered (0 if none): the chip CAN come back
 * on the OTHER address than the one s_dev is bound to, and the caller
 * must then rebind the i2c device (see gt911_rebind) — otherwise polls
 * keep hitting a dead address while the log claims recovery. */
static uint8_t gt911_reprobe(void)
{
    static const uint8_t addrs[2] = { GT911_I2C_ADDR_PRIMARY,
                                      GT911_I2C_ADDR_BACKUP };
    for (size_t i = 0; i < sizeof(addrs); i++) {
        if (i2c_master_probe(s_bus, addrs[i], 100) == ESP_OK) {
            ESP_LOGI(TAG, "GT911 answers a re-probe at 0x%02X", addrs[i]);
            return addrs[i];
        }
    }
    return 0;
}

/* Re-bind the polling device when the chip answers at an address other
 * than s_dev's: remove the stale device and add a fresh one at the new
 * address, reusing the exact i2c_device_config_t pattern from
 * gt911_init (IDF 6.1.1 i2c_master.h:
 *   esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t handle);
 *   esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus_handle,
 *       const i2c_device_config_t *dev_config,
 *       i2c_master_dev_handle_t *ret_handle);
 * where i2c_device_config_t carries dev_addr_length / device_address /
 * scl_speed_hz). Only the poll task touches s_dev after init, so this
 * is single-threaded; the LVGL indev reads s_sample, not s_dev. */
static void gt911_rebind(uint8_t addr)
{
    /* s_dev can be NULL here: a previously failed add_device leaves
     * s_dev NULL with a stale s_addr, and both the early-out and the
     * rm_device below used to assume a live binding — wedging
     * recovery until reboot. */
    if (s_dev && addr == s_addr) {
        return;   /* already bound where the chip answers */
    }
    uint8_t old = s_addr;
    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = SENSOR_HAL_I2C_FREQ,   /* 100 kHz shared bus */
    };
    if (s_dev && i2c_master_bus_rm_device(s_dev) != ESP_OK) {
        ESP_LOGE(TAG, "rm i2c device (0x%02X) failed", old);
        return;   /* keep the old binding; next re-probe retries */
    }
    s_dev = NULL;
    esp_err_t err = i2c_master_bus_add_device(s_bus, &dc, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "add i2c device at 0x%02X failed (0x%x)", addr, err);
        return;   /* reads fail harmlessly; next re-probe retries */
    }
    s_addr = addr;
    ESP_LOGI(TAG, "GT911 re-bound 0x%02X -> 0x%02X", old, addr);
}

/* ---------------- 20 Hz polling task ----------------------------------- */

/* Hang/disconnect thresholds (honest reporting): 10 consecutive failed
 * status reads (~0.5 s at 20 Hz) release the sample; 200 (~10 s) log
 * an error and re-probe both addresses, re-logging at most every 10 s. */
#define GT911_ERR_RELEASE  10
#define GT911_ERR_REPROBE  200
#define GT911_RELOG_US     (10LL * 1000000LL)

static void gt911_poll_task(void *arg)
{
    (void)arg;
    const TickType_t period = pdMS_TO_TICKS(50);   /* 20 Hz */
    TickType_t wake = xTaskGetTickCount();
    while (1) {
        uint8_t status = 0;
        esp_err_t err = gt911_read(GT911_REG_STATUS, &status, 1);
        if (err != ESP_OK) {
            /* Chip not answering. Keep the last sample for the first
             * blips (transient contention on the shared I2C0 bus);
             * after 10 consecutive errors release it — LVGL must
             * never see a stuck press — and after 200 (~10 s) log +
             * re-probe, re-logging at most every 10 s. */
            if (s_err_streak < 100000) {   /* saturate: only 10/200 matter */
                s_err_streak++;
            }
            if (s_err_streak == GT911_ERR_RELEASE) {
                portENTER_CRITICAL(&s_lock);
                s_sample.pressed = false;
                s_sample.points = 0;
                portEXIT_CRITICAL(&s_lock);
            }
            if (s_err_streak >= GT911_ERR_REPROBE &&
                esp_timer_get_time() - s_err_log_us >= GT911_RELOG_US) {
                s_err_log_us = esp_timer_get_time();
                ESP_LOGE(TAG, "%d consecutive status-read errors — "
                         "re-probing 0x%02X/0x%02X", s_err_streak,
                         GT911_I2C_ADDR_PRIMARY, GT911_I2C_ADDR_BACKUP);
                uint8_t hit = gt911_reprobe();
                if (hit) {
                    gt911_rebind(hit);   /* chip may answer at 0x14 */
                    s_err_streak = 0;    /* answered: bound + recovering */
                }
                /* still silent: keep polling (cheap), re-log in 10 s */
            }
        } else if (status & 0x80) {
            s_err_streak = 0;
            uint8_t n = status & 0x0F;   /* bits 3..0 = point count */
            if (n > GT911_MAX_POINTS) {
                n = GT911_MAX_POINTS;    /* clamp garbage counts */
            }
            if (n > 0) {
                uint8_t pts[GT911_MAX_POINTS * 8];
                if (gt911_read(GT911_REG_POINT_DATA, pts,
                              (size_t)n * 8) == ESP_OK) {
                    /* Point 0 only: LVGL pointer indev is single-touch.
                     * Point record (LE16 fields per esp_lcd_touch_gt911
                     * + Linux goodix.c): +0 track id, +1 X lo, +2 X hi,
                     * +3 Y lo, +4 Y hi, +5/+6 size. */
                    int32_t raw_x = (int32_t)((pts[2] << 8) | pts[1]);
                    int32_t raw_y = (int32_t)((pts[4] << 8) | pts[3]);
                    int32_t lx, ly;
                    gt911_touch_map(raw_x, raw_y, &lx, &ly);
                    portENTER_CRITICAL(&s_lock);
                    s_sample.x = lx;
                    s_sample.y = ly;
                    s_sample.pressed = true;
                    s_sample.points = n;
                    portEXIT_CRITICAL(&s_lock);
                }
            } else {
                portENTER_CRITICAL(&s_lock);
                s_sample.pressed = false;
                s_sample.points = 0;
                portEXIT_CRITICAL(&s_lock);
            }
            /* Ack the frame: clear the status register (datasheet). */
            gt911_write(GT911_REG_STATUS, 0);
        } else {
            /* chip answered, no touch pending: plain release */
            s_err_streak = 0;
            portENTER_CRITICAL(&s_lock);
            s_sample.pressed = false;
            s_sample.points = 0;
            portEXIT_CRITICAL(&s_lock);
        }
        vTaskDelayUntil(&wake, period);
    }
}

/* ---------------- LVGL indev ------------------------------------------- */

static void gt911_indev_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    gt911_sample_t s;
    gt911_get_sample(&s);
    data->point.x = s.x;
    data->point.y = s.y;
    data->state = s.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

/* ---------------- init -------------------------------------------------- */

static bool gt911_self_check(void)
{
    /* Four native corners must map onto the four logical corners in
     * the 90deg-CW pairing derived in gt911.h; else abort (the exact
     * transform would silently point at wrong pixels). */
    static const int32_t nat[4][2] = {
        {0, 0}, {GT911_NATIVE_W - 1, 0}, {0, GT911_NATIVE_H - 1},
        {GT911_NATIVE_W - 1, GT911_NATIVE_H - 1},
    };
#if CONFIG_CLOCK_DSI_TIMING_LANDSCAPE_DOC
    /* landscape_doc: identity — every native corner maps onto itself
     * (native scan == logical canvas; derivation in gt911.h). */
    static const int32_t want[4][2] = {
        {0, 0}, {GT911_LOGICAL_W - 1, 0}, {0, GT911_LOGICAL_H - 1},
        {GT911_LOGICAL_W - 1, GT911_LOGICAL_H - 1},
    };
#else
    /* map: lx = (W-1)-raw_y, ly = raw_x — want-table must MATCH the map
     * (the old one contradicted it; init always failed on hw). */
    static const int32_t want[4][2] = {
        {GT911_LOGICAL_W - 1, 0}, {GT911_LOGICAL_W - 1, GT911_LOGICAL_H - 1},
        {0, 0}, {0, GT911_LOGICAL_H - 1},
    };
#endif
    for (int i = 0; i < 4; i++) {
        int32_t lx, ly;
        gt911_touch_map(nat[i][0], nat[i][1], &lx, &ly);
        if (lx != want[i][0] || ly != want[i][1]) {
            ESP_LOGE(TAG, "transform self-check FAILED at corner %d: "
                     "raw(%d,%d)->(%d,%d) want(%d,%d)", i,
                     nat[i][0], nat[i][1], lx, ly, want[i][0], want[i][1]);
            return false;
        }
    }
    return true;
}

esp_err_t gt911_init(void *bus)
{
    if (!bus) {
        return ESP_ERR_INVALID_ARG;
    }
    s_bus = (i2c_master_bus_handle_t)bus;   /* for mid-run re-probe */
    if (!gt911_self_check()) {
        return ESP_FAIL;
    }

    /* Probe both documented addresses: 0x5D primary, 0x14 backup. */
    static const uint8_t addrs[2] = { GT911_I2C_ADDR_PRIMARY,
                                      GT911_I2C_ADDR_BACKUP };
    uint8_t found = 0;
    for (size_t i = 0; i < sizeof(addrs); i++) {
        if (i2c_master_probe((i2c_master_bus_handle_t)bus, addrs[i], 100)
                == ESP_OK) {
            found = addrs[i];
            break;
        }
    }
    if (!found) {
        ESP_LOGW(TAG, "no GT911 at 0x5D/0x14 — touch disabled");
        return ESP_ERR_NOT_FOUND;
    }

    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = found,
        .scl_speed_hz = SENSOR_HAL_I2C_FREQ,   /* 100 kHz shared bus */
    };
    esp_err_t err = i2c_master_bus_add_device(
        (i2c_master_bus_handle_t)bus, &dc, &s_dev);
    ESP_RETURN_ON_ERROR(err, TAG, "add i2c device");
    s_addr = found;   /* remembered for mid-run rebind on addr change */

    /* Honest identity check: product id "911" / "9147" family. */
    uint8_t id[4] = { 0 };
    gt911_read(GT911_REG_PRODUCT_ID, id, 3);
    id[3] = 0;
    ESP_LOGI(TAG, "GT911 at 0x%02X, product id '%s'", found, (char *)id);

    memset(&s_sample, 0, sizeof(s_sample));

    if (xTaskCreate(gt911_poll_task, "gt911", 4096, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    /* LVGL pointer indev on the active display. display.c owns the
     * lock; created there? No — created here, under the lock, since
     * this runs from display_p4_init()'s caller context (before the
     * LVGL pump starts touching objects). */
    display_lock();
    lv_indev_t *indev = lv_indev_create();
    if (indev) {
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, gt911_indev_read);
        lv_indev_set_display(indev, lv_display_get_default());
    }
    display_unlock();
    if (!indev) {
        return ESP_FAIL;
    }

    s_ready = true;
    ESP_LOGI(TAG, "GT911 touch indev up (20 Hz poll, addr 0x%02X)", found);
    return ESP_OK;
}

#else /* sim / non-P4: the transform + sample API still compiles so the
       * sim touch source and host tests use the ONE mapping. */

void gt911_touch_map(int32_t raw_x, int32_t raw_y,
                     int32_t *logical_x, int32_t *logical_y)
{
    /* Same transform as the hw branch (see above) — ONE mapping per
     * CLOCK_DSI_TIMING profile is shared by hw indev, sim indev and
     * host tests. */
#if CONFIG_CLOCK_DSI_TIMING_LANDSCAPE_DOC
    int32_t lx = raw_x;
    int32_t ly = raw_y;
#else
    int32_t lx = (GT911_LOGICAL_W - 1) - raw_y;
    int32_t ly = raw_x;
#endif
    if (lx < 0) { lx = 0; }
    if (lx > GT911_LOGICAL_W - 1) { lx = GT911_LOGICAL_W - 1; }
    if (ly < 0) { ly = 0; }
    if (ly > GT911_LOGICAL_H - 1) { ly = GT911_LOGICAL_H - 1; }
    *logical_x = lx;
    *logical_y = ly;
}

/* MUST carry portMUX_INITIALIZER_UNLOCKED: on IDF v6.1.1 a zeroed
 * spinlock is neither free (0xB33FFFFF) nor a valid owner, so the
 * first portENTER_CRITICAL spins forever — found via QEMU+GDB: the
 * LVGL pump wedged here on its first touch indev read, starving
 * app_main (display mutex held). The P4 branch (line 46) was already
 * initialized correctly. */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static gt911_sample_t s_sample;

void gt911_get_sample(gt911_sample_t *out)
{
    if (!out) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    *out = s_sample;
    portEXIT_CRITICAL(&s_lock);
}

void gt911_inject_sample(const gt911_sample_t *in)
{
    if (!in) {
        return;
    }
    gt911_sample_t s = *in;
    if (s.x < 0) { s.x = 0; }
    if (s.x > GT911_LOGICAL_W - 1) { s.x = GT911_LOGICAL_W - 1; }
    if (s.y < 0) { s.y = 0; }
    if (s.y > GT911_LOGICAL_H - 1) { s.y = GT911_LOGICAL_H - 1; }
    portENTER_CRITICAL(&s_lock);
    s_sample = s;
    portEXIT_CRITICAL(&s_lock);
}

bool gt911_ready(void)
{
    return false;   /* sim: the sim touch source drives the indev */
}

#endif
