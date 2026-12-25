#!/usr/bin/env bash
# hw_syntax_check.sh — gcc -fsyntax-only for the hardware-path files
# that the stress harness does not compile (sensors_hw.c needs IDF
# driver headers). Minimal stub headers under a scratch dir stand in
# for driver/gpio.h + driver/i2c_master.h; everything else comes from
# the repo's real headers. Not a semantics gate — a syntax gate only.
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p /tmp/hwcheck/driver
cat > /tmp/hwcheck/driver/gpio.h <<'EOF'
#pragma once
#include <stdint.h>
#include <stdbool.h>
typedef struct { uint64_t pin_bit_mask; uint8_t mode; bool pull_up_en; bool pull_down_en; } gpio_config_t;
typedef enum { GPIO_MODE_INPUT = 0, GPIO_MODE_OUTPUT = 1 } gpio_mode_t;
typedef enum { GPIO_PULLUP_DISABLE = 0, GPIO_PULLUP_ENABLE = 1 } gpio_pullup_t;
typedef enum { GPIO_PULLDOWN_DISABLE = 0, GPIO_PULLDOWN_ENABLE = 1 } gpio_pulldown_t;
int gpio_config(const gpio_config_t *c);
int gpio_set_level(int pin, int lvl);
int gpio_get_level(int pin);
EOF
cat > /tmp/hwcheck/driver/i2c_master.h <<'EOF'
#pragma once
#include "esp_err.h"
#include <stdint.h>
#include <stdlib.h>
#ifndef ESP_ERROR_CHECK
#define ESP_ERROR_CHECK(x) do { if (x) abort(); } while (0)
#endif
typedef struct i2c_master_bus_t* i2c_master_bus_handle_t;
typedef enum { I2C_CLK_SRC_DEFAULT = 0 } i2c_clock_source_t;
typedef struct {
    int i2c_port;
    int sda_io_num;
    int scl_io_num;
    i2c_clock_source_t clk_source;
    int glitch_ignore_cnt;
    struct { unsigned enable_internal_pullup : 1; } flags;
} i2c_master_bus_config_t;
esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *cfg, i2c_master_bus_handle_t *h);
esp_err_t i2c_master_probe(i2c_master_bus_handle_t h, uint16_t addr, int t);
EOF
gcc -fsyntax-only -std=gnu11 -Wall \
  -I /tmp/hwcheck \
  -I "$REPO/scripts/stress_s20/fake_idf" \
  -I "$REPO/main/include" \
  "$REPO/main/sensors_hw.c" && echo "sensors_hw.c syntax OK"
