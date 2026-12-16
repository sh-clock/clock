/*
 * ssd1306_hw.c — real SSD1306 statusbar OLED (128x32, addr 0x3C) on
 * I2C0. The layout code lives in status_display.c; this file is the
 * GDDRAM transport (page writes via control byte 0x40 per the datasheet).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>
#include <esp_check.h>
#include <driver/i2c_master.h>

#include "clock_model.h"
#include "sensor_hal.h"
#include "status_display.h"

static const char *TAG = "ssd1306";

#define SSD1306_ADDR 0x3C

static i2c_master_dev_handle_t s_dev;

/* GDDRAM mirror: status_display renders straight into it (registered as
 * the render target at init); the I2C push loop below sends it. */
static uint8_t s_gddram[128 * 4];   /* 128x32 = 4 pages */

static void cmd(uint8_t c)
{
    uint8_t buf[2] = { 0x00, c };
    i2c_master_transmit(s_dev, buf, 2, 100);
}

esp_err_t sensor_hal_ssd1306_init(void)
{
    /* the I2C bus is created in sensors_hw_init and exported via
     * sensors_i2c_bus() */
    extern i2c_master_bus_handle_t sensors_i2c_bus(void);
    i2c_master_bus_handle_t bus = sensors_i2c_bus();
    if (!bus) {
        return ESP_ERR_INVALID_STATE;
    }
    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SSD1306_ADDR,
        .scl_speed_hz = SENSOR_HAL_I2C_FREQ,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &dc, &s_dev),
                        TAG, "add dev");
    status_display_target_gddram_set(s_gddram);

    /* init sequence (128x32): charge pump on, display on */
    static const uint8_t init[] = {
        0xAE, 0x20, 0x02,          /* page addressing (loop uses 0xB0/0x00/0x10) */
        0xB0, 0xC8, 0x00, 0x10, 0x40, 0x81, 0x8F,
        0xA1, 0xA6, 0xA8, 0x1F, 0xD3, 0x00, 0xD5, 0x80,
        0xDA, 0x02,                /* COM pins for 32-row panels */
        0x8D, 0x14, 0xAF,
    };
    for (size_t i = 0; i < sizeof(init); i++) {
        cmd(init[i]);
    }
    return ESP_OK;
}

void sensor_hal_ssd1306_statusbar(const clock_status_t *st,
                                  const clock_sensors_t *sn)
{
    extern void status_display_render_gddram(uint8_t *gddram,
                                             const clock_status_t *,
                                             const clock_sensors_t *);
    status_display_render_gddram(s_gddram, st, sn);

    /* Push each page: set page + column address, then 128 data bytes. */
    for (int page = 0; page < 4; page++) {
        cmd(0xB0 | page);            // page address
        cmd(0x00);                    // col low
        cmd(0x10);                    // col high
        uint8_t frame[1 + 128];
        frame[0] = 0x40;             // data control byte
        memcpy(frame + 1, s_gddram + page * 128, 128);
        i2c_master_transmit(s_dev, frame, sizeof(frame), 200);
    }
}

/* NIGHT_SLEEP display power (spec: the OLED is off while sleeping).
 * The full init sequence ran once at boot, so wake only needs the
 * display-on bit back — 0xAE = display off, 0xAF = display on
 * (SSD1306 command table). */
void sensor_hal_ssd1306_off(void)
{
    cmd(0xAE);
}

void sensor_hal_ssd1306_on(void)
{
    cmd(0xAF);
}


