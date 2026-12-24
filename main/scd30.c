/*
 * scd30.c — SCD30 CO2/temperature/humidity over I2C0 (0x61, 100 kHz
 * max per the pin map). Continuous measurement every 2s; reads are
 * big-endian IEEE754 pairs with CRC per Sensirion datasheet.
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

static const char *TAG = "scd30";

#define SCD30_ADDR 0x61
static i2c_master_dev_handle_t s_dev;
static bool s_ok;

static bool crc8(const uint8_t *d, int n, uint8_t want)
{
    uint8_t crc = 0xFF;
    for (int i = 0; i < n; i++) {
        crc ^= d[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
        }
    }
    return crc == want;
}

static float befloat(const uint8_t *b)
{
    uint32_t u = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
                 ((uint32_t)b[2] << 8) | b[3];
    float f;
    memcpy(&f, &u, 4);
    return f;
}

bool scd30_init(i2c_master_bus_handle_t bus)
{
    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SCD30_ADDR,
        .scl_speed_hz = SENSOR_HAL_I2C_FREQ,
    };
    if (i2c_master_bus_add_device(bus, &dc, &s_dev) != ESP_OK) {
        return false;
    }
    /* soft reset then start continuous mode with default pressure */
    uint8_t cmd1[] = { 0xD1, 0x04 };
    i2c_master_transmit(s_dev, cmd1, 2, 100);
    vTaskDelay(pdMS_TO_TICKS(30));
    uint8_t cmd2[] = { 0x00, 0x10, 0x00, 0x00, 0x81 };  // start w/ CRC
    s_ok = i2c_master_transmit(s_dev, cmd2, 5, 100) == ESP_OK;
    return s_ok;
}

void scd30_poll(clock_sensors_t *sn)
{
    if (!s_ok) {
        sn->scd30_connected = false;
        sn->co2_valid = false;
        return;
    }
    /* read data ready */
    uint8_t rd[] = { 0x02, 0x02 };
    uint8_t ready[3];
    if (i2c_master_transmit_receive(s_dev, rd, 2, ready, 3, 100) != ESP_OK) {
        sn->scd30_connected = false;   /* honest: bus error = disconnected */
        sn->co2_valid = false;
        return;
    }
    if (!(ready[1] & 1)) {
        sn->scd30_connected = true;    /* connected, data not ready yet */
        return;
    }
    uint8_t rd2[] = { 0x03, 0x00 };
    uint8_t data[18];
    if (i2c_master_transmit_receive(s_dev, rd2, 2, data, 18, 200) != ESP_OK) {
        sn->scd30_connected = false;
        sn->co2_valid = false;
        return;
    }
    /* 3 values x (4B float + 1B CRC): value k at data[5k..5k+3], its
     * CRC at data[5k+4] (Sensirion framing — the old +3/+6 offsets
     * read into the next word's bytes). */
    if (!crc8(data + 0, 4, data[4]) || !crc8(data + 5, 4, data[9]) ||
        !crc8(data + 10, 4, data[14])) {
        ESP_LOGW(TAG, "scd30 CRC mismatch");
        return;
    }
    sn->co2_ppm = befloat(data + 0);
    sn->temperature_c = befloat(data + 5);
    sn->humidity_pct = befloat(data + 10);
    sn->co2_valid = sn->co2_ppm > 0 && sn->co2_ppm < 40000;
    sn->scd30_connected = true;
}
