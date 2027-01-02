/*
 * bus_client.c — P4 side of the §18.4 bus: framed UART messages at
 * 2 Mbaud.
 *
 * Hardware note: the user pin map assigns UART1 (IO32/33) to the
 * LD2450 radar, so the bus cannot use UART1. The P4 runs the bus on
 * UART4 on dedicated pins (IO14/15, board routing to the C61's own
 * UART). In CONFIG_CLOCK_SENSOR_SIM builds the engine is emulated by
 * a loopback task on UART2 (sim-only pins 21/20).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <driver/uart.h>
#include <esp_log.h>
#include <esp_check.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "bus_proto.h"
#include "bus_client.h"
#include "clock_app.h"
#include "power_modes.h"
#include "pps_time.h"
#include "alarm_engine.h"
#include "row_json.h"
#include "setup_channel.h"
#include "ota_update.h"

static const char *TAG = "bus";

#if CONFIG_IDF_TARGET_ESP32P4
#define BUS_UART_NUM   UART_NUM_4
#define BUS_TX_PIN     14   /* P4 IO14 -> C61 RX (free on user pin map) */
#define BUS_RX_PIN     15   /* P4 IO15 <- C61 TX (free on user pin map) */
#else
/* SIM build: loopback, sim-only pins (UART2). */
#define BUS_UART_NUM   UART_NUM_2
#define BUS_TX_PIN     21   /* sim-only */
#define BUS_RX_PIN     20
#endif
#define BUS_BUF        4096

/* Longest single frame we accept: OTA_BLOCK bodies are 1032 bytes, so
 * a 1104-byte body buffer covers every defined frame type. */
#define BUS_RX_MAX     1104

static int64_t s_last_engine_rx_us;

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
        if (f->len < 4) {
            break;
        }
        uint32_t ep = f->body[0] | ((uint32_t)f->body[1] << 8) |
                      ((uint32_t)f->body[2] << 16) |
                      ((uint32_t)f->body[3] << 24);
        /* F7: the bus frame carries the full §2 u32 epoch (bus_server_
         * bus_server_config_ver) — the old (uint16_t) cast here
         * silently truncated ep > 65535 on the P4 status copy. */
        app->status.engine_ep = ep;
        break;
    }
    case BUS_T_TIME: {
        if (f->len < sizeof(bus_time_t)) {
            break;
        }
        bus_time_t t;
        memcpy(&t, f->body, sizeof(t));
        /* GPS/PPS is the P4-side authority; a bus TIME frame only sets
         * the epoch when we are still unsynced (epoch == 0). */
        if (clock_time_epoch() == 0) {
            clock_time_set_epoch(t.epoch_s, t.tz_offset);
        }
        break;
    }
    case BUS_T_NET_STATE: {
        if (f->len < sizeof(bus_net_state_t)) {
            break;
        }
        bus_net_state_t n;
        memcpy(&n, f->body, sizeof(n));
        app->status.net = n.up ? CLOCK_NET_UP : CLOCK_NET_OFF;
        /* Clear the RSSI when the net is down (wave-10 P3): this is
         * the ONLY writer of wifi_rssi, and the engine only sends
         * NET_STATE on WiFi events — a stale pre-dropout RSSI would
         * otherwise render as a live percentage on the statusbar for
         * as long as c61_up stays true (the UART heartbeat keeps
         * flowing while the radios are suspended at night). INT8_MIN
         * is the "no signal" sentinel status_display dashes out. */
        app->status.wifi_rssi = n.up ? n.rssi : INT8_MIN;
        app->status.c61_up = true;
        break;
    }
    case BUS_T_ROWS_BATCH:
        /* rows_batch_apply lives in row_json.c (the P4 row-ingest
         * unit) and now returns whether a COMPLETE row landed — plain
         * rows apply immediately, chunked rows (v5.7) only on the last
         * chunk, so the LVGL refresh fires once per row, not per
         * chunk. Bus RX task -> LVGL lock. */
        if (rows_batch_apply(f->body, f->len)) {
            extern void ui_calendar_refresh(void);
            extern void ui_settings_alarms_refresh(void);
            extern void display_lock(void);
            extern void display_unlock(void);
            display_lock();
            ui_calendar_refresh();
            ui_settings_alarms_refresh();
            display_unlock();
        }
        break;
    case BUS_T_EVENT: {
        /* Accept pre-v5.1 frames too: the flags byte is trailing, so a
         * short body simply leaves it 0 after the memset. */
        if (f->len < sizeof(bus_event_t) - 1) {
            break;
        }
        bus_event_t e;
        memset(&e, 0, sizeof(e));
        memcpy(&e, f->body, f->len < sizeof(e) ? f->len : sizeof(e));
        /* Engine relayed a WS event (ring/silenced/snoozed echoed from
         * the server side): feed the alarm escalation bookkeeping. */
        clock_alarm_event_t ev = {};
        ev.kind = (clock_alarm_event_kind_t)e.kind;
        memcpy(ev.alarm.id, e.alm, sizeof(ev.alarm.id) - 1);
        ev.alarm.id[sizeof(ev.alarm.id) - 1] = 0;
        memcpy(ev.date, e.date, sizeof(ev.date) - 1);
        ev.date[sizeof(ev.date) - 1] = 0;
        memcpy(ev.occ, e.occ, sizeof(ev.occ) - 1);
        ev.occ[sizeof(ev.occ) - 1] = 0;
        ev.ts = e.ts;
        /* The §10 WS payload carries only the alarm id and the C61
         * keeps no parsed rows (§18.3 — rows are forwarded as opaque
         * plaintext), so a relayed ring arrives with flags=0 AND an
         * empty date. Both must survive the relay: without
         * require_exit a server-rung require_exit alarm never
         * escalates (5-min re-rings until exit proof, §11), and both
         * the escalation dedup and the exit-proof match key on
         * (alm, date) (alarm_engine.c ring_seen_locked /
         * notify_exit_proof) — an empty date
         * strands the slot: the proof never matches it, and it
         * re-rings to the 360-min cap -> false MISSED. Back-fill
         * both from the P4 row cache — the same authority the alarm
         * engine reads for silence/snooze/escalation. Wire fields
         * keep precedence (v5.1 philosophy): the cache only fills
         * what the relay left empty. */
        ev.alarm.require_exit = !!(e.flags & BUS_EVENT_F_REQUIRE_EXIT);
        clock_alarm_t alarms[CLOCK_ALARM_MAX];
        size_t n = clock_row_cache_alarms(alarms, CLOCK_ALARM_MAX);
        for (size_t i = 0; i < n; i++) {
            if (strcmp(alarms[i].id, ev.alarm.id) != 0) {
                continue;
            }
            bool wire_req_exit = ev.alarm.require_exit;
            ev.alarm = alarms[i];   /* full row: kind, date_packed, hh/mm */
            if (wire_req_exit) {
                ev.alarm.require_exit = true;   /* v5.1 wire flag wins */
            }
            if (!ev.date[0]) {
                /* once: the row IS the occurrence date (§11 — a once
                 * alarm only fires on it; the row JSON carries
                 * "date", row_json.c). weekly: the occurrence date is
                 * the home-local date at the ring ts — the same
                 * "today at fire time" the local scheduler uses
                 * (schedule_tick). */
                if (ev.alarm.kind == CLOCK_ALARM_ONCE) {
                    int y = 2000 + ((ev.alarm.date_packed >> 9) & 0x7F);
                    int m = (ev.alarm.date_packed >> 5) & 0x0F;
                    int d = ev.alarm.date_packed & 0x1F;
                    snprintf(ev.date, sizeof(ev.date), "%04d-%02d-%02d",
                             y, m, d);
                } else {
                    time_t local = (time_t)ev.ts + clock_time_tz_offset();
                    struct tm tmv;
                    localtime_r(&local, &tmv);
                    strftime(ev.date, sizeof(ev.date), "%Y-%m-%d", &tmv);
                }
            }
            /* occ is deliberately NOT back-filled: it is
             * HMAC(K_c2u, "occ:"+alm+":"+date) hex16 and the P4 holds
             * no keys (§18.2); no P4 consumer reads it (the dedup and
             * the exit-proof match key on alm+date only) and the C61
             * recomputes the real occ for the WS exit proof
             * (bus_server.c). */
            break;
        }
        alarm_engine_ring_seen(&ev);
        break;
    }
    case BUS_T_EXIT_PROOF_SEALED: {
        /* v5.6 §10/§11: the C61 sealed + validated an exit proof (WS
         * frame from the ui, or this chip's own EXIT_PROOF sealed under
         * K_c2u) against the outstanding require_exit occurrence —
         * stop the escalation where it lives (here). */
        if (f->len >= sizeof(bus_exit_proof_t)) {
            bus_exit_proof_t p;
            memcpy(&p, f->body, sizeof(p));
            alarm_engine_notify_exit_proof(p.alm, p.date);
        }
        break;
    }
    case BUS_T_PRESENCE: {
        /* §10 ui status "state" (advisory), relayed by the engine as
         * the §18.4 sketch PRESENCE frame (u8 present): the phone's
         * user-presence verdict — "present"/"night" = user home,
         * "away" = gone (mapped engine-side in ws_client.c). Feeds the
         * alarm-engine presence model, which covers the radar's blind
         * windows (night modes cut the LD2450): a held phone "away"
         * ends a ringing require_exit alarm per §11 ("person left =>
         * alarm ends"), exactly like the LD2450 absence proof. */
        if (f->len >= 1) {
            alarm_engine_phone_presence(!!f->body[0]);
        }
        break;
    }
    case BUS_T_SAS_SHOW: {
        /* §8.5 step 3: the engine relays the 6 SAS digits for the
         * display (the CLI shows its own). Body = 6 ASCII digits +
         * NUL — validate exactly that before it reaches the UI. */
        bool ok = f->len >= 7 && f->body[6] == 0;
        for (int i = 0; ok && i < 6; i++) {
            if (f->body[i] < '0' || f->body[i] > '9') {
                ok = false;
            }
        }
        if (!ok) {
            ESP_LOGW(TAG, "malformed SAS_SHOW — dropped");
            break;
        }
        char digits[7];
        memcpy(digits, f->body, 7);
        ESP_LOGI(TAG, "SAS digits: %.6s", digits);
#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
        /* Bus RX task -> LVGL lock (same pattern as ROWS_BATCH). */
        setup_channel_on_sas(digits);
#endif
        break;
    }
    case BUS_T_SETUP_ANNOUNCE:
        /* §8.5 setup channel: the engine's per-session EPHEMERAL pub +
         * session id + QR password — refresh the pairing QR. The P4 is
         * a COURIER: it derives nothing (no crypto here since v5.8). */
#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
        if (f->len >= sizeof(bus_setup_announce_t)) {
            bus_setup_announce_t a;
            memcpy(&a, f->body, sizeof(a));
            setup_channel_on_announce(&a);
        }
#endif
        break;
    case BUS_T_HEARTBEAT:
        /* RX activity alone marks the engine alive — s_last_engine_rx_us
         * is stamped at the top of handle_frame for every frame. bit0
         * (provisioned) is the v5.2 pairing-complete signal. */
#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
        if (f->len >= 1) {
            setup_channel_on_heartbeat(!!(f->body[0] & 1));
        }
#endif
        break;
    case BUS_T_OTA_KEY:
        /* v5.4/v5.5: HMAC-authenticated Ed25519 verify-key provisioning
         * (engine relays what the paired phone published; the P4
         * enforces the sticky rule + monotonic epoch inside
         * ota_update.c). Size check follows the v5.5 struct (100 bytes,
         * epoch appended): a stale v5.4 engine's 96-byte frame fails
         * here and is dropped — its MACs do not cover an epoch, so it
         * could never verify anyway. */
        if (f->len >= sizeof(bus_ota_key_t)) {
            bus_ota_key_t k;
            memcpy(&k, f->body, sizeof(k));
            ota_update_on_key_frame(&k);
        }
        break;
    case BUS_T_OTA_AVAIL:
        /* v5.5: MACed update offer (bus_ota_avail_t = ver + HMAC under
         * K_ota_bus; a v5.4 4-byte body fails the size check and is
         * dropped). ota_update.c verifies the MAC before acting. */
        if (f->len >= sizeof(bus_ota_avail_t)) {
            bus_ota_avail_t a;
            memcpy(&a, f->body, sizeof(a));
            ota_update_on_avail(&a);
        }
        break;
    case BUS_T_OTA_BEGIN:
    case BUS_T_OTA_BLOCK:
    case BUS_T_OTA_COMMIT:
    case BUS_T_OTA_ABORT:
        /* v5.5 §18.4 bus-streaming OTA: ota_update.c validates each
         * body, hands at most one frame to the dedicated ota task
         * (single-slot mailbox; the engine is strictly stop-and-wait)
         * and ACKs there — this task never touches flash. */
        ota_update_on_stream_frame(f->type, f->body, f->len);
        break;
    case BUS_T_OTA_BUS_KEY:
        /* v5.10 (F4) / v5.11 (wave-7 F4): the engine generated
         * K_ota_bus at pairing completion and exports the raw 32 bytes
         * over the trusted on-board bus (§18.5) — the ONE bus-scoped
         * secret the P4 needs (its own MAC key for OTA handshake
         * integrity, never a content key). Like the streaming frames
         * above, the enroll is deferred: this handler only size-checks
         * and copies the 32 bytes into a pending slot; the ota task
         * does the NVS write (NVS "otakey"/"busmac") and answers with
         * BUS_T_OTA_BUS_KEY_ACK (proof-of-hold HMAC), so this task
         * never touches flash. Exact-size admission like the other
         * §18.4 control frames. */
        ota_update_on_bus_key_frame(f->body, f->len);
        break;
    default:
        break;
    }
}

/* ---- RX task: chunked reads, magic-resync, no byte-at-a-time -------
 * Strategy: read available bytes in one chunk (bounded by buffer free
 * space), parse as many complete frames as possible, on error scan
 * forward for the next 0xBE 0xEF magic instead of dropping everything.
 */
static void bus_rx_task(void *arg)
{
    static uint8_t buf[BUS_RX_MAX];
    size_t have = 0;
    while (1) {
        int n = uart_read_bytes(BUS_UART_NUM, buf + have,
                                sizeof(buf) - have, pdMS_TO_TICKS(100));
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
        if (used == 0) {
            /* Need more bytes — but guard against a bogus len field
             * claiming a frame bigger than our buffer: if the header
             * parsed enough to know and it can't fit, resync. */
            if (have >= 6) {
                uint16_t flen = (uint16_t)buf[4] | ((uint16_t)buf[5] << 8);
                if ((size_t)flen + BUS_FRAME_OVERHEAD > sizeof(buf) && have == sizeof(buf)) {
                    /* drop the unframeable header bytes */
                    have = 0;
                }
            }
            if (have == sizeof(buf)) {
                have = 0;   /* full buffer but no frame: garbage */
            }
            continue;
        }
        /* used < 0: resync — scan for the next magic instead of
         * discarding buffered bytes wholesale. */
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

/* ---- TX --------------------------------------------------------------- */

static SemaphoreHandle_t s_tx_lock;   /* alarm/sensor/audio callers */
static void send_frame(uint8_t type, const void *body, uint16_t len)
{
    if (!s_tx_lock) {
        return;   /* bus not started: no listener on any wire */
    }
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    /* One static encode buffer, many callers (alarm/sensor/audio/night
     * suspend): the lock must actually be RELEASED or the second TX from
     * any task (including this one, non-recursive mutex) deadlocks. */
    static uint8_t out[16 + BUS_RX_MAX];
    size_t n = bus_frame_encode(type, (const uint8_t *)body, len, out);
    uart_write_bytes(BUS_UART_NUM, out, n);
    if (s_tx_lock) { xSemaphoreGive(s_tx_lock); }
}

void bus_client_telemetry(uint8_t mode)
{
    /* TELEMETRY carries the REAL app mode (was: only night/active —
     * DAY_IDLE and ALARM collapsed into ACTIVE, so the C61 could not
     * build an honest §10 status "state"); the engine quiesces its
     * radios when it sees a NIGHT mode (§18.4 list) and maps the mode
     * to present/away/night for the WS status frames. */
    bus_telemetry_t t = {
        .battery = 0xFF,
        .charging = 0,
        .state = mode,
    };
    send_frame(BUS_T_TELEMETRY, &t, sizeof(t));
}

/* §10/§11 wiring: every alarm-engine emission (ring/silenced/snoozed/
 * missed) relays to the C61 for the WS radar. occ stays empty — the
 * C61 seals it under K_c2u (the P4 holds no keys, §18.2). Never
 * blocks (send_frame is a bounded UART write under the TX mutex). */
static void alarm_ws_relay(const clock_alarm_event_t *ev)
{
    bus_event_t e;
    memset(&e, 0, sizeof(e));
    e.kind = (uint8_t)ev->kind;
    e.ts = ev->ts;
    if (ev->alarm.require_exit) {
        e.flags |= BUS_EVENT_F_REQUIRE_EXIT;
    }
    size_t al = strlen(ev->alarm.id);
    if (al >= sizeof(e.alm)) al = sizeof(e.alm) - 1;
    memcpy(e.alm, ev->alarm.id, al);
    size_t dl = strlen(ev->date);
    if (dl >= sizeof(e.date)) dl = sizeof(e.date) - 1;
    memcpy(e.date, ev->date, dl);
    send_frame(BUS_T_ALARM_EVENT, (const uint8_t *)&e, sizeof(e));
}

void bus_client_send_exit_proof(const char *alm, const char *date)
{
    bus_exit_proof_t p;
    memset(&p, 0, sizeof(p));
    if (strlen(alm) < sizeof(p.alm)) {
        memcpy(p.alm, alm, strlen(alm));
    }
    if (strlen(date) < sizeof(p.date)) {
        memcpy(p.date, date, strlen(date));
    }
    send_frame(BUS_T_EXIT_PROOF, &p, sizeof(p));
}

/* §8.5 step 3: the user compared the SAS digits on the clock display
 * and the CLI. ok=true confirms the match (engine arms the sealed-
 * payload phase); ok=false reports a mismatch (engine tears the session
 * down with a fresh ephemeral). Body = one u8. */
void bus_client_send_sas_confirm(bool ok)
{
    uint8_t b = ok ? 1 : 0;
    send_frame(BUS_T_SAS_CONFIRM, &b, 1);
}

/* v5.5 §18.4 bus-streaming OTA, P4 -> engine: both bodies are pre-
 * sealed by ota_update.c under K_ota_bus — these just frame them. */
void bus_client_ota_start(const bus_ota_start_t *s)
{
    send_frame(BUS_T_OTA_START, (const uint8_t *)s, sizeof(*s));
}

void bus_client_ota_ack(const bus_ota_ack_t *a)
{
    send_frame(BUS_T_OTA_ACK, (const uint8_t *)a, sizeof(*a));
}

/* v5.11 (wave-7 F4): the K_ota_bus enrollment ACK — first
 * BUS_OTA_BUS_ACK_LEN bytes of HMAC-SHA256(K_ota_bus, "ota-bus-ack"),
 * sealed by the P4's ota task under the key that just landed in NVS
 * (proof-of-hold; the engine verifies before considering pairing
 * complete and re-exports once on timeout). */
void bus_client_ota_bus_key_ack(const uint8_t ack[BUS_OTA_BUS_ACK_LEN])
{
    send_frame(BUS_T_OTA_BUS_KEY_ACK, ack, BUS_OTA_BUS_ACK_LEN);
}

/* ---- init -------------------------------------------------------------- */

esp_err_t bus_client_start(void)
{
    /* §10 wiring FIRST (before any early return) so every personality
     * installs the alarm-engine -> WS emission sink; send_frame
     * degrades to a no-op when no wire is up (L4: alarms never block
     * on the bus). */
    alarm_engine_set_ws_sink(alarm_ws_relay);
#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
    /* v5.2 setup watcher: the announce handler itself is armed by the
     * bus rx task. */
    ESP_RETURN_ON_ERROR(setup_channel_p4_start(), TAG, "setup watcher");
#endif
    const uart_config_t cfg = {
        .baud_rate = BUS_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(uart_driver_install(BUS_UART_NUM, BUS_BUF, 0, 0, NULL, 0),
                        TAG, "install");
    /* TX mutex created before ANY TX-capable task exists — the old lazy
     * init in send_frame let two first-TX tasks race into two separate
     * mutexes and interleave the shared static encode buffer. */
    s_tx_lock = xSemaphoreCreateMutex();
    if (!s_tx_lock) {
        return ESP_ERR_NO_MEM;
    }
    ESP_RETURN_ON_ERROR(uart_param_config(BUS_UART_NUM, &cfg), TAG, "param");
    ESP_RETURN_ON_ERROR(uart_set_pin(BUS_UART_NUM, BUS_TX_PIN, BUS_RX_PIN,
                                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE),
                        TAG, "pin");
    uart_set_mode(BUS_UART_NUM, UART_MODE_UART);

    if (xTaskCreate(bus_rx_task, "busrx", 4096, NULL, 8, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    /* Report the boot mode once so the C61's §10 status "state" is
     * honest from the first frame (TELEMETRY otherwise fires only on
     * transitions). */
    bus_client_telemetry((uint8_t)power_modes_get());

#if defined(CONFIG_CLOCK_SENSOR_SIM) && CONFIG_CLOCK_SENSOR_SIM
    /* Engine simulation: a local task that emits heartbeats so the
     * statusbar logic is exercised. Frames are injected in the sim by
     * writing to the RX path directly (no physical loopback wire): we
     * call handle_frame ourselves. */
    if (xTaskCreate(bus_engine_sim_task, "bussim", 4096, NULL, 7, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
#endif
    ESP_LOGI(TAG, "bus client up (uart%d @ %d baud, pins %d/%d)",
             BUS_UART_NUM, BUS_UART_BAUD, BUS_TX_PIN, BUS_RX_PIN);
    return ESP_OK;
}

#if defined(CONFIG_CLOCK_SENSOR_SIM) && CONFIG_CLOCK_SENSOR_SIM
/* Emulates the C61 engine WITHOUT the physical wire: builds the frames
 * and feeds them straight into the RX path. */
void bus_engine_sim_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(500));
    static uint8_t out[64];
    time_t base = 1796976000;   // 2026-12-11 00:00:00 UTC
    int64_t t0 = esp_timer_get_time() / 1000000;
#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
    /* One fabricated SETUP_ANNOUNCE so the v5.2 pairing path (QR +
     * ephemeral X25519 + HMAC) is exercised on the tester/QEMU — there
     * is no real C61 to answer, so the request goes nowhere and the
     * P4 degrades gracefully. Any 32 bytes are a valid Montgomery pub. */
    {
        static bus_setup_announce_t a;
        uint8_t sbuf[BUS_FRAME_OVERHEAD + sizeof(bus_setup_announce_t)];
        memset(&a, 0, sizeof(a));
        memset(a.pub, 0xA5, sizeof(a.pub));
        memset(a.nonce, 0x5A, sizeof(a.nonce));
        memcpy(a.pass, "S3SIMTESTPAIRINGPASSWORDXXXXXXXX", 32);
        a.pass[32] = 0;
        size_t n = bus_frame_encode(BUS_T_SETUP_ANNOUNCE,
                                    (const uint8_t *)&a, sizeof(a), sbuf);
        uart_write_bytes(BUS_UART_NUM, sbuf, n);
        ESP_LOGI(TAG, "sim: SETUP_ANNOUNCE sent (no real C61)");
    }
#endif
    while (1) {
        bus_time_t tm = {
            .epoch_s = (uint32_t)(base + t0 + esp_timer_get_time() / 1000000 - t0),
            .tz_offset = 8 * 3600,
        };
        size_t n = bus_frame_encode(BUS_T_TIME, (const uint8_t *)&tm,
                                    sizeof(tm), out);
        uart_write_bytes(BUS_UART_NUM, out, n);
        vTaskDelay(pdMS_TO_TICKS(2000));   /* match the real C61 heartbeat cadence */
    }
}
#endif
