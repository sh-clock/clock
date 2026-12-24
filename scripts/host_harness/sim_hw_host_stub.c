/* sim_hw_host_stub.c — host-harness stand-in for main/sim_hw.c so the
 * REAL main/sensors_sim.c (and its fault-injection knobs) can be
 * compiled and exercised by the host visual harness: sensors_sim.c
 * references the sim_hw emulator API, vTaskDelay (its GPS task) and
 * gt911_inject_sample (the GT911 fault knob). On the host there is no
 * emulator to drive — every entry point is an honest no-op / state
 * tracker; nothing here affects rendering. */
#include <string.h>
#include <stdio.h>

#include "sim_hw.h"
#include "gt911.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* freertos (host): the fake task.h has no vTaskDelay — the sim's GPS
 * pump task loop is never spawned on host, but it must link. */
void vTaskDelay(TickType_t ticks) { (void)ticks; }

/* sim_hw screen (no framebuffer on host — nothing renders through it) */
uint8_t *sim_hw_screen_fb(void) { return NULL; }
void sim_hw_screen_power(bool on) { (void)on; }
void sim_hw_screen_blit(const uint8_t *rgb, uint16_t x, uint16_t y,
                        uint16_t w, uint16_t h)
{ (void)rgb; (void)x; (void)y; (void)w; (void)h; }
void sim_hw_screen_snapshot(const char *path) { (void)path; }

/* WS2812 / audio envelope: state trackers only (host asserts nothing) */
static uint8_t s_ws[SIM_HW_WS2812_N][3];
esp_err_t sim_hw_ws2812_init(void) { return ESP_OK; }
void sim_hw_ws2812_flash(bool on) { (void)on; }
void sim_hw_ws2812_power(bool on) { (void)on; }
const uint8_t (*sim_hw_ws2812_pixels(void))[3] { return s_ws; }

static int s_audio_vol;
esp_err_t sim_hw_audio_init(void) { return ESP_OK; }
void sim_hw_audio_ramp_start(int target_pct, int ramp_seconds)
{ (void)ramp_seconds; s_audio_vol = target_pct; }
void sim_hw_audio_ramp_stop(void) { s_audio_vol = 0; }
int sim_hw_audio_volume(void) { return s_audio_vol; }
const int *sim_hw_audio_envelope(int *len) { *len = 0; return NULL; }

/* SSD1306 statusbar: the harness renders the statusbar itself through
 * status_display_render() into its own GDDRAM buffer. */
static uint8_t s_gddram[128 * 8];
esp_err_t sim_hw_ssd1306_init(void) { return ESP_OK; }
void sim_hw_ssd1306_statusbar(const clock_status_t *st,
                              const clock_sensors_t *sn)
{ (void)st; (void)sn; }
const uint8_t *sim_hw_ssd1306_gddram(void) { return s_gddram; }
void sim_hw_ssd1306_snapshot(const char *path) { (void)path; }

void pps_sim_edge(void) { /* pps_time is faked by the harness */ }

esp_err_t sim_hw_touch_init(void) { return ESP_OK; }
void sim_hw_touch_post(int32_t x, int32_t y, bool pressed)
{ (void)x; (void)y; (void)pressed; }

/* GT911: the host harness does not link gt911_touch.c (no indev);
 * the fault knob's RELEASED-sample injection lands here. */
static gt911_sample_t s_gt;
void gt911_inject_sample(const gt911_sample_t *in)
{
    if (in) {
        s_gt = *in;
    }
}
void gt911_get_sample(gt911_sample_t *out)
{
    if (out) {
        *out = s_gt;
    }
}
void gt911_touch_map(int32_t raw_x, int32_t raw_y,
                     int32_t *logical_x, int32_t *logical_y)
{ (void)raw_x; (void)raw_y; (void)logical_x; (void)logical_y; }

/* ---- in-memory NVS fake (wake_word.c template store) ---- */
#include "nvs.h"
esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h)
{ (void)ns; (void)mode; if (h) { *h = 1; } return 0; }
static struct { char key[16]; uint8_t data[512]; size_t len; } g_nvs[8];
static size_t g_nvs_n;
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    (void)h;
    for (size_t i = 0; i < g_nvs_n; i++) {
        if (strcmp(g_nvs[i].key, key) == 0) {
            if (*len < g_nvs[i].len) { return 6; }
            memcpy(out, g_nvs[i].data, g_nvs[i].len);
            *len = g_nvs[i].len;
            return 0;
        }
    }
    return 2;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *in, size_t len)
{
    (void)h;
    size_t i;
    for (i = 0; i < g_nvs_n; i++) {
        if (strcmp(g_nvs[i].key, key) == 0) { break; }
    }
    if (i == g_nvs_n) {
        if (i >= 8) { return 1; }
        snprintf(g_nvs[i].key, sizeof(g_nvs[i].key), "%s", key);
        g_nvs_n++;
    }
    if (len > sizeof(g_nvs[i].data)) { return 6; }
    memcpy(g_nvs[i].data, in, len);
    g_nvs[i].len = len;
    return 0;
}
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    (void)h;
    for (size_t i = 0; i < g_nvs_n; i++) {
        if (strcmp(g_nvs[i].key, key) == 0) {
            memmove(&g_nvs[i], &g_nvs[i + 1],
                    (g_nvs_n - i - 1) * sizeof(g_nvs[0]));
            g_nvs_n--;
            return 0;
        }
    }
    return 2;
}
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return 0; }
void nvs_close(nvs_handle_t h) { (void)h; }
