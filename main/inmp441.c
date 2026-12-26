/*
 * inmp441.c — INMP441 I2S MEMS mic on I2S1 RX (P4) @16 kHz, 32-bit
 * mono-left (L/R pin tied low). I2S0 is the MAX98357A TX (IO4/5/6,
 * audio_hw.c) — the mic gets the second controller. On the S3 tester
 * the module is NOT WIRED: honest not-connected stubs (ld6003.c's
 * pattern). Sim builds: sensors_sim.c feeds the inject queue.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <esp_log.h>
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "sensor_hal.h"
#include "inmp441.h"

static const char *TAG = "inmp441";

/* host/sim branch first: the stress harness compiles this file with
 * no IDF target defines; the sim inject queue serves the mic. */
#if defined(CLOCK_HOST_BUILD) || (defined(CONFIG_CLOCK_SENSOR_SIM) && CONFIG_CLOCK_SENSOR_SIM)

/* Sim: sensor_sim_wake_word_inject() synthesizes the samples; the
 * sensors_sim.c pull serves them (no hardware). */
int inmp441_sim_pull(int16_t *out, int cap);
esp_err_t inmp441_init(void) { return ESP_OK; }
int inmp441_read(int16_t *out, int cap) { return inmp441_sim_pull(out, cap); }
bool inmp441_connected(void) { return true; }

#elif CONFIG_IDF_TARGET_ESP32S3

/* S3 tester: NOT WIRED (no free I2S — I2S0 is the amp). */
esp_err_t inmp441_init(void)
{
    ESP_LOGI(TAG, "INMP441 not wired on this profile (no free I2S)");
    return ESP_OK;
}
int inmp441_read(int16_t *out, int cap) { (void)out; (void)cap; return 0; }
bool inmp441_connected(void) { return false; }

#else /* P4: real driver on I2S1 RX */

#include <driver/i2s_std.h>

static i2s_chan_handle_t s_rx;
static bool s_ok;

esp_err_t inmp441_init(void)
{
    i2s_chan_config_t ch = {
        .id = I2S_NUM_1,
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = 4,
        .dma_frame_num = 256,
        .auto_clear = false,
    };
    esp_err_t err = i2s_new_channel(&ch, NULL, &s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S1 rx channel: %s", esp_err_to_name(err));
        return err;
    }
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = SENSOR_HAL_INMP_SCK,
            .ws   = SENSOR_HAL_INMP_WS,
            .dout = I2S_GPIO_UNUSED,
            .din  = SENSOR_HAL_INMP_SD,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false,
                              .ws_inv = false },
        },
    };
    /* P4 (I2S_HW_VERSION_2): the Philips macro hard-codes BOTH on
     * this target — pin LEFT explicitly (L/R tied low = left). */
    std.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
    err = i2s_channel_init_std_mode(s_rx, &std);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S1 std init: %s", esp_err_to_name(err));
        return err;
    }
    err = i2s_channel_enable(s_rx);
    if (err != ESP_OK) {
        return err;
    }
    s_ok = true;
    ESP_LOGI(TAG, "INMP441 up on I2S1 (SCK=%d WS=%d SD=%d)",
             SENSOR_HAL_INMP_SCK, SENSOR_HAL_INMP_WS, SENSOR_HAL_INMP_SD);
    return ESP_OK;
}

int inmp441_read(int16_t *out, int cap)
{
    if (!s_ok || !out || cap <= 0) {
        return 0;
    }
    /* 32-bit slots -> 4 bytes per sample; truncate to 16-bit (the
     * INMP441's usable dynamic range sits in the top 18-24 bits). */
    static int32_t raw[INMP441_CHUNK];
    int want = cap < INMP441_CHUNK ? cap : INMP441_CHUNK;
    size_t got = 0;
    /* 0 timeout: poll semantics — take whatever DMA has, never block. */
    if (i2s_channel_read(s_rx, raw, (size_t)want * 4, &got, 0) != ESP_OK ||
        got < 4) {
        return 0;
    }
    int n = (int)(got / 4);
    if (n > cap) {
        n = cap;
    }
    for (int i = 0; i < n; i++) {
        /* >>16: 24 significant bits in 32-bit slot -> 16-bit PCM. */
        int32_t v = raw[i] >> 16;   /* 24-bit left-aligned in 32-bit word: >>16 = 16-bit PCM (canonical) */
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        out[i] = (int16_t)v;
    }
    return n;
}

bool inmp441_connected(void) { return s_ok; }

/* 16kHz stream vs 1Hz poll: the old path kept 64ms/s (~97% dropped).
 * A small drain task keeps the ring flowing into the wake-word buffer. */
static void inmp441_drain(void *arg)
{
    extern int wake_word_feed(const int16_t *pcm, int n);
    static int16_t buf[512];
    while (1) {
        int n = inmp441_read(buf, 512);
        if (n > 0) {
            wake_word_feed(buf, n);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void inmp441_start_drain(void)
{
    xTaskCreate(inmp441_drain, "micdrain", 3072, NULL, 5, NULL);
}

#endif /* P4: real INMP441 driver */
