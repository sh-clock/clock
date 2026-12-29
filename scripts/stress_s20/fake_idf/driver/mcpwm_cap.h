/* driver/mcpwm_cap.h — stress_s20 host fake of the MCPWM capture
 * driver (mirrors the ESP-IDF v6.1.1 API surface pps_time.c uses).
 *
 * Host model: pps_time.c registers its on_cap ISR here exactly as on
 * target; the shim MODELS the capture counter and tests DRIVE edges —
 * fake_mcpwm_advance_us() steps the counter (mod 2^32, like the real
 * 1 MHz free-running counter) and fake_mcpwm_fire_edge() invokes the
 * registered callback with a synthetic mcpwm_capture_event_data_t
 * whose cap_value is the current counter. Synthetic sequences
 * (wraparound, glitch pulses, jittered ISR latencies via the test's
 * esp_timer) exercise the REAL pps_cap_isr in main/pps_time.c — see
 * scripts/stress_s20/pps_cap_test.c.
 * SPDX-License-Identifier: GPL-3.0 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "esp_attr.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mcpwm_cap_timer_t *mcpwm_cap_timer_handle_t;
typedef struct mcpwm_cap_channel_t *mcpwm_cap_channel_handle_t;

typedef enum {
    MCPWM_CAPTURE_CLK_SRC_DEFAULT = 0,
} mcpwm_capture_clock_source_t;

typedef struct {
    int group_id;
    mcpwm_capture_clock_source_t clk_src;
    uint32_t resolution_hz;
} mcpwm_capture_timer_config_t;

typedef struct {
    int gpio_num;
    int prescale;
    struct {
        unsigned int pos_edge : 1;
        unsigned int neg_edge : 1;
        unsigned int invert_cap_signal : 1;
    } flags;
} mcpwm_capture_channel_config_t;

/* cap_value: counter latched by hardware AT the edge (post-prescale
 * ticks; prescale=1 + resolution 1 MHz => microseconds). */
typedef struct {
    uint32_t cap_value;
    uint32_t cap_edge;    /* 0 = pos edge, 1 = neg edge */
} mcpwm_capture_event_data_t;

typedef bool (*mcpwm_capture_event_cb_t)(mcpwm_cap_channel_handle_t cap_channel,
                                         const mcpwm_capture_event_data_t *edata,
                                         void *user_ctx);

typedef struct {
    mcpwm_capture_event_cb_t on_cap;
} mcpwm_capture_event_callbacks_t;

esp_err_t mcpwm_new_capture_timer(const mcpwm_capture_timer_config_t *config,
                                  mcpwm_cap_timer_handle_t *ret_cap_timer);
esp_err_t mcpwm_new_capture_channel(mcpwm_cap_timer_handle_t cap_timer,
                                    const mcpwm_capture_channel_config_t *config,
                                    mcpwm_cap_channel_handle_t *ret_cap_channel);
esp_err_t mcpwm_capture_channel_register_event_callbacks(
    mcpwm_cap_channel_handle_t cap_channel,
    const mcpwm_capture_event_callbacks_t *cbs,
    void *user_ctx);
esp_err_t mcpwm_capture_channel_enable(mcpwm_cap_channel_handle_t cap_channel);
esp_err_t mcpwm_capture_timer_enable(mcpwm_cap_timer_handle_t cap_timer);
esp_err_t mcpwm_capture_timer_start(mcpwm_cap_timer_handle_t cap_timer);

/* ---- host-test injection API (no target counterpart) ------------------
 * fake_mcpwm_reset(): forget callbacks + config, counter back to 0.
 * fake_mcpwm_set_cap(v): seed the modeled counter.
 * fake_mcpwm_advance_us(us): advance the counter by us (mod 2^32 — the
 *   real 1 MHz counter wraps every ~71.6 min; tests cross the wrap).
 * fake_mcpwm_fire_edge(): fire the registered on_cap with the CURRENT
 *   counter as cap_value; returns the callback's return value.
 * fake_mcpwm_fire_edge_at(v): set + fire in one step. */
void fake_mcpwm_reset(void);
void fake_mcpwm_set_cap(uint32_t v);
void fake_mcpwm_advance_us(int64_t us);
bool fake_mcpwm_fire_edge(void);
bool fake_mcpwm_fire_edge_at(uint32_t v);

/* captured config, for assertions */
uint32_t fake_mcpwm_resolution_hz(void);
int fake_mcpwm_prescale(void);
bool fake_mcpwm_pos_edge(void);
bool fake_mcpwm_neg_edge(void);
int fake_mcpwm_gpio(void);

#ifdef __cplusplus
}
#endif
