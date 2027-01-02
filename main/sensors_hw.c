/*
 * sensors_hw.c — real-hardware sensor glue implementing sensor_hal.h
 * (compiled when CONFIG_CLOCK_SENSOR_SIM=n).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>
#include <esp_err.h>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_model.h"
#include "clock_app.h"
#include "sensor_hal.h"
#include "sensors_hw.h"

static const char *TAG = "sensors";

void scd30_poll(clock_sensors_t *sn);
void ld2450_poll(clock_sensors_t *sn);
void ld6003_poll(clock_sensors_t *sn);
void veml7700_poll(clock_sensors_t *sn);
void ld2450_init(void);
void ld6003_init(void);
void ld6003_power_notify(bool on);
bool scd30_init(i2c_master_bus_handle_t bus);
bool veml7700_init(i2c_master_bus_handle_t bus);

static i2c_master_bus_handle_t s_i2c_bus;

i2c_master_bus_handle_t sensors_i2c_bus(void)
{
    return s_i2c_bus;
}

void sensors_hw_init(void)
{
    i2c_master_bus_config_t bc = {
        .i2c_port = 0,
        .sda_io_num = SENSOR_HAL_I2C_SDA,
        .scl_io_num = SENSOR_HAL_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = { .enable_internal_pullup = true },
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bc, &s_i2c_bus));

    /* EN GPIOs configured BEFORE the sensor inits that pulse them
     * (ld6003_reset's 100 ms low / high / 1500 ms boot wait does
     * nothing if the pin is not yet an output). */
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << SENSOR_HAL_RADAR_EN) |
                        (1ULL << SENSOR_HAL_LD6003_EN),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io);
    gpio_set_level(SENSOR_HAL_RADAR_EN, 1);
    gpio_set_level(SENSOR_HAL_LD6003_EN, 1);

    bool ok_scd = scd30_init(s_i2c_bus);
    bool ok_veml = veml7700_init(s_i2c_bus);
    ld2450_init();
    ld6003_init();
    ESP_LOGI(TAG, "sensors up: scd30=%d veml7700=%d", ok_scd, ok_veml);

    /* Alarm toggle switch input (doc: SPST to GND, pull-up, closed=ON
     * — active LOW). */
    gpio_config_t sw = {
        .pin_bit_mask = 1ULL << SENSOR_HAL_ALARM_SW,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&sw);
}

void sensor_hal_poll_all(void)
{
    clock_sensors_t sn = {};
    /* Read-modify-write under the writer lock: preserve GPS/radar
     * fields across polls AND stay mutually exclusive with the GPS
     * task's snapshot writes (wave-10 P1: two seqlock writers tear). */
    clock_sensors_write_begin(&sn);
    scd30_poll(&sn);
    ld2450_poll(&sn);
    ld6003_poll(&sn);
    veml7700_poll(&sn);
    clock_sensors_write_commit(&sn);
}

void sensor_hal_ld2450_power(bool on)
{
    gpio_set_level(SENSOR_HAL_RADAR_EN, on ? 1 : 0);
}

/* Hard alarm toggle: SPST to GND, internal pull-up (OFF rests high),
 * closed = ON — active LOW (doc v18/v19 semantics). */
bool sensor_hal_alarm_switch(void)
{
    return gpio_get_level(SENSOR_HAL_ALARM_SW) == 0;
}

bool sensor_hal_alarm_switch_on(void)
{
    return gpio_get_level(SENSOR_HAL_ALARM_SW) == 0;
}

void sensor_hal_ld6003_power(bool on)
{
    gpio_set_level(SENSOR_HAL_LD6003_EN, on ? 1 : 0);
    ld6003_power_notify(on);
}

void sensor_hal_screen_power(bool on)
{
    extern void display_power(bool);
    display_power(on);
}

bool sensor_hal_probe_i2c_devices(void)
{
    /* ACK probe of the four expected bus members (0x3C SSD1306, 0x61
     * SCD30, 0x10 VEML7700, 0x5D GT911). Used for the honest
     * disconnected reporting in the snapshot: individual drivers set
     * their own *_connected flags on every poll. */
    static const uint8_t addrs[4] = { 0x3C, 0x61, 0x10, 0x5D };
    for (size_t i = 0; i < sizeof(addrs); i++) {
        i2c_master_probe(s_i2c_bus, addrs[i], 100);
    }
    return true;
}
