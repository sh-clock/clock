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
    /* Soft reset (0xD304, §1.4.10), then start continuous with CRC.
     * Doc: after reset the boot time is <2s; wait 2s. */
    uint8_t cmd1[] = { 0xD3, 0x04 };
    i2c_master_transmit(s_dev, cmd1, 2, 200);
    vTaskDelay(pdMS_TO_TICKS(2000));
    uint8_t cmd2[] = { 0x00, 0x10, 0x00, 0x00, 0x81 };  // start w/ CRC
    s_ok = i2c_master_transmit(s_dev, cmd2, 5, 200) == ESP_OK;
    return s_ok;
}

void scd30_poll(clock_sensors_t *sn)
{
    if (!s_ok) {
        sn->scd30_connected = false;
        sn->co2_valid = false;
        return;
    }
    /* Read data ready: SCD30 does NOT support repeated start (§1.1)
     * — transmit, >3 ms, then receive. */
    uint8_t rd[] = { 0x02, 0x02 };
    uint8_t ready[3];
    if (i2c_master_transmit(s_dev, rd, 2, 200) != ESP_OK) {
        sn->scd30_connected = false;
        sn->co2_valid = false;
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(4));
    if (i2c_master_receive(s_dev, ready, 3, 200) != ESP_OK) {
        sn->scd30_connected = false;
        sn->co2_valid = false;
        return;
    }
    if (!crc8(ready, 2, ready[2])) {
        ESP_LOGW(TAG, "scd30 data-ready CRC mismatch");
        return;
    }
    if (!(ready[1] & 1)) {
        sn->scd30_connected = true;    /* connected, data not ready yet */
        return;
    }
    uint8_t rd2[] = { 0x03, 0x00 };
    uint8_t data[18];
    if (i2c_master_transmit(s_dev, rd2, 2, 200) != ESP_OK) {
        sn->scd30_connected = false;
        sn->co2_valid = false;
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(4));
    if (i2c_master_receive(s_dev, data, 18, 350) != ESP_OK) {
        sn->scd30_connected = false;
        sn->co2_valid = false;
        return;
    }
    /* Sensirion word framing: every 2-byte word followed by its own
     * CRC (6 words, §1.1). Value k floats: bytes {6k, 6k+1, 6k+3,
     * 6k+4}; CRCs over the 2-byte pairs at 6k+2 / 6k+5. SparkFun's
     * readMeasurement() decodes identically (cases 0,1,3,4 data,
     * 2,5 CRC). */
    for (int k = 0; k < 3; k++) {
        if (!crc8(data + 6 * k, 2, data[6 * k + 2]) ||
            !crc8(data + 6 * k + 3, 2, data[6 * k + 5])) {
            ESP_LOGW(TAG, "scd30 CRC mismatch");
            return;
        }
    }
    uint8_t f0[4] = { data[0], data[1], data[3], data[4] };
    uint8_t f1[4] = { data[6], data[7], data[9], data[10] };
    uint8_t f2[4] = { data[12], data[13], data[15], data[16] };
    sn->co2_ppm = befloat(f0);
    sn->temperature_c = befloat(f1);
    sn->humidity_pct = befloat(f2);
    sn->co2_valid = sn->co2_ppm > 0 && sn->co2_ppm < 40000;
    sn->scd30_connected = true;
}
