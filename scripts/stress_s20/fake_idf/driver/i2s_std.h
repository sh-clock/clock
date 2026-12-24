/* driver/i2s_std.h — stress_s20 host fake for the INMP441 mic path.
 * The real ESP-IDF new I2S API surface inmp441.c touches, reduced to
 * what a host build needs: channel handle, config structs, the
 * default-config macros, and the four calls. Read always returns no
 * data (no mic on host — sim injects at the wake_word level).
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct i2s_chan_t *i2s_chan_handle_t;

typedef enum {
    I2S_NUM_0 = 0,
    I2S_NUM_1 = 1,
} i2s_port_t;

typedef enum {
    I2S_ROLE_MASTER,
    I2S_ROLE_SLAVE,
} i2s_role_t;

typedef struct {
    i2s_port_t id;
    i2s_role_t role;
    uint32_t dma_desc_num;
    uint32_t dma_frame_num;
    bool auto_clear;
} i2s_chan_config_t;

typedef enum {
    I2S_DATA_BIT_WIDTH_16BIT = 16,
    I2S_DATA_BIT_WIDTH_32BIT = 32,
} i2s_data_bit_width_t;

typedef enum {
    I2S_SLOT_MODE_MONO,
    I2S_SLOT_MODE_STEREO,
} i2s_std_slot_mode_t;

typedef struct {
    uint32_t mclk_multiple;
    uint32_t sample_rate_hz;
} i2s_std_clk_config_t;

typedef struct {
    i2s_data_bit_width_t data_bit_width;
    i2s_std_slot_mode_t slot_mode;
    uint32_t ws_pol;
    int bit_shift;
    uint16_t left_align;
    uint16_t big_endian;
    uint32_t bit_order_lsb;
} i2s_std_slot_config_t;

typedef struct {
    int mclk;
    int bclk;
    int ws;
    int dout;
    int din;
    struct {
        bool mclk_inv;
        bool bclk_inv;
        bool ws_inv;
    } invert_flags;
} i2s_std_gpio_config_t;

typedef struct {
    i2s_std_clk_config_t clk_cfg;
    i2s_std_slot_config_t slot_cfg;
    i2s_std_gpio_config_t gpio_cfg;
} i2s_std_config_t;

#define I2S_GPIO_UNUSED (-1)

#define I2S_STD_CLK_DEFAULT_CONFIG(rate) \
    { .mclk_multiple = 0, .sample_rate_hz = (rate) }

#define I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(bits, mode) \
    { .data_bit_width = (bits), .slot_mode = (mode), \
      .ws_pol = 0, .bit_shift = 0, .left_align = 0, \
      .big_endian = 0, .bit_order_lsb = 0 }

esp_err_t i2s_new_channel(const i2s_chan_config_t *cfg,
                           i2s_chan_handle_t *tx, i2s_chan_handle_t *rx);
esp_err_t i2s_channel_init_std_mode(i2s_chan_handle_t chan,
                                    const i2s_std_config_t *cfg);
esp_err_t i2s_channel_enable(i2s_chan_handle_t chan);
esp_err_t i2s_channel_read(i2s_chan_handle_t chan, void *buf,
                           size_t len, size_t *bytes_loaded,
                           uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
