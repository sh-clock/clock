/* fake_idf/driver/mcpwm_cap_host.c — host impl for stress_s20: the
 * MCPWM capture shim (see driver/mcpwm_cap.h for the model). The
 * driver API just records the config; the test-injection API drives
 * the modeled counter and fires the registered ISR callback. The
 * driver/gpio.h host body lives here too (single consumer: the pps
 * host test; the recording state must be shared across TUs).
 * SPDX-License-Identifier: GPL-3.0 */
#include "driver/mcpwm_cap.h"
#include "driver/gpio.h"
#include <stdio.h>

static mcpwm_capture_event_cb_t s_cb;
static void *s_cb_ctx;
static mcpwm_cap_channel_handle_t s_chan;
static mcpwm_cap_timer_handle_t s_timer;
static uint32_t s_counter;
static bool s_started;

static uint32_t s_res_hz;
static int s_prescale = 1;
static bool s_pos_edge, s_neg_edge;
static int s_gpio = -1;

esp_err_t mcpwm_new_capture_timer(const mcpwm_capture_timer_config_t *config,
                                  mcpwm_cap_timer_handle_t *ret_cap_timer)
{
    s_res_hz = config->resolution_hz;
    s_started = false;
    s_timer = (mcpwm_cap_timer_handle_t)1;
    if (ret_cap_timer) { *ret_cap_timer = s_timer; }
    return ESP_OK;
}

esp_err_t mcpwm_new_capture_channel(mcpwm_cap_timer_handle_t cap_timer,
                                    const mcpwm_capture_channel_config_t *config,
                                    mcpwm_cap_channel_handle_t *ret_cap_channel)
{
    (void)cap_timer;
    s_gpio = config->gpio_num;
    s_prescale = config->prescale;
    s_pos_edge = config->flags.pos_edge != 0;
    s_neg_edge = config->flags.neg_edge != 0;
    s_chan = (mcpwm_cap_channel_handle_t)1;
    if (ret_cap_channel) { *ret_cap_channel = s_chan; }
    return ESP_OK;
}

esp_err_t mcpwm_capture_channel_register_event_callbacks(
    mcpwm_cap_channel_handle_t cap_channel,
    const mcpwm_capture_event_callbacks_t *cbs,
    void *user_ctx)
{
    (void)cap_channel;
    s_cb = cbs->on_cap;
    s_cb_ctx = user_ctx;
    return ESP_OK;
}

esp_err_t mcpwm_capture_channel_enable(mcpwm_cap_channel_handle_t cap_channel)
{
    (void)cap_channel;
    return ESP_OK;
}

esp_err_t mcpwm_capture_timer_enable(mcpwm_cap_timer_handle_t cap_timer)
{
    (void)cap_timer;
    return ESP_OK;
}

esp_err_t mcpwm_capture_timer_start(mcpwm_cap_timer_handle_t cap_timer)
{
    (void)cap_timer;
    s_started = true;
    return ESP_OK;
}

/* ---- test-injection API --------------------------------------------- */

void fake_mcpwm_reset(void)
{
    s_cb = NULL;
    s_cb_ctx = NULL;
    s_chan = NULL;
    s_timer = NULL;
    s_counter = 0;
    s_started = false;
    s_res_hz = 0;
    s_prescale = 1;
    s_pos_edge = s_neg_edge = false;
    s_gpio = -1;
}

void fake_mcpwm_set_cap(uint32_t v)
{
    s_counter = v;
}

void fake_mcpwm_advance_us(int64_t us)
{
    /* the real counter is a free-running u32 at resolution_hz; mod-2^32
     * arithmetic IS the wraparound model */
    s_counter = (uint32_t)(((uint64_t)s_counter + (uint64_t)us) & 0xFFFFFFFFu);
}

bool fake_mcpwm_fire_edge(void)
{
    if (!s_started || !s_cb) {
        fprintf(stderr, "fake_mcpwm_fire_edge: timer not started / no callback\n");
        return false;
    }
    mcpwm_capture_event_data_t ed = { .cap_value = s_counter, .cap_edge = 0 };
    return s_cb(s_chan, &ed, s_cb_ctx);
}

bool fake_mcpwm_fire_edge_at(uint32_t v)
{
    fake_mcpwm_set_cap(v);
    return fake_mcpwm_fire_edge();
}

uint32_t fake_mcpwm_resolution_hz(void) { return s_res_hz; }
int fake_mcpwm_prescale(void) { return s_prescale; }
bool fake_mcpwm_pos_edge(void) { return s_pos_edge; }
bool fake_mcpwm_neg_edge(void) { return s_neg_edge; }
int fake_mcpwm_gpio(void) { return s_gpio; }

/* ---- driver/gpio.h host body ---------------------------------------- */

static int fake_gpio_pulldown_st[FAKE_GPIO_MAX];

esp_err_t gpio_config(const gpio_config_t *c)
{
    for (int b = 0; b < FAKE_GPIO_MAX; b++) {
        if (c->pin_bit_mask & (1ULL << b)) {
            fake_gpio_pulldown_st[b] = c->pull_down_en ? 2 : 1;
        }
    }
    return ESP_OK;
}

int fake_gpio_pulldown(int pin)
{
    return (pin >= 0 && pin < FAKE_GPIO_MAX) ? fake_gpio_pulldown_st[pin] : 0;
}
