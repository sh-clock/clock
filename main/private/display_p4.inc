/*
 * display_p4.inc — real ST7701S 4.3" DSI panel bring-up (Waveshare
 * 4.3inch-DSI-Touch-A: RGB888, 2 data lanes, GT911 touch on
 * I2C through the FPC). Included from display.c only on the real-hw
 * P4 build (not the sim path).
 *
 * API per IDF v6.1.1 esp_lcd_mipi_dsi.h + esp_lcd_st7701 v2.0.3:
 *   bus:  esp_lcd_dsi_bus_config_t {bus_id, num_data_lanes, phy_clk_src,
 *          lane_bit_rate_mbps, flags}
 *   io:   esp_lcd_dbi_io_config_t {virtual_channel, lcd_cmd_bits,
 *          lcd_param_bits}
 *   dpi:  esp_lcd_dpi_panel_config_t {virtual_channel, dpi_clk_src,
 *          dpi_clock_freq_mhz (FLOAT in v6.1.1 — fractional MHz ok),
 *          in/out_color_format, num_fbs, video_burst_type,
 *          video_timing, flags}
 *   st7701: vendor_config->mipi_config {dsi_bus, dpi_config}, flags.
 *          use_mipi_interface = 1
 *   (Component verified: it takes the panel geometry ENTIRELY from the
 *   caller's dpi_config — its default init table has no
 *   resolution-specific commands, and ST7701_PANEL_BUS_DSI_2CH_CONFIG()
 *   defaults to 2 lanes @ 500 Mbps. So any h/v size + porch shape is
 *   expressible; no portrait assumption in the component.)
 *
 * TIMING PROFILES — compile-time choice CLOCK_DSI_TIMING (Kconfig,
 * menu "Clock configuration"):
 *
 *   portrait_fast (DEFAULT) — 480x800 PORTRAIT scan, 2 lanes @
 *     480 Mbps, DPI clock 24 MHz, all porches 8,
 *     NON_BURST_WITH_SYNC_EVENTS => 504*824 total = ~57.8 Hz. This is
 *     the hand-rolled bring-up timing this repo has always shipped;
 *     the ST7701S is porch-tolerant so it is expected to sync, but it
 *     is NOT the panel's characterized timing. LVGL is created at the
 *     native 480x800 scan and rotated 90 deg (lv_display_set_rotation)
 *     to the 800x480 landscape app canvas; the GT911 transform
 *     (gt911.h) is derived from that rotation.
 *
 *   landscape_doc — the panel's DOCUMENTED native timing, from the
 *     Raspberry Pi overlay vc4-kms-dsi-waveshare-800x480-overlay.dts:
 *     https://github.com/raspberrypi/linux/blob/rpi-6.6.y/arch/arm/
 *     boot/dts/overlays/vc4-kms-dsi-waveshare-800x480-overlay.dts
 *     (verified in-tree: clock-frequency 27777000, hactive 800,
 *     hfront-porch 59, hsync-len 2, hback-porch 45, vactive 480,
 *     vfront-porch 7, vsync-len 2, vback-porch 22, RGB888,
 *     MODE_VIDEO). We request 27.778 MHz (float) so the refresh is
 *     906*511 total @ exactly 60.0 Hz; 2 lanes @ 500 Mbps (the
 *     component's 2-lane default; payload need is only 24 bpp *
 *     27.778 MHz / 2 lanes = 333 Mbps). NO LVGL rotation: the app
 *     canvas is the native 800x480 scan directly, and the GT911
 *     transform becomes the identity (see gt911.h).
 *
 *   BRING-UP PROCEDURE (hardware fallback): if the DEFAULT build shows
 *   DSI sync artifacts on the panel (white screen, rolling/shifted
 *   image, or blank with backlight on), switch to the characterized
 *   timing and reflash:
 *     1. idf.py menuconfig
 *          -> "Clock configuration"
 *          -> "DSI panel timing profile (Waveshare 4.3-DSI-TOUCH-A)"
 *          -> "landscape_doc (documented 800x480 scan, 60 Hz)"
 *        (or append CONFIG_CLOCK_DSI_TIMING_LANDSCAPE_DOC=y to
 *        sdkconfig.p4)
 *     2. idf.py -B build-esp32p4-p4 -DSDKCONFIG=sdkconfig.p4 \
 *          -DSDKCONFIG_DEFAULTS="sdkconfig.p4;sdkconfig.sim" build
 *     3. idf.py -B build-esp32p4-p4 -p <PORT> flash monitor
 *   The GT911 touch transform follows the same Kconfig choice
 *   automatically (gt911_touch.c) — no other file differs between the
 *   two profiles; the app always sees the same 800x480 logical canvas.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_lcd_mipi_dsi.h>
#include <esp_lcd_st7701.h>
#include <driver/ledc.h>
#include <esp_lvgl_port.h>
#include "sensor_hal.h"

/* Lane count is 2 in BOTH timing profiles (see the TIMING PROFILES
 * block at the top of this file). */
#define P4_LCD_MIPI_LANE_NUM 2

#if CONFIG_CLOCK_DSI_TIMING_LANDSCAPE_DOC
/* landscape_doc: documented Waveshare 800x480 landscape scan @ 60 Hz. */
#define P4_LCD_H_RES 800
#define P4_LCD_V_RES 480
#define P4_LCD_LANE_BIT_RATE_MBPS 500
#define P4_LCD_DPI_CLK_MBPS 27.778f
#else
/* portrait_fast (default): hand-rolled 480x800 portrait scan. */
#define P4_LCD_H_RES 480
#define P4_LCD_V_RES 800
#define P4_LCD_LANE_BIT_RATE_MBPS 480
#define P4_LCD_DPI_CLK_MBPS 24
#endif

static esp_lcd_panel_handle_t s_p4_panel;
static bool s_p4_inited;

esp_err_t display_p4_init(void)
{
    esp_lcd_dsi_bus_handle_t bus = NULL;
    const esp_lcd_dsi_bus_config_t buscfg = {
        .bus_id = 0,
        .num_data_lanes = P4_LCD_MIPI_LANE_NUM,
        .phy_clk_src = MIPI_DSI_PHY_CLK_SRC_DEFAULT,
        .lane_bit_rate_mbps = P4_LCD_LANE_BIT_RATE_MBPS,
        .flags = { .clock_lane_force_hs = 0 },
    };
    esp_err_t err = esp_lcd_new_dsi_bus(&buscfg, &bus);
    if (err != ESP_OK) {
        return err;
    }

    esp_lcd_panel_io_handle_t io = NULL;
    const esp_lcd_dbi_io_config_t iocfg = {
        .virtual_channel = 0,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    err = esp_lcd_new_panel_io_dbi(bus, &iocfg, &io);
    if (err != ESP_OK) {
        return err;
    }

#if CONFIG_CLOCK_DSI_TIMING_LANDSCAPE_DOC
    /* DPI timing (landscape_doc): the DOCUMENTED Waveshare timing
     * (RPi overlay vc4-kms-dsi-waveshare-800x480-overlay.dts — see
     * the TIMING PROFILES block at the top of this file): 800x480
     * landscape scan, hfp 59 / hsync 2 / hbp 45, vfp 7 / vsync 2 /
     * vbp 22, pixel clock 27.778 MHz (the overlay says 27777000 Hz =
     * 59.999 Hz; 27.778 MHz gives exactly 60.000 Hz) =>
     * 906*511 total, 60.0 Hz. */
    static const esp_lcd_dpi_panel_config_t dpi = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_PLL_F240M,
        .dpi_clock_freq_mhz = P4_LCD_DPI_CLK_MBPS,
        .in_color_format = LCD_COLOR_FMT_RGB888,
        .out_color_format = LCD_COLOR_FMT_RGB888,
        .num_fbs = 1,
        .video_burst_type = MIPI_DSI_VIDEO_NON_BURST_WITH_SYNC_EVENTS,
        .video_timing = {
            .h_size = P4_LCD_H_RES,
            .v_size = P4_LCD_V_RES,
            .hsync_pulse_width = 2,
            .hsync_back_porch = 45,
            .hsync_front_porch = 59,
            .vsync_pulse_width = 2,
            .vsync_back_porch = 22,
            .vsync_front_porch = 7,
        },
        .flags = { .disable_lp = 0, .disable_frame_ack = 0 },
    };
#else
    /* DPI timing (portrait_fast, default): 480x800 panel (ST7701S
     * datasheet typical for 4.3" portrait panels; porch values are
     * conservative panel-safe). */
    static const esp_lcd_dpi_panel_config_t dpi = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_PLL_F240M,
        .dpi_clock_freq_mhz = P4_LCD_DPI_CLK_MBPS,
        .in_color_format = LCD_COLOR_FMT_RGB888,
        .out_color_format = LCD_COLOR_FMT_RGB888,
        .num_fbs = 1,
        .video_burst_type = MIPI_DSI_VIDEO_NON_BURST_WITH_SYNC_EVENTS,
        .video_timing = {
            .h_size = P4_LCD_H_RES,
            .v_size = P4_LCD_V_RES,
            .hsync_pulse_width = 8,
            .hsync_back_porch = 8,
            .hsync_front_porch = 8,
            .vsync_pulse_width = 8,
            .vsync_back_porch = 8,
            .vsync_front_porch = 8,
        },
        .flags = { .disable_lp = 0, .disable_frame_ack = 0 },
    };
#endif
    static st7701_vendor_config_t vendor = { 0 };
    vendor.mipi_config.dsi_bus = bus;
    vendor.mipi_config.dpi_config = &dpi;
    vendor.flags.use_mipi_interface = 1;

    const esp_lcd_panel_dev_config_t devcfg = {
        .bits_per_pixel = 24,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .data_endian = LCD_RGB_DATA_ENDIAN_BIG,
        .reset_gpio_num = -1,
        .vendor_config = &vendor,
    };
    err = esp_lcd_new_panel_st7701(io, &devcfg, &s_p4_panel);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_lcd_panel_reset(s_p4_panel);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_lcd_panel_init(s_p4_panel);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_lcd_panel_disp_on_off(s_p4_panel, true);
    if (err != ESP_OK) {
        return err;
    }

    /* Backlight PWM (WT99 P4: BL on a PWM-capable pin; LEDC 5 kHz). */
    const ledc_timer_config_t tim = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_12_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&tim);
    const ledc_channel_config_t bl = {
        .gpio_num = SENSOR_HAL_BACKLIGHT_PIN,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 4095,
        .hpoint = 0,
        .flags = { .output_invert = 0 },
    };
    ledc_channel_config(&bl);

    /* LVGL via esp_lvgl_port bound to the DPI panel. */
    const lvgl_port_cfg_t lvgl_cfg = {
        .task_priority = 4,
        .task_stack = 8192,
        .task_affinity = -1,
        .task_max_sleep_ms = 500,
        .task_stack_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT,
        .timer_period_ms = 10,
    };
    err = lvgl_port_init(&lvgl_cfg);
    if (err != ESP_OK) {
        return err;
    }
    /* Port lock is live from here on: lvgl_port_init created the LVGL
     * task and the mutex it serializes on. Before this point
     * display_lock() (which delegates to lvgl_port_lock on this
     * build) stays a guarded no-op — a display_init that fails earlier
     * (degraded boot) must not crash or hang the UI tasks. */
    s_port_lock_ready = true;
    const lvgl_port_display_cfg_t disp_cfg = {
        .panel_handle = s_p4_panel,
        .buffer_size = 0,          // 0: use internal DPI framebuffer
        .double_buffer = false,
        .trans_size = 0,
        .hres = P4_LCD_H_RES,   /* panel native scan */
        .vres = P4_LCD_V_RES,
        .monochrome = false,
#if CONFIG_CLOCK_DSI_TIMING_LANDSCAPE_DOC
        /* landscape_doc: the native scan IS the 800x480 landscape app
         * canvas — no rotation flags, and NO lv_display_set_rotation
         * below (the display stays at rotation 0). */
        .rotation = { .swap_xy = false, .mirror_x = false, .mirror_y = false },
#else
        /* Clock is mounted HORIZONTALLY on a portrait-native panel:
         * swap_xy + mirror_y => logical 800x480 landscape canvas.
         * This is the reference the GT911 touch coordinate transform
         * is derived from (gt911.h) — keep the two in sync. */
        .rotation = { .swap_xy = true, .mirror_x = false, .mirror_y = true },
#endif
        .rounder_cb = NULL,
        .color_format = LV_COLOR_FORMAT_RGB888,
        .flags = {
            .buff_dma = 0,
            .buff_spiram = 0,
            .sw_rotate = 1,
            .swap_bytes = 0,
            .full_refresh = 1,
            .direct_mode = 0,
        },
    };
    const lvgl_port_display_dsi_cfg_t dsi_cfg = {
        .flags = { .avoid_tearing = 0 },
    };
    lv_display_t *d = lvgl_port_add_disp_dsi(&disp_cfg, &dsi_cfg);
    if (!d) {
        return ESP_FAIL;
    }
#if !CONFIG_CLOCK_DSI_TIMING_LANDSCAPE_DOC
    /* Actually apply the rotation (portrait_fast only): with flags.sw_rotate=1 the
     * swap_xy/mirror_y flags in disp_cfg.rotation are NOT consumed by
     * esp_lvgl_port (verified against 2.9.3: lvgl_port_disp_rotation_
     * update returns early for sw_rotate and nothing calls
     * lv_display_set_rotation) — the LVGL display stays 480x800
     * portrait unless we rotate it here. ROTATION_90 makes the logical
     * canvas 800x480 landscape (lv_display_get_horizontal_resolution
     * swaps hres/vres at 90/270) and the flush path software-rotates
     * into the native 480x800 scan. This call is ALSO the reference the
     * GT911 touch transform is derived from (gt911.h) — keep in sync. */
    display_lock();
    lv_display_set_rotation(d, LV_DISPLAY_ROTATION_90);
    display_unlock();
#endif
    s_p4_inited = true;

    /* GT911 touch: same FPC, shared I2C0 bus (built by sensors_hw_init,
     * which runs before display_init in boot()). Touch coordinates are
     * transformed from the panel's NATIVE scan space to the logical
     * canvas inside gt911_touch.c (derivation in gt911.h): a 90-deg
     * portrait->landscape rotation in portrait_fast, the identity in
     * landscape_doc — the transform follows the same CLOCK_DSI_TIMING
     * choice as the display timing.
     * Non-fatal: a missing touch controller must not kill the clock. */
    extern i2c_master_bus_handle_t sensors_i2c_bus(void);
    extern esp_err_t gt911_init(void *bus);
    esp_err_t terr = gt911_init(sensors_i2c_bus());
    if (terr != ESP_OK) {
        ESP_LOGW(TAG, "gt911 touch unavailable: %s (continuing)",
                 esp_err_to_name(terr));
    }
    return ESP_OK;
}

void display_p4_backlight(uint8_t pct)
{
    if (pct > 100) {
        pct = 100;
    }
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, (uint32_t)pct * 4095 / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

void display_p4_power(bool on)
{
    if (!s_p4_inited) {
        return;
    }
    esp_lcd_panel_disp_on_off(s_p4_panel, on);
    display_p4_backlight(on ? 100 : 0);
}
