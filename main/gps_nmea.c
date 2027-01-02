/*
 * gps_nmea.c — GPS UART2 NMEA pump (AN3126 / u-blox M10, 38400 baud —
 * the M10 SPG 5.x UART1 default). Parses $GxRMC + $GxGGA minimal fields: date/time, fix,
 * satellites, HDOP-derived uncertainty. Sets the epoch via
 * clock_time_set_epoch (NMEA = initial time; 1PPS + MCPWM discipline
 * refines it — protocol: "NTP completely unnecessary").
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <driver/uart.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "clock_model.h"
#include "clock_app.h"
#include "sensor_hal.h"
#include "pps_time.h"

static const char *TAG = "gps";

#define GPS_UART UART_NUM_2
#define GPS_BUF 512

static int64_t s_last_line_us;   /* esp_timer time of last $G line */

/* field index -> string (in-place NUL splitting). Keeps the checksum
 * tail (after '*') reachable via *chk for the caller. */
static int field_split(char *line, char **fields, int max, char **chk)
{
    int n = 0;
    char *p = line;
    fields[n++] = p;
    while (*p && n < max) {
        if (*p == ',') {
            *p = 0;
            fields[n++] = p + 1;
        } else if (*p == '*') {
            *p = 0;
            *chk = p + 1;
            break;
        }
        p++;
    }
    return n;
}

/* NMEA checksum: 8-bit XOR of every char between '$' and '*'.
 * Mandatory (gpsd, TinyGPSPlus) — one glitched byte on this UART
 * would otherwise step the epoch arbitrarily. */
static bool nmea_checksum_ok(const char *line, const char *chk)
{
    if (!chk || !*chk || !*(chk + 1)) {
        return false;
    }
    uint8_t want = 0;
    for (const char *p = line + 1; *p && *p != '*'; p++) {
        want ^= (uint8_t)*p;
    }
    int hi = toupper((unsigned char)chk[0]);
    int lo = toupper((unsigned char)chk[1]);
    int hv = (hi >= '0' && hi <= '9') ? hi - '0' : (hi >= 'A' && hi <= 'F') ? hi - 'A' + 10 : -1;
    int lv = (lo >= '0' && lo <= '9') ? lo - '0' : (lo >= 'A' && lo <= 'F') ? lo - 'A' + 10 : -1;
    return hv >= 0 && lv >= 0 && (hv * 16 + lv) == want;
}

static bool digits_only(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    return true;
}

static bool parse_time_date(const char *hhmmss, const char *ddmmyy,
                            time_t *out)
{
    if (strlen(hhmmss) < 6 || strlen(ddmmyy) < 6) {
        return false;
    }
    if (!digits_only(hhmmss, 6) || !digits_only(ddmmyy, 6)) {
        return false;   /* garbage byte -> wild timegm() epoch step */
    }
    struct tm tmv = { 0 };
    tmv.tm_hour = (hhmmss[0]-'0')*10 + (hhmmss[1]-'0');
    tmv.tm_min  = (hhmmss[2]-'0')*10 + (hhmmss[3]-'0');
    tmv.tm_sec  = (hhmmss[4]-'0')*10 + (hhmmss[5]-'0');
    tmv.tm_mday = (ddmmyy[0]-'0')*10 + (ddmmyy[1]-'0');
    tmv.tm_mon  = (ddmmyy[2]-'0')*10 + (ddmmyy[3]-'0') - 1;
    int yy      = (ddmmyy[4]-'0')*10 + (ddmmyy[5]-'0');
    tmv.tm_year = yy + 100;   // 20xx
    *out = timegm(&tmv);
    return true;
}

static void update_snapshot_gnss(bool fix, int sats, uint32_t unc,
                                 bool connected)
{
    clock_sensors_t sn;
    /* Locked read-modify-write: this task is the seqlock's SECOND
     * writer (the sensor task is the first) — wave-10 P1. */
    clock_sensors_write_begin(&sn);
    sn.gps_fix = fix;
    sn.gps_sats = (uint8_t)(sats > 255 ? 255 : sats);
    sn.gps_uncertainty = unc;
    sn.gps_connected = connected;
    sn.gps_signal = !fix ? 0 : (sats >= 9 ? 4 : (sats >= 8 ? 3 :
                   (sats >= 7 ? 2 : 1)));
    clock_sensors_write_commit(&sn);
}

void sensor_hal_gps_task(void *arg)
{
    const uart_config_t cfg = {
        .baud_rate = SENSOR_HAL_UART2_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    uart_driver_install(GPS_UART, GPS_BUF, 0, 0, NULL, 0);
    uart_param_config(GPS_UART, &cfg);
    uart_set_pin(GPS_UART, SENSOR_HAL_UART2_TX, SENSOR_HAL_UART2_RX,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);

    static char line[128];
    size_t ln = 0;
    uint8_t ch;
    while (1) {
        int n = uart_read_bytes(GPS_UART, &ch, 1, pdMS_TO_TICKS(200));
        if (n <= 0) {
            /* Dead-GNSS watchdog (honest reporting): the module talks
             * ~1/s, so 60 s of silence (generous vs cold-start gaps)
             * means it is gone/unplugged. Drop fix/signal/connected,
             * keep the stale sats/uncertainty — status_display dashes
             * them out via gps_connected. The epoch is NOT touched:
             * pps_time owns the phase and a stale epoch with PPS
             * ticking stays valid. */
            if (s_last_line_us != 0 &&
                esp_timer_get_time() - s_last_line_us > 60000000LL) {
                clock_sensors_t sn;
                clock_sensors_load(&sn);
                if (sn.gps_connected) {
                    /* stale sats/uncertainty pass through unchanged */
                    update_snapshot_gnss(false, sn.gps_sats,
                                         sn.gps_uncertainty, false);
                    ESP_LOGW(TAG, "no NMEA for 60 s — GPS disconnected");
                }
            }
            continue;
        }
        if (ch == '\r') {
            continue;
        }
        if (ch == '\n') {
            line[ln] = 0;
            ln = 0;
            if (strncmp(line, "$G", 2) == 0) {
                /* Alive-stamp for the watchdog above: any $G line,
                 * valid fields or not — if the module talks, it lives. */
                s_last_line_us = esp_timer_get_time();
                char *chk = NULL;
                char *fields[20];
                int nf = field_split(line, fields, 20, &chk);
                if (!nmea_checksum_ok(line, chk)) {
                    continue;   /* glitched sentence: never trust its time */
                }
                /* RMC: time(1) status(2) date(9). GGA: time(1) fix(6)
                 * sats(7) hdop(8). */
                if (nf >= 10 && strstr(line, "RMC")) {
                    time_t t;
                    if (fields[2][0] == 'A' &&
                        parse_time_date(fields[1], fields[9], &t)) {
                        clock_time_set_epoch(t, 0);   // NMEA is UTC
                        /* Keep sats/uncertainty from GGA: preserve
                         * (locked RMW — second seqlock writer, P1). */
                        clock_sensors_t sn;
                        clock_sensors_write_begin(&sn);
                        sn.gps_fix = true;
                        sn.gps_connected = true;
                        if (!sn.gps_signal) {
                            sn.gps_signal = 1;   /* fix w/o GGA yet */
                        }
                        clock_sensors_write_commit(&sn);
                    }
                } else if (nf >= 9 && strstr(line, "GGA")) {
                    int sats = atoi(fields[7]);
                    float hdop = atof(fields[8]);
                    bool fix = fields[6][0] != '0' && fields[6][0] != 0;
                    /* rough 2D uncertainty, METERS: hdop x 2.5 m ~ 1-sigma DRMS (UERE 2.5m)
                     * (the old ×25 produced decimeters printed as m —
                     * 10× inflated on the statusbar). */
                    uint32_t unc = fix ? (uint32_t)(hdop * 2.5f) : 0;
                    update_snapshot_gnss(fix, sats, unc, true);
                }
            }
            continue;
        }
        if (ln < sizeof(line) - 1) {
            line[ln++] = ch;
        }
    }
}
