/*
 * display.c — panel bring-up + sim framebuffer. P4: MIPI-DSI ST7701S
 * (private/display_p4.inc). S3 hw: SPI ILI9488 MSP3520 (private/
 * display_s3.inc). Sim builds (S3 tester + CONFIG_CLOCK_SENSOR_SIM):
 * LVGL 9 renders to the emulated panel so host tests can snapshot
 * pixels. Sim/P4 keep the 480x800 logical canvas; S3 hw gives a
 * 480x320 landscape canvas.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <esp_log.h>
#include <esp_err.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <lvgl.h>

#include "display.h"
#include "sim_hw.h"
#include "gt911.h"

static const char *TAG = "display";

/* LVGL is not thread-safe: one mutex guards every LVGL call that is not
 * inside the pump task itself. display_lock() is the public API for the
 * ui_tick/statusbar/alarm tasks. */
static SemaphoreHandle_t s_lv_mutex;

void display_lock(void)
{
    if (s_lv_mutex) {
        xSemaphoreTake(s_lv_mutex, portMAX_DELAY);
    }
}

void display_unlock(void)
{
    if (s_lv_mutex) {
        xSemaphoreGive(s_lv_mutex);
    }
}

#if CONFIG_IDF_TARGET_ESP32P4 && !CONFIG_CLOCK_SENSOR_SIM

/* Real panel: Waveshare 4.3" DSI (ST7701S) 480x800 RGB888, 2 lanes.
 * Implementation in private/display_p4.inc (keeps DSI headers out of
 * the sim path). */
#include "display_p4.inc"

esp_err_t display_init(void)
{
    return display_p4_init();
}

void display_set_backlight(uint8_t pct)
{
    display_p4_backlight(pct);
}

void display_power(bool on)
{
    display_p4_power(on);
}

#elif CONFIG_IDF_TARGET_ESP32S3 && !CONFIG_CLOCK_SENSOR_SIM

/* Real panel (S3 tester): MSP3520 3.5" SPI TFT (ILI9488, 320x480
 * portrait-native, RGB565) on a manual-pump LVGL pipeline.
 * Implementation in private/display_s3.inc (keeps SPI/LCD headers out
 * of the sim path). */
#include "display_s3.inc"

esp_err_t display_init(void)
{
    return display_s3_init();
}

void display_set_backlight(uint8_t pct)
{
    display_s3_backlight(pct);
}

void display_power(bool on)
{
    display_s3_power(on);
}

#else

/* Sim/S3: LVGL renders into a draw buffer; flush blits into the
 * emulated panel. A FreeRTOS task pumps lv_timer.
 * Color format is FORCED to RGB888 to match the ST7701S panel emulator
 * (3 bytes/pixel) — the IDF default is RGB565 which mismatches the
 * framebuffer stride and channel order. */
static uint8_t s_draw[SIM_HW_SCREEN_W * 16 * 3];
static lv_display_t *s_disp;
static bool s_backlight = true;

static void sim_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    /* LVGL RGB888 in-memory byte order is B,G,R (verified empirically);
     * the emulated panel framebuffer is R,G,B — swap in place. */
    const int w = area->x2 - area->x1 + 1;
    const int h = area->y2 - area->y1 + 1;
    if (w > 0 && h > 0) {
        size_t n = (size_t)w * h;
        uint8_t *p = px;
        for (size_t i = 0; i < n; i++, p += 3) {
            uint8_t b0 = p[0];
            p[0] = p[2];
            p[2] = b0;
        }
        sim_hw_screen_blit(px, area->x1, area->y1, w, h);
    }
    lv_display_flush_ready(disp);
}

static void lv_pump_task(void *arg)
{
    /* Own the tick inline: a lv_tick_set_cb that returns a constant
     * freezes lv_tick_elaps at 0 => no LVGL timer ever fires. */
    while (1) {
        display_lock();
        lv_tick_inc(10);
        uint32_t next = lv_timer_handler();
        display_unlock();
        vTaskDelay(pdMS_TO_TICKS(next > 10 ? 10 : (next ? next : 5)));
    }
}

/* Sim touch indev: the sim touch source (sim_hw.c) injects logical
 * samples via gt911_inject_sample(); this read cb pulls them out —
 * exactly the pipeline the real-hw GT911 indev uses, so QEMU/harness
 * drives the UI through the same LVGL input path. */
static void sim_touch_indev_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    gt911_sample_t s;
    gt911_get_sample(&s);
    data->point.x = s.x;
    data->point.y = s.y;
    data->state = s.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

esp_err_t display_init(void)
{
    s_lv_mutex = xSemaphoreCreateMutex();
    if (!s_lv_mutex) {
        return ESP_ERR_NO_MEM;
    }
    lv_init();
    /* Allocate the emulated panel framebuffer NOW: blit/snapshot
     * silently no-op while s_fb is NULL. */
    (void)sim_hw_screen_fb();
    s_disp = lv_display_create(SIM_HW_SCREEN_W, SIM_HW_SCREEN_H);
    if (!s_disp) {
        return ESP_FAIL;
    }
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB888);
    lv_display_set_flush_cb(s_disp, sim_flush);
    lv_display_set_buffers(s_disp, s_draw, NULL, sizeof(s_draw),
                            LV_DISPLAY_RENDER_MODE_PARTIAL);
    if (xTaskCreate(lv_pump_task, "lvgl", 8192, NULL, 6, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
#if CONFIG_CLOCK_SENSOR_SIM
    /* Touch input: sim source file/hook -> gt911_inject_sample() ->
     * the indev below. Started only under the ONE sim flag. */
    lv_indev_t *indev = lv_indev_create();
    if (!indev) {
        return ESP_FAIL;
    }
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, sim_touch_indev_read);
    lv_indev_set_display(indev, s_disp);
    esp_err_t terr = sim_hw_touch_init();
    if (terr != ESP_OK) {
        ESP_LOGW(TAG, "sim touch source failed: %s",
                 esp_err_to_name(terr));
    }
#endif
    ESP_LOGI(TAG, "sim display up (%dx%d)", SIM_HW_SCREEN_W, SIM_HW_SCREEN_H);
    return ESP_OK;
}

void display_set_backlight(uint8_t pct)
{
    s_backlight = pct > 0;
}

void display_power(bool on)
{
    sim_hw_screen_power(on);
}

#endif
