/*
 * display_p4.inc — real ST7701S 4.3" DSI panel bring-up (Waveshare
 * 4.3inch-DSI-Touch-A: 480x800 RGB888 portrait-native scan, 2 data lanes,
 * GT911 touch on
 * I2C through the FPC). Included from display.c only on the real-hw
 * P4 build (not the sim path).
 *
 * API per IDF v6.1.1 esp_lcd_mipi_dsi.h + esp_lcd_st7701 v2.0.3:
 *   bus:  esp_lcd_dsi_bus_config_t {bus_id, num_data_lanes, phy_clk_src,
 *          lane_bit_rate_mbps, flags}
 *   io:   esp_lcd_dbi_io_config_t {virtual_channel, lcd_cmd_bits,
 *          lcd_param_bits}
 *   dpi:  esp_lcd_dpi_panel_config_t {virtual_channel, dpi_clk_src,
 *          dpi_clock_freq_mhz, in/out_color_format, num_fbs,
 *          video_burst_type, video_timing, flags}
 *   st7701: vendor_config->mipi_config {dsi_bus, dpi_config}, flags.
 *          use_mipi_interface = 1
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_lcd_mipi_dsi.h>
#include <esp_lcd_st7701.h>
#include <driver/ledc.h>
#include <esp_lvgl_port.h>
#include "sensor_hal.h"

#define P4_LCD_H_RES 480
#define P4_LCD_V_RES 800
#define P4_LCD_MIPI_LANE_NUM 2
#define P4_LCD_LANE_BIT_RATE_MBPS 500
#define P4_LCD_DPI_CLK_MBPS 30

/* Waveshare vendor init sequence for the 4.3-DSI-TOUCH-A (ST7701S),
 * verbatim from their esp32_p4_platform BSP (CONFIG_BSP_LCD_TYPE_
 * 480_800_4_3_INCH_A). Without it the espressif component falls back
 * to a generic ST7701S sequence (different gamma/power). */
static const st7701_lcd_init_cmd_t p4_st7701_init_cmds[] = {
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x13}, 5, 0},
    {0xEF, (uint8_t[]){0x08}, 1, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x10}, 5, 0},
    {0xC0, (uint8_t[]){0x63, 0x00}, 2, 0},
    {0xC1, (uint8_t[]){0x0D, 0x02}, 2, 0},
    {0xC2, (uint8_t[]){0x17, 0x08}, 2, 0},
    {0xCC, (uint8_t[]){0x10}, 1, 0},
    {0xB0, (uint8_t[]){0x40, 0xC9, 0x94, 0x0E, 0x10, 0x05, 0x0B, 0x09, 0x08, 0x26, 0x04, 0x52, 0x10, 0x69, 0x6B, 0x69}, 16, 0},
    {0xB1, (uint8_t[]){0x40, 0xD2, 0x98, 0x0C, 0x92, 0x07, 0x09, 0x08, 0x07, 0x25, 0x02, 0x0E, 0x0C, 0x6E, 0x78, 0x55}, 16, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x11}, 5, 0},
    {0xB0, (uint8_t[]){0x5D}, 1, 0},
    {0xB1, (uint8_t[]){0x4E}, 1, 0},
    {0xB2, (uint8_t[]){0x87}, 1, 0},
    {0xB3, (uint8_t[]){0x80}, 1, 0},
    {0xB5, (uint8_t[]){0x4E}, 1, 0},
    {0xB7, (uint8_t[]){0x85}, 1, 0},
    {0xB8, (uint8_t[]){0x21}, 1, 0},
    {0xB9, (uint8_t[]){0x10, 0x1F}, 2, 0},
    {0xBB, (uint8_t[]){0x03}, 1, 0},
    {0xBC, (uint8_t[]){0x00}, 1, 0},
    {0xC1, (uint8_t[]){0x78}, 1, 0},
    {0xC2, (uint8_t[]){0x78}, 1, 0},
    {0xD0, (uint8_t[]){0x88}, 1, 0},
    {0xE0, (uint8_t[]){0x00, 0x3A, 0x02}, 3, 0},
    {0xE1, (uint8_t[]){0x04, 0xA0, 0x00, 0xA0, 0x05, 0xA0, 0x00, 0xA0, 0x00, 0x40, 0x40}, 11, 0},
    {0xE2, (uint8_t[]){0x30, 0x00, 0x40, 0x40, 0x32, 0xA0, 0x00, 0xA0, 0x00, 0xA0, 0x00, 0xA0, 0x00}, 13, 0},
    {0xE3, (uint8_t[]){0x00, 0x00, 0x33, 0x33}, 4, 0},
    {0xE4, (uint8_t[]){0x44, 0x44}, 2, 0},
    {0xE5, (uint8_t[]){0x09, 0x2E, 0xA0, 0xA0, 0x0B, 0x30, 0xA0, 0xA0, 0x05, 0x2A, 0xA0, 0xA0, 0x07, 0x2C, 0xA0, 0xA0}, 16, 0},
    {0xE6, (uint8_t[]){0x00, 0x00, 0x33, 0x33}, 4, 0},
    {0xE7, (uint8_t[]){0x44, 0x44}, 2, 0},
    {0xE8, (uint8_t[]){0x08, 0x2D, 0xA0, 0xA0, 0x0A, 0x2F, 0xA0, 0xA0, 0x04, 0x29, 0xA0, 0xA0, 0x06, 0x2B, 0xA0, 0xA0}, 16, 0},
    {0xEB, (uint8_t[]){0x00, 0x00, 0x4E, 0x4E, 0x00, 0x00, 0x00}, 7, 0},
    {0xEC, (uint8_t[]){0x08, 0x01}, 2, 0},
    {0xED, (uint8_t[]){0xB0, 0x2B, 0x98, 0xA4, 0x56, 0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xF7, 0x65, 0x4A, 0x89, 0xB2, 0x0B}, 16, 0},
    {0xEF, (uint8_t[]){0x08, 0x08, 0x08, 0x45, 0x3F, 0x54}, 6, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x00}, 5, 0},
    {0x11, (uint8_t[]){0x00}, 0, 120},
    {0x29, (uint8_t[]){0x00}, 0, 0},
};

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

    /* DPI timing: Waveshare's own values for the 4.3-DSI-TOUCH-A
     * (esp32_p4_platform BSP, 480_800_4_3_INCH_A): 30 MHz DPI clock
     * (~59.9 Hz), porches 12/42/42 h + 8/2/60 v. The BSP also writes
     * optional I2C power regs (0x95/0x96) on ITS dev board,
     * failure-tolerated — not replicated on the N32R32. */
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
            .hsync_pulse_width = 12,
            .hsync_back_porch = 42,
            .hsync_front_porch = 42,
            .vsync_pulse_width = 8,
            .vsync_back_porch = 2,
            .vsync_front_porch = 60,
        },
        .flags = { .disable_lp = 0, .disable_frame_ack = 0 },
    };
    static st7701_vendor_config_t vendor = { 0 };
    vendor.init_cmds = p4_st7701_init_cmds;
    vendor.init_cmds_size = sizeof(p4_st7701_init_cmds) / sizeof(p4_st7701_init_cmds[0]);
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
        .hres = P4_LCD_H_RES,   /* panel native scan (portrait) */
        .vres = P4_LCD_V_RES,
        .monochrome = false,
        /* Clock is mounted HORIZONTALLY on a portrait-native panel:
         * swap_xy + mirror_y => logical 800x480 landscape canvas.
         * This is the reference the GT911 touch coordinate transform
         * is derived from (gt911.h) — keep the two in sync. */
        .rotation = { .swap_xy = true, .mirror_x = false, .mirror_y = true },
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
    /* Actually apply the rotation: with flags.sw_rotate=1 the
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
    s_p4_inited = true;

    /* GT911 touch: same FPC, shared I2C0 bus (built by sensors_hw_init,
     * which runs before display_init in boot()). Touch coordinates are
     * transformed from the panel's native portrait space to the logical
     * landscape canvas inside gt911_touch.c (derivation in gt911.h).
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
