/*
 * bus_server.c — C61 side of the §18.4 bus: framed UART at 2 Mbaud,
 * the mirror of bus_client.c on the P4.
 *
 * C61 UART1 on IO4/IO5 (wireless-tag module routing to the P4's
 * IO14/IO15). Handles incoming TELEMETRY (night-mode radio suspend),
 * EXIT_PROOF (seal with occ and relay), OTA_BEGIN/COMMIT, SAS_CONFIRM.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <driver/uart.h>
#include <esp_log.h>
#include <esp_check.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

#include "bus_proto.h"
#include "bus_server.h"
#include "crypto_engine.h"
#include "clock_model.h"
#include "setup_channel.h"
#include "ota_engine.h"
#include "ws_client.h"

static const char *TAG = "bussrv";

#define BUS_UART UART_NUM_1
#define BUS_TX_PIN 4
#define BUS_RX_PIN 5
#define BUS_RX_MAX 1104

static volatile bool s_radios_suspended;

/* bounded copy helper (local, mirrors the ws_client.c pattern) */
static void ws_strlcpy(char *dst, size_t cap, const char *src)
{
    size_t l = strlen(src);
    if (l >= cap) {
        l = cap - 1;
    }
    memcpy(dst, src, l);
    dst[l] = 0;
}

bool bus_server_radios_suspended(void)
{
    return s_radios_suspended;
}

/* TX mutex: send_frame() is called concurrently from net_task
 * (NET_STATE/CONFIG_VER/ROWS_BATCH), the ws_task (EVENT), the WiFi
 * event handler (NET_STATE on disconnect) and the heartbeat task;
 * the shared static out buffer below is not reentrant. Mirrors the
 * client's s_tx_lock pattern (bus_client.c). */
static SemaphoreHandle_t s_tx_lock;

static void send_frame(uint8_t type, const void *body, uint16_t len)
{
    if (s_tx_lock) {
        xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    }
    static uint8_t out[16 + BUS_RX_MAX];
    size_t n = bus_frame_encode(type, (const uint8_t *)body, len, out);
    uart_write_bytes(BUS_UART, out, n);
    if (s_tx_lock) {
        xSemaphoreGive(s_tx_lock);
    }
}

static void handle_frame(const bus_frame_t *f)
{
    switch (f->type) {
    case BUS_T_TELEMETRY: {
        if (f->len < sizeof(bus_telemetry_t)) {
            break;
        }
        bus_telemetry_t t;
        memcpy(&t, f->body, sizeof(t));
        /* NIGHT modes => quiesce WiFi radios (§18.4/plan: radios off). */
        bool night = t.state == (uint8_t)CLOCK_MODE_NIGHT_STANDBY ||
                     t.state == (uint8_t)CLOCK_MODE_NIGHT_SLEEP;
        /* §10 status "state": map the app power mode on the engine
         * (present/away/night; bus_server is the TELEMETRY consumer). */
        ws_client_set_presence(t.state);
        if (night != s_radios_suspended) {
            s_radios_suspended = night;
            ESP_LOGI(TAG, "app mode=%u -> radios %s", t.state,
                     night ? "SUSPENDED" : "resumed");
            extern void net_client_set_radios(bool on);
            net_client_set_radios(!night);
        }
        break;
    }
    case BUS_T_EXIT_PROOF: {
        if (f->len < sizeof(bus_exit_proof_t)) {
            break;
        }
        bus_exit_proof_t p;
        memcpy(&p, f->body, sizeof(p));
        /* §18.3/§18.4: the engine SEALS the proof (occ = HMAC under
         * K_c2u, which only the C61 holds) and validates it against the
         * outstanding require_exit occurrence — a match stops the
         * escalation on the P4 via BUS_T_EXIT_PROOF_SEALED. NEVER sent
         * on the WS: §10 forbids a clock-class connection from
         * originating exit_proof (the DO would drop it anyway). */
        ESP_LOGI(TAG, "local exit proof %s %s", p.alm, p.date);
        ws_client_proof_local(p.alm, p.date);
        break;
    }
    case BUS_T_ALARM_EVENT: {
        /* v5.6 §10 wiring: the P4 alarm engine's ring/silenced/snoozed/
         * missed emissions -> WS radar (queued; never blocks the bus RX
         * task, L4). */
        if (f->len >= sizeof(bus_event_t)) {
            bus_event_t e;
            memcpy(&e, f->body, sizeof(e));
            ws_client_send_alarm_event(e.kind, e.alm, e.date, e.ts,
                                       !!(e.flags & BUS_EVENT_F_REQUIRE_EXIT));
        }
        break;
    }
    case BUS_T_OTA_ACK:
        /* v5.5 §18.4: per-step ack from the P4 — queued for the
         * streaming task (ota_engine.c owns the stop-and-wait logic). */
        if (f->len >= sizeof(bus_ota_ack_t)) {
            bus_ota_ack_t a;
            memcpy(&a, f->body, sizeof(a));
            ota_engine_on_ack(&a);
        }
        break;
    case BUS_T_OTA_START:
        /* v5.5 §18.4: the P4 accepted an offer and asked the engine
         * to stream it — MAC-verified + spawned by ota_engine.c. */
        if (f->len >= sizeof(bus_ota_start_t)) {
            bus_ota_start_t s;
            memcpy(&s, f->body, sizeof(s));
            ota_engine_on_start(&s);
        }
        break;
    case BUS_T_SAS_CONFIRM:
        /* §8.5 step 3: the user compared the digits (SAS_SHOW) on the
         * clock display and the CLI and answered. ok=1 arms the
         * sealed-payload phase; ok=0 tears the session down with a
         * fresh ephemeral. */
        if (f->len >= 1) {
#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
            setup_channel_on_confirm(!!f->body[0]);
#else
            ESP_LOGW(TAG, "SAS_CONFIRM ignored (CLOCK_SETUP_CHANNEL off)");
#endif
        }
        break;
    case BUS_T_SETUP_SEALED:
        /* §8.5 step 4: the CLI's sealed {"aes1","auth_clock"} blob
         * (AES-256-GCM under K_setup, AAD "setup"), relayed OPAQUELY by
         * the P4 — it holds no key that could open it. A failed GCM
         * tag / malformed payload / wrong state is dropped inside,
         * never acknowledged. */
#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
        setup_channel_on_sealed(f->body, f->len);
#else
        ESP_LOGW(TAG, "SETUP_SEALED ignored (CLOCK_SETUP_CHANNEL off)");
#endif
        break;
    case BUS_T_ROWS_ACK:
        /* Reserved §18.4 sketch slot: no engine consumer exists (rows
         * are fire-and-forget; the P4's cache is its own authority). */
        ESP_LOGI(TAG, "ROWS_ACK received (no consumer)");
        break;
    case BUS_T_SETUP_REQUEST:
        /* §8.5 step 1: the CLI's EPHEMERAL X25519 public, relayed by
         * the P4 as a courier — the engine derives K_setup + the SAS
         * digits and relays them to the display. */
#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
        setup_channel_on_request(f->body, f->len);
#else
        ESP_LOGW(TAG, "SETUP_REQUEST ignored (CLOCK_SETUP_CHANNEL off)");
#endif
        break;
    case BUS_T_OTA_BUS_KEY_ACK:
        /* v5.11 (wave-7 F4): the P4's proof-of-hold for the K_ota_bus
         * export — first 8 bytes of HMAC-SHA256(K_ota_bus,
         * "ota-bus-ack"). setup_channel.c verifies it against the key
         * it persisted at pairing; the ack-timeout watcher there owns
         * the single re-export. */
#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
        setup_channel_on_ota_bus_ack(f->body, f->len);
#else
        ESP_LOGW(TAG, "OTA_BUS_KEY_ACK ignored (CLOCK_SETUP_CHANNEL off)");
#endif
        break;
    default:
        break;
    }
}

static void bus_rx_task(void *arg)
{
    static uint8_t buf[BUS_RX_MAX];
    size_t have = 0;
    while (1) {
        int n = uart_read_bytes(BUS_UART, buf + have, sizeof(buf) - have,
                                pdMS_TO_TICKS(100));
        if (n > 0) {
            have += (size_t)n;
        }
        if (have == 0) {
            continue;
        }
        bus_frame_t f;
        int used = bus_frame_parse(buf, have, &f);
        if (used > 0) {
            handle_frame(&f);
            memmove(buf, buf + used, have - used);
            have -= (size_t)used;
            continue;
        }
        if (used == 0 && have >= sizeof(buf) - 1) {
            /* corrupted length pins have at buffer-full forever (B1) */
            size_t next = 1;
            while (next < have - 1) {
                if (buf[next] == BUS_MAGIC0 && buf[next + 1] == BUS_MAGIC1) break;
                next++;
            }
            memmove(buf, buf + next, have - next);
            have -= next;
        }
        if (used < 0) {
            size_t next = 1;
            while (next < have - 1) {
                if (buf[next] == BUS_MAGIC0 && buf[next + 1] == BUS_MAGIC1) {
                    break;
                }
                next++;
            }
            memmove(buf, buf + next, have - next);
            have -= next;
        }
    }
}

/* Periodic heartbeat: the P4's bus_client_engine_alive() is a 5 s RX
 * window, so the engine must speak unprompted. On hardware nothing
 * else TXes for minutes at a stretch (NET_SYNC_PERIOD_S is 300 s,
 * NET_STATE only fires on WiFi events), leaving the statusbar stuck
 * at C61:DOWN. Sending during radio suspension is fine — the UART is
 * not a radio. */
static void heartbeat_task(void *arg)
{
    while (1) {
        uint8_t flags = (crypto_engine_provisioned() ? 1 : 0) |
                        (bus_server_radios_suspended() ? 2 : 0);
        send_frame(BUS_T_HEARTBEAT, &flags, 1);
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

esp_err_t bus_server_start(void)
{
    const uart_config_t cfg = {
        .baud_rate = BUS_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(uart_driver_install(BUS_UART, 4096, 0, 0, NULL, 0),
                        TAG, "install");
    ESP_RETURN_ON_ERROR(uart_param_config(BUS_UART, &cfg), TAG, "param");
    ESP_RETURN_ON_ERROR(uart_set_pin(BUS_UART, BUS_TX_PIN, BUS_RX_PIN,
                                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE),
                        TAG, "pin");
    s_tx_lock = xSemaphoreCreateMutex();
    if (!s_tx_lock) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(bus_rx_task, "bussrx", 4096, NULL, 8, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(heartbeat_task, "busbeat", 2048, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "bus server up (uart1 @ %d baud, pins %d/%d)",
             BUS_UART_BAUD, BUS_TX_PIN, BUS_RX_PIN);
    return ESP_OK;
}

void bus_server_net_state(bool up, int8_t rssi)
{
    bus_net_state_t n = { .up = up ? 1 : 0, .rssi = rssi };
    send_frame(BUS_T_NET_STATE, (const uint8_t *)&n, sizeof(n));
}

void bus_server_config_ver(uint32_t ep)
{
    uint8_t body[4] = {
        (uint8_t)(ep), (uint8_t)(ep >> 8), (uint8_t)(ep >> 16), (uint8_t)(ep >> 24)
    };
    send_frame(BUS_T_CONFIG_VER, body, 4);
}

void bus_server_time(uint32_t epoch, int32_t tz_off)
{
    bus_time_t t = { .epoch_s = epoch, .subsec = 0, .tz_offset = tz_off };
    send_frame(BUS_T_TIME, (const uint8_t *)&t, sizeof(t));
}

void bus_server_rows_batch(const uint8_t *body, uint16_t len)
{
    /* body layout produced by net_rows.c (count + rows); forwarded as-is. */
    send_frame(BUS_T_ROWS_BATCH, body, len);
}

void bus_server_setup_announce(const bus_setup_announce_t *a)
{
    send_frame(BUS_T_SETUP_ANNOUNCE, (const uint8_t *)a, sizeof(*a));
}

/* §8.5 step 3 (split clock): relay the engine's SAS digits to the P4
 * display. Body = 6 ASCII digits + NUL (7 bytes). The digits are
 * public BY DESIGN — they are shown to the user for comparison; NO key
 * material (K_setup/AES1/AUTH_CLOCK) ever rides this or any frame the
 * engine sends (audited by the §8.5 host selftest). */
void bus_server_sas_show(const char digits[7])
{
    send_frame(BUS_T_SAS_SHOW, (const uint8_t *)digits, 7);
}

void bus_server_ota_key(const bus_ota_key_t *k)
{
    send_frame(BUS_T_OTA_KEY, (const uint8_t *)k, sizeof(*k));
}

/* v5.10 (F4) / v5.11 (wave-7 F4): the pairing path (setup_channel.c
 * sealed_install) hands the freshly generated K_ota_bus to the P4.
 * Raw 32 bytes on the wire: the bus is on-board and unauthenticated —
 * physical, out of scope (§18.5) — the same trust the plaintext
 * ROWS_BATCH rows already ride on. Persisted engine-side BEFORE this
 * is called. Since v5.11 the P4 answers with BUS_T_OTA_BUS_KEY_ACK
 * (proof-of-hold HMAC) and setup_channel.c's watcher re-exports once
 * on timeout before reporting a desync — a lost frame no longer
 * silently splits the two stores until the next re-pair. */
void bus_server_ota_bus_key(const uint8_t k_ota_bus[32])
{
    send_frame(BUS_T_OTA_BUS_KEY, k_ota_bus, 32);
}

/* v5.5: the offer body is ver + HMAC under K_ota_bus (bus_ota_avail_t,
 * sealed by ota_engine.c) — the sender stays crypto-free, mirroring
 * bus_server_ota_key. */
void bus_server_ota_avail(const bus_ota_avail_t *a)
{
    send_frame(BUS_T_OTA_AVAIL, (const uint8_t *)a, sizeof(*a));
}

/* v5.5 §18.4 bus-streaming OTA, engine -> P4. BEGIN/COMMIT are
 * pre-sealed by ota_engine.c under K_ota_bus; the block body is packed
 * per-frame ({seq, len, data[len]}, 6+len bytes — NOT the padded
 * struct) so the last block may carry a short tail; abort carries the
 * one-byte reason. */
void bus_server_ota_begin(const bus_ota_begin_t *b)
{
    send_frame(BUS_T_OTA_BEGIN, (const uint8_t *)b, sizeof(*b));
}

void bus_server_ota_block(uint32_t seq, const uint8_t *data, uint16_t len)
{
    if (len == 0 || len > BUS_OTA_BLOCK_DATA_MAX) {
        return;   /* caller constructs blocks by construction; refuse */
    }
    uint8_t body[6 + BUS_OTA_BLOCK_DATA_MAX];
    body[0] = (uint8_t)(seq);
    body[1] = (uint8_t)(seq >> 8);
    body[2] = (uint8_t)(seq >> 16);
    body[3] = (uint8_t)(seq >> 24);
    body[4] = (uint8_t)(len & 0xFF);
    body[5] = (uint8_t)(len >> 8);
    memcpy(body + 6, data, len);
    send_frame(BUS_T_OTA_BLOCK, body, (uint16_t)(6 + len));
}

void bus_server_ota_commit(const bus_ota_commit_t *c)
{
    send_frame(BUS_T_OTA_COMMIT, (const uint8_t *)c, sizeof(*c));
}

void bus_server_ota_abort(uint8_t reason)
{
    send_frame(BUS_T_OTA_ABORT, &reason, 1);
}

void bus_server_event(uint8_t kind, const char *alm, const char *date,
                      const char *occ, uint32_t ts)
{
    bus_event_t e;
    memset(&e, 0, sizeof(e));
    e.kind = kind;
    e.ts = ts;
    /* Sender for the RESERVED §18.4 sketch EVENT(ring/silenced/snoozed)
     * engine->app relay (BUS_T_EVENT). No legal producer exists today:
     * §10 forbids the DO from relaying clock-class frames to clock
     * connections, so ws_client.c never calls this — kept, like
     * BUS_T_PRESENCE, for the reserved sketch slot. */
    e.flags = 0;
    size_t al = strlen(alm);
    if (al >= sizeof(e.alm)) al = sizeof(e.alm) - 1;
    memcpy(e.alm, alm, al);
    size_t dl = strlen(date);
    if (dl >= sizeof(e.date)) dl = sizeof(e.date) - 1;
    memcpy(e.date, date, dl);
    size_t ol = strlen(occ);
    if (ol >= sizeof(e.occ)) ol = sizeof(e.occ) - 1;
    memcpy(e.occ, occ, ol);
    send_frame(BUS_T_EVENT, (const uint8_t *)&e, sizeof(e));
}

void bus_server_exit_proof_sealed(const char *alm, const char *date,
                                  const char *occ)
{
    /* v5.6: engine -> app §10/§11 proof acceptance — the P4 stops the
     * escalation (alarm_engine_notify_exit_proof matches its ACTIVE
     * slots on alm+date, the outstanding occurrence). */
    bus_exit_proof_t p;
    memset(&p, 0, sizeof(p));
    ws_strlcpy(p.alm, sizeof(p.alm), alm);
    ws_strlcpy(p.date, sizeof(p.date), date);
    ws_strlcpy(p.occ, sizeof(p.occ), occ);
    send_frame(BUS_T_EXIT_PROOF_SEALED, (const uint8_t *)&p, sizeof(p));
}

/* §10 ui status "state" (advisory) -> §18.4 sketch PRESENCE relay
 * (engine -> app, u8 present): the phone's user-presence verdict
 * ("present"/"night" = user home, "away" = gone — mapped in
 * ws_client.c). The P4's alarm-engine presence model consumes it
 * through bus_client.c -> alarm_engine_phone_presence; it covers the
 * radar's blind windows (night modes cut the LD2450, §18.3). */
void bus_server_presence(bool present)
{
    uint8_t b = present ? 1 : 0;
    send_frame(BUS_T_PRESENCE, &b, 1);
}
