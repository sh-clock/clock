/*
 * veml7700.c — VEML7700 ambient light over I2C0 (0x10). Registers per
 * Vishay datasheet: ALS command (0x00), gain handled via config
 * word. Read lux (raw * resolution for gain 1x, IT 100ms => 0.0071).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>
#include <driver/i2c_master.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_model.h"
#include "clock_app.h"
#include "sensor_hal.h"

static const char *TAG = "veml";

#define VEML7700_ADDR 0x10
static i2c_master_dev_handle_t s_dev;

bool veml7700_init(i2c_master_bus_handle_t bus)
{
    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = VEML7700_ADDR,
        .scl_speed_hz = SENSOR_HAL_I2C_FREQ,
    };
    if (i2c_master_bus_add_device(bus, &dc, &s_dev) != ESP_OK) {
        return false;
    }
    /* config: gain x1, IT 100ms, no interrupt persistence */
    uint8_t cfg[3] = { 0x00, 0x00, 0x00 };   // reg 0x00 = 0x0000
    return i2c_master_transmit(s_dev, cfg, 3, 100) == ESP_OK;
}

void veml7700_poll(clock_sensors_t *sn)
{
    uint8_t reg = 0x04;   // ALS high byte register
    uint8_t raw[2];
    if (i2c_master_transmit_receive(s_dev, &reg, 1, raw, 2, 100) != ESP_OK) {
        sn->veml7700_connected = false;
        sn->lux_valid = false;
        return;
    }
    uint16_t counts = (uint16_t)((raw[0] << 8) | raw[1]);
    /* gain x1, IT 100ms: lux = counts * 0.0053 (datasheet resolution) */
    sn->lux = (float)counts * 0.0053f;
    sn->lux_valid = true;
    sn->veml7700_connected = true;
}
