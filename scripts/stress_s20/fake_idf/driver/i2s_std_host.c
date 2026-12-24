/* fake_idf/driver/i2s_std_host.c — host impl for stress_s20: the
 * P4 INMP441 leg links against these. No mic on host: reads return
 * no data; the wakeword scenario injects at the wake_word level via
 * ww_sim_word_audio feeds during training, and runtime detection is
 * driven by g_world (see stress_driver wakeword scenario).
 * SPDX-License-Identifier: GPL-3.0 */
#include "driver/i2s_std.h"
#include <string.h>

esp_err_t i2s_new_channel(const i2s_chan_config_t *cfg,
                          i2s_chan_handle_t *tx, i2s_chan_handle_t *rx)
{
    (void)cfg;
    if (tx) { *tx = NULL; }
    if (rx) { *rx = (i2s_chan_handle_t)1; }
    return ESP_OK;
}

esp_err_t i2s_channel_init_std_mode(i2s_chan_handle_t chan,
                                    const i2s_std_config_t *cfg)
{
    (void)chan; (void)cfg;
    return ESP_OK;
}

esp_err_t i2s_channel_enable(i2s_chan_handle_t chan)
{
    (void)chan;
    return ESP_OK;
}

esp_err_t i2s_channel_read(i2s_chan_handle_t chan, void *buf,
                           size_t len, size_t *bytes_loaded,
                           uint32_t timeout_ms)
{
    (void)chan; (void)buf; (void)len; (void)timeout_ms;
    if (bytes_loaded) { *bytes_loaded = 0; }
    return ESP_OK;
}
