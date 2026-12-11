/*
 * display_p4.inc — real ST7701S 4.3" DSI panel bring-up (Waveshare
 * 4.3inch-DSI-Touch-A: 480x800 RGB888, 2 data lanes, GT911 touch on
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
#define P4_LCD_LANE_BIT_RATE_MBPS 480
#define P4_LCD_DPI_CLK_MBPS 24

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

    /* DPI timing: 480x800 panel (ST7701S datasheet typical for 4.3"
     * portrait panels; porch values are conservative panel-safe). */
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
    const lvgl_port_display_cfg_t disp_cfg = {
        .panel_handle = s_p4_panel,
        .buffer_size = 0,          // 0: use internal DPI framebuffer
        .double_buffer = false,
        .trans_size = 0,
        .hres = P4_LCD_H_RES,
        .vres = P4_LCD_V_RES,
        .monochrome = false,
        .rotation = { .swap_xy = false, .mirror_x = false, .mirror_y = false },
        .rounder_cb = NULL,
        .color_format = LV_COLOR_FORMAT_RGB888,
        .flags = {
            .buff_dma = 0,
            .buff_spiram = 0,
            .sw_rotate = 0,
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
    s_p4_inited = true;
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
