/*
 * status_display.c — SSD1306 statusbar (plan):
 *   line 1: GPS signal intensity | estimated uncertainty (live)
 *   line 2: WiFi + C61 status (on/off, signal quality)
 *   line 3: time to next alarm (HH:MM)
 *
 * 0.91" I2C OLED = 128x32 (4 pages). Font: 5x8 ASCII columns.
 * Real driver writes GDDRAM over I2C (addr 0x3C); sim writes the same
 * emulated GDDRAM — identical layout code either way.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <string.h>
#include <esp_log.h>

#include "clock_app.h"
#include "sensor_hal.h"
#include "status_display.h"
#include "status_font.h"
#include "pps_time.h"

static const char *TAG = "statusbar";

static void draw_char(uint8_t *gddram, int col, int page, char c)
{
    if (c < 0x20 || c > 0x7E) {
        c = '?';
    }
    const uint8_t *g = status_font_glyph(c);
    for (int x = 0; x < 5; x++) {
        if (col + x < 128) {
            gddram[page * 128 + col + x] = g[x];
        }
    }
}

static void draw_str(uint8_t *gddram, int col, int page, const char *s)
{
    for (; *s && col < 128; s++, col += 6) {
        draw_char(gddram, col, page, *s);
    }
}

void status_display_render_gddram(uint8_t *gddram, const clock_status_t *st, const clock_sensors_t *sn)
{
    memset(gddram, 0, 128 * 4);   // 128x32 = 4 pages

    /* Line 1: GPS signal + uncertainty + PPS discipline (S41: pps
     * accessors were advertised but never rendered). 'D' = disciplined. */
    char line[26];
    if (sn->gps_connected) {
        snprintf(line, sizeof(line), "GPS:%d%% +-%lum %c",
                 (int)(100 * sn->gps_signal / 4), sn->gps_uncertainty,
                 pps_count() > 0 ? 'D' : ' ');
    } else {
        snprintf(line, sizeof(line), "GPS:---- (disconn)");
    }
    draw_str(gddram, 0, 0, line);

    /* Line 2: WiFi + C61 status (on/off + quality) */
    if (!st->c61_up) {
        snprintf(line, sizeof(line), "C61:DOWN WIFI:--");
    } else if (st->wifi_rssi == INT8_MIN) {
        /* net down (bus_client clears the rssi): honest no-signal
         * dashes instead of a stale pre-dropout percentage */
        snprintf(line, sizeof(line), "C61:UP WIFI:--");
    } else {
        int pct = st->wifi_rssi <= -100 ? 0 : (st->wifi_rssi >= -50 ? 100 :
                 (100 * (st->wifi_rssi + 100) / 50));
        snprintf(line, sizeof(line), "C61:UP WIFI:%d%%", pct);
    }
    draw_str(gddram, 0, 1, line);

    /* Line 3: time to next alarm (HH:MM) */
    if (st->next_alarm_ts == 0) {
        draw_str(gddram, 0, 2, "ALARM:none");
    } else {
        /* next_alarm_ts is the UTC epoch of the firing moment
         * (alarm_engine_next_ts), so countdown = next - UTC now. The
         * wall clock (epoch + tz offset) must NOT be used here: the
         * alarm fires when wall time hits hh:mm, whose UTC epoch is
         * next_alarm_ts — the tz offset cancels out. */
        long delta = (long)st->next_alarm_ts - (long)clock_time_epoch();
        if (delta < 0) {
            delta = 0;
        }
        snprintf(line, sizeof(line), "ALARM:%02ld:%02ld",
                 (long)(delta / 3600), ((long)delta % 3600) / 60);
        draw_str(gddram, 0, 2, line);
    }
}

/* GDDRAM target: set by the real I2C driver (ssd1306_hw.c) or the sim
 * (sim_hw.c); the host visual harness sets its own buffer. */
static uint8_t *s_target_gddram;

void status_display_target_gddram_set(uint8_t *g)
{
    s_target_gddram = g;
}

void status_display_render(const clock_status_t *st, const clock_sensors_t *sn)
{
    if (s_target_gddram) {
        status_display_render_gddram(s_target_gddram, st, sn);
    }
}
