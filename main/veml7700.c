/*
 * veml7700.c — VEML7700 ambient light over I2C0 (0x10). Read lux =
 * counts x 0.0576 (gain x1, IT 100 ms — resolution-table value
 * confirmed by 3 public repos (Adafruit/SparkFun/tedyapo); a
 * stray 0.0672 exists in no repo), plus the AN84323
 * non-linear quartic correction above 1000 lx. NOTE: the VEML7700
 * has NO INT pin (4 pads: VDD/GND/SDA/SCL) — IO8 stays unwired;
 * the plan's "VEML7700_INT" line is dead (VEML6030/6035 have INT).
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
    uint8_t reg = 0x04;   // ALS data register (16-bit word)
    uint8_t raw[2];
    if (i2c_master_transmit_receive(s_dev, &reg, 1, raw, 2, 100) != ESP_OK) {
        sn->veml7700_connected = false;
        sn->lux_valid = false;
        return;
    }
    /* datasheet Fig 9: first byte on the bus is the LSB */
    uint16_t counts = (uint16_t)(raw[0] | (raw[1] << 8));
    /* 0.0576 lx/count at gain x1, IT 100 ms — the 0.0036-series
     * resolution table (x1/100ms = 0.0576) confirmed by THREE repos:
     * Adafruit (0.0036*8*2), SparkFun table, tedyapo factor2; the
     * 0.0672 figure appears in NO public repo. */
    float lux = (float)counts * 0.0576f;
    if (lux > 1000.0f) { /* AN84323 quartic correction, >=1000lx */
        /* Vishay AN 84323 correction for >1000 lx */
        lux = (((6.0135e-13f * lux - 9.3924e-9f) * lux + 8.1488e-5f) * lux
               + 1.0023f) * lux;
    }
    sn->lux = lux;
    sn->lux_valid = true;
    sn->veml7700_connected = true;
}
