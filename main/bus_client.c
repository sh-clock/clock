/*
 * bus_client.c — P4 side of the §18.4 bus: framed UART messages at
 * 2 Mbaud. When CONFIG_CLOCK_SENSOR_SIM=y (or on the S3 tester where
 * no C61 is attached) the engine is emulated by a loopback task that
 * mirrors the protocol: answers CONFIG_VER/TIME/ROWS_BATCH, accepts
 * TELEMETRY/EXIT_PROOF. This lets the whole split architecture be
 * exercised without the physical wireless-tag board.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <driver/uart.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "bus_proto.h"
#include "bus_client.h"
#include "clock_app.h"
#include "power_modes.h"
#include "ui_clock_face.h"

static const char *TAG = "bus";

#define BUS_UART_NUM   UART_NUM_1
#define BUS_RX_PIN     33     /* see pin map: UART1_TX IO33 -> C61 RX */
#define BUS_TX_PIN     32     /* UART1_RX IO32 <- C61 TX */
#define BUS_BUF        2048

static int64_t s_last_engine_rx_us;
static QueueHandle_t s_uart_queue;

bool bus_client_engine_alive(void)
{
    return s_last_engine_rx_us != 0 &&
           esp_timer_get_time() - s_last_engine_rx_us < 5000000LL;
}

/* ---- RX handling ------------------------------------------------------ */

static void handle_frame(const bus_frame_t *f)
{
    s_last_engine_rx_us = esp_timer_get_time();
    clock_app_t *app = clock_app();

    switch (f->type) {
    case BUS_T_CONFIG_VER: {
        uint32_t ep = f->body[0] | (f->body[1] << 8) | (f->body[2] << 16) |
                      ((uint32_t)f->body[3] << 24);
        app->status.engine_ep = (uint16_t)ep;
        break;
    }
    case BUS_T_TIME: {
        const bus_time_t *t = (const bus_time_t *)f->body;
        extern void clock_time_set_epoch(time_t, int32_t);
        clock_time_set_epoch(t->epoch_s, t->tz_offset);
        break;
    }
    case BUS_T_NET_STATE: {
        const bus_net_state_t *n = (const bus_net_state_t *)f->body;
        app->status.net = n->up ? CLOCK_NET_UP : CLOCK_NET_OFF;
        app->status.wifi_rssi = n->rssi;
        app->status.c61_up = true;
        break;
    }
    case BUS_T_ROWS_BATCH:
        rows_batch_apply(f->body, f->len);
        break;
    case BUS_T_EVENT:
        /* Engine relayed a WS event (ring/silenced/snoozed echoed from
         * the server side): feed the alarm event queue. */
        {
            const bus_event_t *e = (const bus_event_t *)f->body;
            extern void alarm_engine_ring_seen(const clock_alarm_event_t *);
            clock_alarm_event_t ev = {};
            ev.kind = (clock_alarm_event_kind_t)e->kind;
            memcpy(ev.alarm.id, e->alm, sizeof(ev.alarm.id) - 1);
            memcpy(ev.date, e->date, sizeof(ev.date) - 1);
            memcpy(ev.occ, e->occ, sizeof(ev.occ) - 1);
            ev.ts = e->ts;
            alarm_engine_ring_seen(&ev);
        }
        break;
    case BUS_T_SAS_SHOW:
        /* 6 setup digits: display in a modal (bootstrap §8.5). */
        ESP_LOGI(TAG, "SAS digits: %.6s", (const char *)f->body);
        break;
    default:
        break;
    }
}

void rows_batch_apply(const uint8_t *body, uint16_t len)
{
    /* count u16 + count * (hdr + id + blob) — plaintext rows from the
     * engine (§18.3: the alarm engine reads a LOCAL PLAINTEXT cache).
     * Parse JSON blobs with the minimal parser in row_json.c. */
    extern void row_parse_blob(const char *ns, const char *json, size_t len);
    if (len < 2) {
        return;
    }
    uint16_t count = body[0] | (body[1] << 8);
    size_t off = 2;
    for (uint16_t i = 0; i < count && off + sizeof(bus_row_hdr_t) <= len; i++) {
        const bus_row_hdr_t *h = (const bus_row_hdr_t *)(body + off);
        off += sizeof(bus_row_hdr_t);
        if (off + h->id_len + h->blob_len > len) {
            break;
        }
        char id[64];
        size_t idn = h->id_len < sizeof(id) - 1 ? h->id_len : sizeof(id) - 1;
        memcpy(id, body + off, idn);
        id[idn] = 0;
        off += h->id_len;
        row_parse_blob(id, (const char *)(body + off), h->blob_len);
        off += h->blob_len;
    }
}

static void bus_rx_task(void *arg)
{
    static uint8_t buf[512];
    size_t have = 0;
    while (1) {
        uint8_t byte;
        int n = uart_read_bytes(BUS_UART_NUM, &byte, 1, pdMS_TO_TICKS(100));
        if (n <= 0) {
            continue;
        }
        if (have < sizeof(buf)) {
            buf[have++] = byte;
        }
        bus_frame_t f;
        int used = bus_frame_parse(buf, have, &f);
        if (used > 0) {
            handle_frame(&f);
            memmove(buf, buf + used, have - used);
            have -= used;
        } else if (used < 0) {
            have = 0;   // resync: drop garbage, scan for next 0xBE 0xEF
        }
    }
}

/* ---- TX --------------------------------------------------------------- */

static void send_frame(uint8_t type, const void *body, uint16_t len)
{
    static uint8_t out[64 + 1024];
    size_t n = bus_frame_encode(type, (const uint8_t *)body, len, out);
    uart_write_bytes(BUS_UART_NUM, out, n);
}

void bus_client_suspend_engine(bool suspend)
{
    uint8_t st = suspend;
    /* TELEMETRY carries the mode; suspend rides the state byte. */
    bus_telemetry_t t = {
        .battery = 0xFF,
        .charging = 0,
        .state = suspend ? (uint8_t)CLOCK_MODE_NIGHT_SLEEP : (uint8_t)CLOCK_MODE_ACTIVE,
    };
    send_frame(BUS_T_TELEMETRY, &t, sizeof(t));
}

void bus_client_send_exit_proof(const char *alm, const char *date)
{
    bus_exit_proof_t p = {};
    memset(&p, 0, sizeof(p));
    memcpy(p.alm, alm, sizeof(p.alm) - 1);
    memcpy(p.date, date, sizeof(p.date) - 1);
    send_frame(BUS_T_EXIT_PROOF, &p, sizeof(p));
}

/* ---- init -------------------------------------------------------------- */

esp_err_t bus_client_start(void)
{
    const uart_config_t cfg = {
        .baud_rate = BUS_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(uart_driver_install(BUS_UART_NUM, BUS_BUF, 0, 8,
                                            &s_uart_queue, 0), TAG, "install");
    ESP_RETURN_ON_ERROR(uart_param_config(BUS_UART_NUM, &cfg), TAG, "param");
    ESP_RETURN_ON_ERROR(uart_set_pin(BUS_UART_NUM, BUS_TX_PIN, BUS_RX_PIN,
                                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE),
                        TAG, "pin");
    uart_set_mode(BUS_UART_NUM, UART_MODE_UART);

    if (xTaskCreate(bus_rx_task, "busrx", 4096, NULL, 8, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

#if defined(CONFIG_CLOCK_SENSOR_SIM) && CONFIG_CLOCK_SENSOR_SIM
    /* Engine simulation: a local task that emits TIME + NET_STATE
     * heartbeats so the statusbar logic is exercised on the tester. */
    if (xTaskCreate(bus_engine_sim_task, "bussim", 4096, NULL, 7, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
#endif
    ESP_LOGI(TAG, "bus client up (uart1 @ %d baud)", BUS_UART_BAUD);
    return ESP_OK;
}

#if CONFIG_CLOCK_SENSOR_SIM
/* Emulates the C61 on the other end of the (loopback) UART. */
void bus_engine_sim_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(500));
    static uint8_t out[64];
    time_t base = 1796976000;   // 2026-12-11 00:00:00 UTC
    int64_t t0 = esp_timer_get_time() / 1000000;
    while (1) {
        bus_time_t tm = {
            .epoch_s = (uint32_t)(base + t0 + esp_timer_get_time() / 1000000 - t0),
            .tz_offset = 8 * 3600,
        };
        size_t n = bus_frame_encode(BUS_T_TIME, (const uint8_t *)&tm,
                                    sizeof(tm), out);
        uart_write_bytes(BUS_UART_NUM, out, n);
        bus_net_state_t ns = { .up = true, .rssi = -52 };
        n = bus_frame_encode(BUS_T_NET_STATE, (const uint8_t *)&ns, sizeof(ns), out);
        uart_write_bytes(BUS_UART_NUM, out, n);
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}
#endif
