/*
 * ws_client.c — WebSocket radar client (§10, §18.2): connects to the
 * Worker (AUTH_CLOCK bearer on the upgrade), seals ring/silenced/
 * snoozed event frames and the periodic status frame under K_c2u,
 * keeps the link alive (ping 300 s ± 60 s jitter, server closes idle
 * at 600 s), reconnects with jittered backoff 30 s -> 600 s, and
 * validates incoming exit_proofs (replay window on the authenticated
 * ts + occ match against the outstanding require_exit occurrence).
 *
 * §10 ui status frames (advisory, src=ui) carry the phone's
 * user-presence verdict — relayed to the P4 as the §18.4 sketch
 * PRESENCE frame via bus_server_presence() (the P4 folds it into its
 * alarm-engine presence model; §18.3 "P4 owns presence sensing").
 *
 * §10 direction discipline: the clock NEVER sends exit_proof — the P4's
 * local proof is sealed here and validated against the outstanding
 * occurrence instead (§18.3 "seal", §10 clock-class origin ban).
 *
 * L4: producers only queue (never block); the single ws task is the
 * only WS sender. Host-testable: scripts/ws_selftest compiles this
 * file unchanged against fake_idf shims (POSIX-socket transport,
 * virtual-time FreeRTOS).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdio.h>
#include <time.h>

#include <esp_log.h>
#include <esp_random.h>
#include <esp_crt_bundle.h>
#include <esp_websocket_client.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>

#include "crypto_engine.h"
#include "clock_model.h"
#include "bus_proto.h"
#include "ws_frame.h"
#include "ws_client.h"

static const char *TAG = "ws";

/* AUTH_CLOCK bearer builder (defined in net_rows.c on the engine). */
extern void crypto_engine_auth_header(char *out, size_t cap);

#ifndef CLOCK_SERVER_URL_DEFAULT
#define CLOCK_SERVER_URL_DEFAULT "https://clock.example.workers.dev"
#endif

/* §2/§10 keepalive constants. */
#define WS_PING_INTERVAL_S  300     /* WS_PING_INTERVAL */
#define WS_PING_JITTER_S    60      /* +- 60 s */
#define WS_BACKOFF_MIN_S    30      /* reconnect backoff floor */
#define WS_BACKOFF_MAX_S    600     /* and cap */
#define WS_BACKOFF_JITTER_S 30
/* A pre-SNTP clock reads 1970: frames built with it fail every peer's
 * replay window — send nothing until the engine clock is sane. */
#define WS_TIME_FLOOR_S     1577836800u   /* 2020-01-01 */

/* ---- engine-side state -------------------------------------------------- */

/* Outstanding require_exit occurrence (§10/§11): opened on every ring
 * of a require_exit alarm, closed by a valid exit proof, the alarm
 * ending (silenced/snoozed) or the escalation cap. Bounded ==
 * CLOCK_ALARM_MAX. Self-heals after an engine reboot within one
 * escalation re-ring (5 min, §11). */
#define WS_OUTSTANDING_MAX CLOCK_ALARM_MAX
typedef struct {
    char alm[48];
    char date[11];
    bool active;
} ws_outstanding_t;

/* §11 miss latch: alarms that reached the 360-min cap; cleared when
 * the same alarm rings again (new occurrence). */
#define WS_MISSED_MAX CLOCK_ALARM_MAX
typedef struct {
    char alm[48];
    bool active;
} ws_missed_t;

/* TX message (queued by producers, drained by the ws task). */
#define WS_TX_KICK 0xFF   /* control: link state changed — wake the task */
typedef struct {
    uint8_t kind;         /* clock_alarm_event_kind_t, or WS_TX_KICK */
    char alm[48];
    char date[11];
    uint32_t ts;
    bool require_exit;
} ws_tx_t;

static esp_websocket_client_handle_t s_ws;
static QueueHandle_t s_tx;
static volatile bool s_link_up;
static volatile uint32_t s_backoff_s = WS_BACKOFF_MIN_S;
static volatile uint32_t s_next_tick_s;      /* next keepalive deadline */
static uint32_t s_ping_at_s;                 /* last ping re-arm */
static uint8_t s_mode = 0xFF;                /* clock_mode_t; 0xFF = none */
static bool s_mode_known;
static ws_outstanding_t s_out[WS_OUTSTANDING_MAX];
static ws_missed_t s_missed[WS_MISSED_MAX];
/* The tables are touched from the ws task (emissions) AND the rx
 * handler (proof validation) — both exist on the device. */
static SemaphoreHandle_t s_tbl_lock;

static void tbl_take(void)
{
    if (s_tbl_lock) {
        xSemaphoreTake(s_tbl_lock, portMAX_DELAY);
    }
}

static void tbl_give(void)
{
    if (s_tbl_lock) {
        xSemaphoreGive(s_tbl_lock);
    }
}

/* ---- helpers ------------------------------------------------------------ */

static void ws_kick(void);   /* wake the ws task (link state changed) */

__attribute__((weak)) uint32_t ws_time_now(void)
{
    return (uint32_t)time(NULL);
}

static uint32_t ws_rand_below(uint32_t n)
{
    return n ? esp_random() % n : 0;
}

/* 300 s +- 60 s (§2). */
static uint32_t ws_jittered_interval_s(void)
{
    uint32_t j = ws_rand_below(2 * WS_PING_JITTER_S + 1);
    return WS_PING_INTERVAL_S + j - WS_PING_JITTER_S;
}

static void ws_copy(char *dst, size_t cap, const char *src)
{
    size_t l = strlen(src);
    if (l >= cap) {
        l = cap - 1;
    }
    memcpy(dst, src, l);
    dst[l] = 0;
}

/* ---- outstanding / missed bookkeeping ----------------------------------- */

static int ws_out_find(const char *alm, const char *date)
{
    for (int i = 0; i < WS_OUTSTANDING_MAX; i++) {
        if (s_out[i].active && strcmp(s_out[i].alm, alm) == 0 &&
            (date == NULL || strcmp(s_out[i].date, date) == 0)) {
            return i;
        }
    }
    return -1;
}

/* find variant for callers already holding the table lock */
static int ws_out_find_l(const char *alm, const char *date)
{
    return ws_out_find(alm, date);
}

static void ws_out_add(const char *alm, const char *date)
{
    int i = ws_out_find(alm, NULL);   /* one slot per alarm */
    if (i < 0) {
        for (i = 0; i < WS_OUTSTANDING_MAX && s_out[i].active; i++) {
        }
        if (i == WS_OUTSTANDING_MAX) {
            ESP_LOGW(TAG, "outstanding table full (%s)", alm);
            return;
        }
        ws_copy(s_out[i].alm, sizeof(s_out[i].alm), alm);
        s_out[i].active = true;
    }
    ws_copy(s_out[i].date, sizeof(s_out[i].date), date);
}

static void ws_out_clear(const char *alm, const char *date)
{
    for (int i = 0; i < WS_OUTSTANDING_MAX; i++) {
        if (s_out[i].active && strcmp(s_out[i].alm, alm) == 0 &&
            (date == NULL || strcmp(s_out[i].date, date) == 0)) {
            s_out[i].active = false;
        }
    }
}

static void ws_missed_add(const char *alm)
{
    for (int i = 0; i < WS_MISSED_MAX; i++) {
        if (s_missed[i].active && strcmp(s_missed[i].alm, alm) == 0) {
            return;
        }
    }
    for (int i = 0; i < WS_MISSED_MAX; i++) {
        if (!s_missed[i].active) {
            ws_copy(s_missed[i].alm, sizeof(s_missed[i].alm), alm);
            s_missed[i].active = true;
            return;
        }
    }
}

static void ws_missed_clear(const char *alm)
{
    for (int i = 0; i < WS_MISSED_MAX; i++) {
        if (s_missed[i].active && strcmp(s_missed[i].alm, alm) == 0) {
            s_missed[i].active = false;
        }
    }
}

/* ---- exit proof (§10 ui->clock, §18.3 local seal) ------------------------ */

/* Declared by bus_server.c (device) / the selftest fake (host). */
extern void bus_server_exit_proof_sealed(const char *alm, const char *date,
                                          const char *occ);
/* Declared by bus_server.c (device) / the selftest fake (host): relay
 * the phone's §10 status "state" to the P4 as the §18.4 sketch
 * PRESENCE frame (u8 present) — the P4's alarm-engine presence model
 * consumes it (bus_client.c -> alarm_engine_phone_presence). */
extern void bus_server_presence(bool present);

/* Accept iff occ matches the derivation for (alm, date) AND a
 * require_exit occurrence is outstanding (§10/§11). On success the
 * escalation stops where it lives: the P4 alarm engine. */
static void ws_proof_try(const char *alm, const char *date, const char *occ)
{
    if (!alm[0] || !date[0]) {
        return;
    }
    char want[17];
    crypto_engine_occ_hex(alm, date, want);
    if (!occ[0] || strcmp(occ, want) != 0) {
        ESP_LOGW(TAG, "exit_proof rejected: occ mismatch (%s %s)", alm, date);
        return;
    }
    tbl_take();
    int hit = ws_out_find_l(alm, date);
    if (hit >= 0) {
        ws_out_clear(alm, date);
    }
    tbl_give();
    if (hit < 0) {
        ESP_LOGW(TAG, "exit_proof rejected: no outstanding require_exit "
                 "occurrence (%s %s)", alm, date);
        return;
    }
    ESP_LOGI(TAG, "exit_proof accepted (%s %s) — escalation stops", alm, date);
    bus_server_exit_proof_sealed(alm, date, want);
}

void ws_client_proof_local(const char *alm, const char *date)
{
    if (!s_ws || !alm[0] || !date[0]) {
        return;
    }
    /* §18.3: the engine seals — occ is derived under K_c2u here, the
     * P4 never sees key material. Then the same acceptance path as a
     * WS proof (NOT relayed to the WS: §10 forbids clock-class
     * exit_proof origin). */
    char occ[17];
    crypto_engine_occ_hex(alm, date, occ);
    ws_proof_try(alm, date, occ);
}

/* ---- TX ------------------------------------------------------------------ */

static void ws_send_frame(uint8_t kind, const char *pt)
{
    if (!s_ws || !esp_websocket_client_is_connected(s_ws)) {
        return;
    }
    uint8_t out[5 + 12 + WS_PT_MAX + 16];
    size_t n = ws_frame_build(kind, ws_time_now(), (const uint8_t *)pt,
                              strlen(pt), out, sizeof(out));
    if (n == 0) {
        ESP_LOGE(TAG, "frame build failed (kind=%u)", kind);
        return;
    }
    /* Bounded timeout: a stalled socket must not wedge the ws task. */
    if (esp_websocket_client_send_bin(s_ws, (const char *)out, (int)n,
                                      pdMS_TO_TICKS(3000)) < 0) {
        ESP_LOGW(TAG, "send failed (kind=%u)", kind);
    }
}

static void ws_send_event(const char *event, const char *alm, const char *date,
                          uint32_t ts)
{
    uint32_t now = ws_time_now();
    if (now < WS_TIME_FLOOR_S) {
        return;   /* unsynced clock: frames would fail the peer window */
    }
    /* Wrap-safe §10 window check (ws_replay_ok, the same predicate
     * the RX path uses): the old `now - ts > WS_REPLAY_WINDOW_S`
     * underflowed when the P4's GPS-PPS clock ran AHEAD of the
     * engine's SNTP time (ts > now wrapped the u32 difference to
     * ~4.29e9 and dropped every event from that alarm). Now an event
     * is dropped only when its ts is outside the ±120 s window in
     * EITHER direction — exactly what the ui's RX replay check would
     * accept (session-27 audit P2-3). */
    if (ts && !ws_replay_ok(ts, now)) {
        ESP_LOGI(TAG, "drop out-of-window %s event for %s (queued through "
                 "an outage)", event, alm);
        return;   /* queued while down: the ui would reject it anyway */
    }
    char occ[17];
    crypto_engine_occ_hex(alm, date, occ);
    /* §10 event table: only ring carries "date". silenced/snoozed are
     * dateless — the occ still folds in the occurrence date (stateless
     * binding), and the ui re-derives it from its alarm row + home TZ. */
    const char *json_date = strcmp(event, WS_EV_RING) == 0 ? date : NULL;
    char pt[WS_PT_MAX + 1];
    size_t n = ws_pt_event(pt, sizeof(pt), event, alm, json_date, occ);
    if (n == 0) {
        ESP_LOGE(TAG, "event plaintext overflow");
        return;
    }
    ws_send_frame(WS_KIND_EVENT, pt);
}

/* §10 status frame: battery/charging null (no battery hardware on this
 * clock), state from the power mode, missed per the §11 latch. */
static void ws_send_status(void)
{
    const char *state = s_mode_known ? ws_state_str(s_mode) : NULL;
    const char *ids[WS_MISSED_MAX];
    size_t n = 0;
    tbl_take();
    for (int i = 0; i < WS_MISSED_MAX; i++) {
        if (s_missed[i].active) {
            ids[n++] = s_missed[i].alm;
        }
    }
    tbl_give();
    char pt[WS_PT_MAX + 1];
    if (ws_pt_status(pt, sizeof(pt), state, ids, n) == 0) {
        ESP_LOGE(TAG, "status plaintext overflow");
        return;
    }
    ws_send_frame(WS_KIND_STATUS, pt);
}

/* Keepalive tick: re-jitter the component ping (300 s +- 60 s, §10)
 * and piggyback the periodic status frame on the same cadence — no
 * busy loop, one wake per interval. */
static void ws_keepalive_tick(void)
{
    uint32_t now = ws_time_now();
    s_next_tick_s = now + ws_jittered_interval_s();
    if (now - s_ping_at_s >= WS_PING_INTERVAL_S - WS_PING_JITTER_S) {
        /* component-level WS PING (server closes idle at 600 s) */
        esp_websocket_client_set_ping_interval_sec(
            s_ws, ws_jittered_interval_s());
        s_ping_at_s = now;
    }
    ws_send_status();
}

static void ws_tx_alarm(const ws_tx_t *m)
{
    switch ((clock_alarm_event_kind_t)m->kind) {
    case CLOCK_ALARM_RING:
        tbl_take();
        if (m->require_exit) {
            ws_out_add(m->alm, m->date);   /* outstanding occurrence (§11) */
        } else {
            ws_out_clear(m->alm, NULL);    /* fresh plain occurrence */
        }
        ws_missed_clear(m->alm);           /* rang again — no longer missed */
        tbl_give();
        ws_send_event(WS_EV_RING, m->alm, m->date, m->ts);
        break;
    case CLOCK_ALARM_SILENCED:
        tbl_take();
        ws_out_clear(m->alm, NULL);         /* ended (incl. absence proof) */
        tbl_give();
        ws_send_event(WS_EV_SILENCED, m->alm, m->date, m->ts);
        break;
    case CLOCK_ALARM_SNOOZED:
        tbl_take();
        ws_out_clear(m->alm, NULL);
        tbl_give();
        ws_send_event(WS_EV_SNOOZED, m->alm, m->date, m->ts);
        break;
    case CLOCK_ALARM_MISSED:
        /* §11: reported in the WS status "missed" — NOT a §10 event. */
        tbl_take();
        ws_out_clear(m->alm, NULL);
        ws_missed_add(m->alm);
        tbl_give();
        ESP_LOGI(TAG, "miss recorded for %s (§11 cap)", m->alm);
        break;
    default:
        break;
    }
}

/* ---- RX ------------------------------------------------------------------ */

static void ws_rx_frame(const char *data, int len)
{
    ws_frame_t f;
    if (ws_frame_parse((const uint8_t *)data, (size_t)len, &f) != 0) {
        ESP_LOGW(TAG, "frame dropped (bad tag/kind/size)");
        return;   /* T2: fabricated/substituted — silent drop */
    }
    if (!ws_replay_ok(f.ts, ws_time_now())) {
        ESP_LOGW(TAG, "frame dropped (replay window, |now-ts| > %ds)",
                 WS_REPLAY_WINDOW_S);
        return;
    }
    if (f.kind == WS_KIND_STATUS) {
        /* §10 ui status (advisory): src=ui carries the phone's
         * user-presence verdict ("state" present/away/night) — relay it
         * to the P4 as the §18.4 sketch PRESENCE frame, where the
         * alarm-engine presence model consumes it (radar-dark windows).
         * A src=clock frame on a clock-class connection is a DO
         * echo/violation: log + drop. */
        ws_status_pt_t st;
        if (ws_pt_parse_status((const char *)f.pt, &st) != 0) {
            ESP_LOGW(TAG, "ui status dropped (malformed)");
            return;
        }
        if (strcmp(st.src, "ui") != 0) {
            ESP_LOGW(TAG, "status src '%s' on a clock-class link — dropped "
                     "(§10 classes)", st.src);
            return;
        }
        bool present;
        if (st.state[0] == 0) {
            return;   /* state absent/null: the phone has no verdict */
        } else if (strcmp(st.state, "present") == 0 ||
                   strcmp(st.state, "night") == 0) {
            /* night = the user is home (asleep) — NOT absence. */
            present = true;
        } else if (strcmp(st.state, "away") == 0) {
            present = false;
        } else {
            ESP_LOGW(TAG, "ui status state '%s' unknown — dropped (§17)",
                     st.state);
            return;
        }
        ESP_LOGI(TAG, "ui status: state=%s -> PRESENCE relay (present=%d)",
                 st.state, present);
        bus_server_presence(present);
        return;
    }
    ws_event_pt_t ev;
    if (ws_pt_parse_event((const char *)f.pt, &ev) != 0) {
        ESP_LOGW(TAG, "event plaintext dropped (malformed)");
        return;
    }
    if (strcmp(ev.event, WS_EV_EXIT_PROOF) == 0) {
        ws_proof_try(ev.alm, ev.date, ev.occ);
        return;
    }
    /* ring/silenced/snoozed are clock->ui (§10): a compliant DO never
     * relays them to a clock-class connection. Self-discipline: drop. */
    ESP_LOGW(TAG, "clock-class event %s from the server — dropped (§10)",
             ev.event);
}

static void ws_event_handler(void *arg, esp_event_base_t base, int32_t id,
                             void *data)
{
    esp_websocket_event_data_t *e = (esp_websocket_event_data_t *)data;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        s_link_up = true;
        s_backoff_s = WS_BACKOFF_MIN_S;
        s_ping_at_s = ws_time_now();
        esp_websocket_client_set_ping_interval_sec(
            s_ws, ws_jittered_interval_s());
        s_next_tick_s = ws_time_now();   /* status goes out immediately */
        ws_kick();
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
        s_link_up = false;              /* ws_task applies the backoff */
        ws_kick();
        break;
    case WEBSOCKET_EVENT_DATA:
        /* §10 frames are binary; text/ping/pong never carry payloads. */
        if (e && e->data_len > 0 && e->data_ptr && e->op_code == 0x02) {
            ws_rx_frame(e->data_ptr, e->data_len);
        }
        break;
    case WEBSOCKET_EVENT_ERROR:
        break;   /* DISCONNECTED follows on every failure path */
    default:
        break;
    }
}

/* ---- task ---------------------------------------------------------------- */

static void ws_connect(void)
{
    if (!s_ws) {
        return;
    }
    if (esp_websocket_client_is_connected(s_ws)) {
        s_link_up = true;
        return;
    }
    /* stop()+start(): the v1.2 component with auto-reconnect disabled
     * exits its task after a drop (state UNKNOW) — stop() is a benign
     * no-op then and start() re-launches the transport + task. */
    esp_websocket_client_stop(s_ws);
    esp_err_t err = esp_websocket_client_start(s_ws);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ws start: %s", esp_err_to_name(err));
    }
}

static void ws_task(void *arg)
{
    while (1) {
        if (!s_link_up) {
            /* §10: jittered backoff 30 -> 600 s. */
            uint32_t wait = s_backoff_s + ws_rand_below(WS_BACKOFF_JITTER_S);
            vTaskDelay(pdMS_TO_TICKS(wait * 1000));
            ws_connect();
            uint32_t next = s_backoff_s * 2;
            s_backoff_s = next > WS_BACKOFF_MAX_S ? WS_BACKOFF_MAX_S : next;
            continue;
        }
        ws_tx_t m;
        uint32_t now = ws_time_now();
        int32_t until_tick = (int32_t)(s_next_tick_s - now);  /* wrap-safe */
        if (until_tick > 0) {
            if (xQueueReceive(s_tx, &m, pdMS_TO_TICKS((uint32_t)until_tick * 1000)) == pdTRUE) {
                if (m.kind != WS_TX_KICK) {
                    ws_tx_alarm(&m);
                }
                continue;   /* recompute the deadline each iteration */
            }
        }
        ws_keepalive_tick();
    }
}

/* ---- API ------------------------------------------------------------------ */

void ws_client_send_alarm_event(uint8_t alarm_kind, const char *alm,
                                const char *date, uint32_t ts,
                                bool require_exit)
{
    if (!s_tx) {
        return;
    }
    ws_tx_t m;
    memset(&m, 0, sizeof(m));
    m.kind = alarm_kind;
    m.require_exit = require_exit;
    m.ts = ts;
    ws_copy(m.alm, sizeof(m.alm), alm);
    ws_copy(m.date, sizeof(m.date), date ? date : "");
    /* L4: never block the bus RX task on the WS — drop when full. */
    if (xQueueSend(s_tx, &m, 0) != pdTRUE) {
        ESP_LOGW(TAG, "alarm event dropped (queue full): %u %s", alarm_kind, alm);
    }
}

void ws_kick(void)
{
    if (!s_tx) {
        return;
    }
    ws_tx_t m;
    memset(&m, 0, sizeof(m));
    m.kind = WS_TX_KICK;
    xQueueSend(s_tx, &m, 0);
}

void ws_client_set_presence(uint8_t clock_mode)
{
    s_mode = clock_mode;
    s_mode_known = true;
}

esp_err_t ws_client_start(void)
{
    static bool s_started;
    if (s_started) {
        return ESP_OK;
    }
    s_started = true;

    char url[256];
    /* wss:// — esp_websocket_client accepts ws/wss schemes only. */
    const char *host = CLOCK_SERVER_URL_DEFAULT +
        (strncmp(CLOCK_SERVER_URL_DEFAULT, "https://", 8) == 0 ? 8 : 0);
    snprintf(url, sizeof(url), "wss://%s/ws", host);

    char auth[128];
    crypto_engine_auth_header(auth, sizeof(auth));
    /* esp_websocket_client forwards config->headers VERBATIM into the
     * upgrade request (esp-idf transport_ws.c ws_connect appends the
     * string raw — no header name, no CRLF). crypto_engine_auth_header
     * yields only the VALUE ("Bearer <hex64>", net_rows.c), so the full
     * line must be assembled here or the §4 bearer gate never sees
     * AUTH_CLOCK and the class can't be bound at upgrade. */
    char auth_hdr[160];
    snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: %s\r\n", auth);

    const esp_websocket_client_config_t cfg = {
        .uri = url,
        /* §4: the WS upgrade carries the AUTH_CLOCK bearer; class is
         * bound at upgrade and frame origin enforced by class. */
        .headers = auth_hdr,
        .buffer_size = WS_PT_MAX + 64,
        .crt_bundle_attach = esp_crt_bundle_attach,
        /* Keepalive is OURS (jitter, §10): the component's fixed
         * interval is re-armed per tick (see ws_keepalive_tick) and
         * its auto-reconnect is off — the ws task applies the jittered
         * 30->600 s backoff itself. */
        .ping_interval_sec = WS_PING_INTERVAL_S,
        .disable_auto_reconnect = true,
        .network_timeout_ms = 10000,
    };
    s_ws = esp_websocket_client_init(&cfg);
    if (!s_ws) {
        return ESP_FAIL;
    }
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY,
                                  ws_event_handler, NULL);
    s_tx = xQueueCreate(16, sizeof(ws_tx_t));
    if (!s_tx) {
        return ESP_ERR_NO_MEM;
    }
    s_tbl_lock = xSemaphoreCreateMutex();
    if (!s_tbl_lock) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(ws_task, "ws", 4096, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_link_up = false;
    s_next_tick_s = ws_time_now() + ws_jittered_interval_s();
    esp_websocket_client_start(s_ws);
    ESP_LOGI(TAG, "ws radar client up (%s)", url);
    return ESP_OK;
}
