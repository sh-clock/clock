#define _GNU_SOURCE
/*
 * p4_selftest.c — host selftest for the P4 side of the §10 remote
 * control (session 30). Compiles the REAL bus_client.c (the full
 * dispatch: RX task, magic resync, ws sink relay) + REAL
 * alarm_engine.c + REAL alarm_state.c + REAL clock_app.c + REAL
 * row_json.c + REAL bus_proto.c against the ws fake_idf shims, with a
 * fake driver/uart.h whose RX side the test injects REAL bus frames
 * into and whose TX side is captured for assertions.
 *
 * "frame in -> observable action out" cases (one per §10-wired
 * command that reaches the P4):
 *   S1  BUS_T_EXIT_PROOF_SEALED in -> the RINGING require_exit alarm
 *       ENDS: SILENCED event queued (audio/LED/banner/ALARM-mode
 *       release ride it on the device) + BUS_T_ALARM_EVENT(SILENCED)
 *       relayed to the C61 + no 5-min escalation re-ring afterwards.
 *   S5  night regression (radar dark, no phone verdict): a ringing
 *       require_exit alarm KEEPS ringing (session-21 defect stays
 *       fixed under the two-source presence model).
 *   S2  BUS_T_PRESENCE(0) in (phone "away", radar dark) -> after
 *       CLOCK_ALARM_EXIT_ABSENCE_SECONDS the ringing require_exit
 *       alarm ends via the local absence proof: SILENCED event +
 *       BUS_T_EXIT_PROOF frame relayed to the C61 (the §10 proof the
 *       engine seals and never re-originates on the WS).
 *   S3  phone "away" then PRESENCE(1) -> absence is canceled: the
 *       alarm keeps ringing through the window.
 *   S4  radar present SHADOWS phone away (source priority): keeps
 *       ringing.
 *   S6  PRESENCE while idle + malformed PRESENCE body + a stray proof
 *       for an unknown alarm -> no-ops, no crash.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <stdbool.h>

#include "fake_sched.h"
#include "driver/uart.h"
#include "clock_model.h"
#include "clock_app.h"
#include "alarm_engine.h"
#include "bus_proto.h"
#include "bus_client.h"
#include "pps_time.h"

/* ---- test state --------------------------------------------------------- */

static int g_fail;
#define CHECK(cond, ...) do {                                          \
    if (!(cond)) {                                                       \
        g_fail++;                                                        \
        printf("FAIL %s:%d: ", __FILE__, __LINE__);                      \
        printf(__VA_ARGS__);                                             \
        printf("\n");                                                   \
    } else {                                                             \
        printf("ok   " __VA_ARGS__);                                    \
        printf("\n");                                                   \
    }                                                                   \
} while (0)

static const char DATE[] = "2026-12-21";
static const char ALM_A[] = "alm:11111111-1111-4111-8111-111111111111"; /* 06:30 S1 */
static const char ALM_B[] = "alm:22222222-2222-4222-8222-222222222222"; /* 07:00 S5 */
static const char ALM_C[] = "alm:33333333-3333-4333-8333-333333333333"; /* 07:30 S2 */
static const char ALM_D[] = "alm:44444444-4444-4444-8444-444444444444"; /* 08:00 S3 */
static const char ALM_E[] = "alm:55555555-5555-4555-8555-555555555555"; /* 08:30 S4 */
static const char ALM_F[] = "alm:66666666-6666-4666-8666-666666666666"; /* 09:00 S7 */
static const char ALM_G[] = "alm:77777777-7777-4777-8777-777777777777"; /* 15:30 S8 */

static uint64_t now_us_real(void)
{
    struct timespec t; clock_gettime(CLOCK_REALTIME, &t);
    return (uint64_t)t.tv_sec * 1000000ULL + t.tv_nsec / 1000;
}

static uint64_t g_virt_target;
static bool c_virt(void) { return fs_now_ms() >= g_virt_target; }

/* ---- fakes -------------------------------------------------------------- */

/* esp_timer: real monotonic — only bus_client_engine_alive() reads it
 * (no assertion does; it keeps the alarm task off a second clock). */
int64_t esp_timer_get_time(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

/* pps_time: wall epoch derived from the VIRTUAL clock (the alarm task
 * ticks once per virtual second via clock_time_wait_second). */
static time_t s_epoch_base;
static uint64_t s_epoch_at_ms;
static int32_t s_tz;

void clock_time_set_epoch(time_t t, int32_t tz_off)
{
    s_epoch_base = t;
    s_epoch_at_ms = fs_now_ms();
    s_tz = tz_off;
}
time_t clock_time_epoch(void)
{
    return s_epoch_base + (time_t)((fs_now_ms() - s_epoch_at_ms) / 1000ULL);
}
int32_t clock_time_tz_offset(void) { return s_tz; }
void clock_time_wait_second(void) { vTaskDelay(1000); }

/* power_modes / ota_update / UI externs bus_client.c references — the
 * real ones are LVGL/flash citizens, out of scope for this test. */
clock_mode_t power_modes_get(void) { return CLOCK_MODE_ACTIVE; }
void ota_update_on_stream_frame(uint8_t type, const uint8_t *body, uint16_t len)
{ (void)type; (void)body; (void)len; }
void ota_update_on_key_frame(const bus_ota_key_t *k) { (void)k; }
void ota_update_on_avail(const bus_ota_avail_t *a) { (void)a; }
/* v5.10 (F4) / v5.11 (wave-7): the pairing-time K_ota_bus export —
 * bus_client.c defers it to the real P4's ota task (NVS enroll +
 * proof-of-hold ACK off the rx hot path); here it is a capture no-op. */
void ota_update_on_bus_key_frame(const uint8_t *body, uint16_t len)
{ (void)body; (void)len; }
void ui_calendar_refresh(void) {}
void ui_settings_alarms_refresh(void) {}
void display_lock(void) {}
void display_unlock(void) {}

/* ---- fake UART: TX captured, RX injected -------------------------------- */

static pthread_mutex_t uart_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t uart_cond = PTHREAD_COND_INITIALIZER;
static uint8_t rx_buf[8192];
static size_t rx_have;
static uint8_t tx_cap[16384];
static size_t tx_have;

void p4_uart_inject(const uint8_t *bytes, size_t n)
{
    pthread_mutex_lock(&uart_mu);
    if (rx_have + n <= sizeof(rx_buf)) {
        memcpy(rx_buf + rx_have, bytes, n);
        rx_have += n;
    } else {
        printf("[uart] RX OVERFLOW — injection dropped\n");
    }
    pthread_cond_broadcast(&uart_cond);
    pthread_mutex_unlock(&uart_mu);
}

size_t p4_uart_tx_drain(uint8_t *out, size_t cap)
{
    pthread_mutex_lock(&uart_mu);
    size_t n = tx_have < cap ? tx_have : cap;
    memcpy(out, tx_cap, n);
    tx_have = 0;
    pthread_mutex_unlock(&uart_mu);
    return n;
}

esp_err_t uart_driver_install(uart_port_t u, int rb, int tb, int q, void *qq, int i)
{ (void)u; (void)rb; (void)tb; (void)q; (void)qq; (void)i; return ESP_OK; }
esp_err_t uart_param_config(uart_port_t u, const uart_config_t *c)
{ (void)u; (void)c; return ESP_OK; }
esp_err_t uart_set_pin(uart_port_t u, int t, int r, int rt, int ct)
{ (void)u; (void)t; (void)r; (void)rt; (void)ct; return ESP_OK; }
esp_err_t uart_set_mode(uart_port_t u, uart_mode_t m)
{ (void)u; (void)m; return ESP_OK; }

int uart_read_bytes(uart_port_t u, void *buf, uint32_t len, uint32_t ticks)
{
    (void)u; (void)ticks;
    /* Park on a REAL cond (NOT a virtual sleeper): the virtual clock
     * must stay driven by the alarm task's 1 s ticks alone, so an idle
     * bus task never stretches pump steps. 200 ms real timeout keeps
     * this a polite poll loop. */
    struct timespec ts;
    pthread_mutex_lock(&uart_mu);
    for (;;) {
        if (rx_have > 0) {
            uint32_t n = rx_have < len ? (uint32_t)rx_have : len;
            memcpy(buf, rx_buf, n);
            memmove(rx_buf, rx_buf + n, rx_have - n);
            rx_have -= n;
            pthread_mutex_unlock(&uart_mu);
            return (int)n;
        }
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200 * 1000 * 1000;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&uart_cond, &uart_mu, &ts);
    }
}

int uart_write_bytes(uart_port_t u, const void *src, size_t size)
{
    (void)u;
    pthread_mutex_lock(&uart_mu);
    if (tx_have + size <= sizeof(tx_cap)) {
        memcpy(tx_cap + tx_have, src, size);
        tx_have += size;
    } else {
        printf("[uart] TX CAPTURE OVERFLOW — frame dropped from capture\n");
    }
    pthread_mutex_unlock(&uart_mu);
    return (int)size;
}

/* ---- observation logs ---------------------------------------------------- */

typedef struct { uint8_t type; uint16_t len; uint8_t body[96]; } txframe_t;
static txframe_t g_frames[256];
static int g_nframes;

typedef struct { uint8_t kind; char alm[48]; char date[11]; } alarm_ev_t;
static alarm_ev_t g_events[256];
static int g_nevents;

/* Drain the alarm event queue like the device's audio task does
 * (audio_alarm.c: the queue receive + alarm_engine_ring_seen mirror —
 * the escalation slot must open for a require_exit ring). */
static void drain_events(void)
{
    QueueHandle_t q = alarm_engine_event_queue();
    if (!q) {
        return;
    }
    clock_alarm_event_t ev;
    while (xQueueReceive(q, &ev, 0) == pdTRUE) {
        if (g_nevents < 256) {
            g_events[g_nevents].kind = (uint8_t)ev.kind;
            snprintf(g_events[g_nevents].alm, 48, "%s", ev.alarm.id);
            snprintf(g_events[g_nevents].date, 11, "%s", ev.date);
            g_nevents++;
        }
        alarm_engine_ring_seen(&ev);   /* the audio task's observation */
    }
}

static void parse_tx(void)
{
    static uint8_t buf[16384];
    size_t n = p4_uart_tx_drain(buf, sizeof(buf));
    size_t off = 0;
    while (off < n) {
        bus_frame_t f;
        int used = bus_frame_parse(buf + off, n - off, &f);
        if (used <= 0) {
            break;
        }
        if (g_nframes < 256) {
            g_frames[g_nframes].type = f.type;
            g_frames[g_nframes].len = f.len;
            memcpy(g_frames[g_nframes].body, f.body,
                   f.len < 96 ? f.len : 96);
            g_nframes++;
        }
        off += (size_t)used;
    }
}

/* pump + observe until cond or the real-time budget dies */
static bool wait_for(bool (*cond)(void), uint64_t real_ms)
{
    uint64_t dl = now_us_real() + real_ms * 1000ULL;
    while (!cond()) {
        if (now_us_real() > dl) {
            return false;
        }
        uint64_t slice = now_us_real() + 25000ULL > dl ? dl : now_us_real() + 25000ULL;
        fs_pump(slice);
        drain_events();
        parse_tx();
    }
    return true;
}

/* pump for a fixed VIRTUAL duration (ms), observing along the way */
static void pump_virt(uint64_t virt_ms, uint64_t real_ms)
{
    g_virt_target = fs_now_ms() + virt_ms;
    if (!wait_for(c_virt, real_ms)) {
        printf("WARN: pump_virt(%llu) hit the real-time budget\n",
               (unsigned long long)virt_ms);
    }
    drain_events();
    parse_tx();
}

static void inject_frame(uint8_t type, const void *body, uint16_t len)
{
    uint8_t wire[16 + 1200];
    size_t n = bus_frame_encode(type, (const uint8_t *)body, len, wire);
    p4_uart_inject(wire, n);
}

/* ---- event/frame predicates ---------------------------------------------- */

static bool ev_has(clock_alarm_event_kind_t kind, const char *alm)
{
    for (int i = 0; i < g_nevents; i++) {
        if (g_events[i].kind == (uint8_t)kind &&
            strcmp(g_events[i].alm, alm) == 0) {
            return true;
        }
    }
    return false;
}

static int ev_count(clock_alarm_event_kind_t kind, const char *alm)
{
    int c = 0;
    for (int i = 0; i < g_nevents; i++) {
        if (g_events[i].kind == (uint8_t)kind &&
            strcmp(g_events[i].alm, alm) == 0) {
            c++;
        }
    }
    return c;
}

static int tx_count(uint8_t type, const void *body_prefix, size_t prefix)
{
    int c = 0;
    for (int i = 0; i < g_nframes; i++) {
        if (g_frames[i].type != type) {
            continue;
        }
        if (prefix && memcmp(g_frames[i].body, body_prefix, prefix) != 0) {
            continue;
        }
        c++;
    }
    return c;
}

static bool c_ring_a(void) { return ev_has(CLOCK_ALARM_RING, ALM_A); }
static bool c_ring_b(void) { return ev_has(CLOCK_ALARM_RING, ALM_B); }
static bool c_ring_c(void) { return ev_has(CLOCK_ALARM_RING, ALM_C); }
static bool c_ring_d(void) { return ev_has(CLOCK_ALARM_RING, ALM_D); }
static bool c_ring_e(void) { return ev_has(CLOCK_ALARM_RING, ALM_E); }
static bool ev_ring_f(void) { return ev_has(CLOCK_ALARM_RING, ALM_F); }
static bool ev_ring_g(void) { return ev_has(CLOCK_ALARM_RING, ALM_G); }
static bool c_sil_a(void) { return ev_has(CLOCK_ALARM_SILENCED, ALM_A); }
static bool c_sil_b(void) { return ev_has(CLOCK_ALARM_SILENCED, ALM_B); }
static bool c_sil_d(void) { return ev_has(CLOCK_ALARM_SILENCED, ALM_D); }

static void seed_alarm(const char *id, uint8_t hh, uint8_t mm)
{
    clock_alarm_t a;
    memset(&a, 0, sizeof(a));
    snprintf(a.id, sizeof(a.id), "%s", id);
    a.kind = CLOCK_ALARM_WEEKLY;
    a.days = 0x7F;               /* every day */
    a.hh = hh;
    a.mm = mm;
    a.enabled = true;
    a.require_exit = true;       /* the §11 escalation class under test */
    static clock_alarm_t all[8];
    static int n;
    all[n++] = a;
    clock_row_cache_replace(all, (size_t)n);
}

int main(void)
{
    /* Pin the C library to UTC (same rationale as stress_driver.c /
     * ui_visual_harness.c, commit 4dccc5c): the product computes local
     * wall time as epoch + tz_offset and localtime_r's the sum — on the
     * ESP32 target TZ is never set, so localtime_r is UTC. A host glibc
     * honors $TZ (e.g. this HKT sandbox = UTC+8), double-shifting every
     * alarm date / occurrence window and failing the suite on non-UTC
     * hosts even though CI (UTC) is green. */
    setenv("TZ", "UTC", 1);
    tzset();
    fs_init();
    printf("== (0) boot: cache + alarm engine + bus client (REAL sources) ==\n");
    CHECK(clock_app_init() == ESP_OK, "clock_app_init");
    seed_alarm(ALM_A, 6, 30);
    seed_alarm(ALM_B, 7, 0);
    seed_alarm(ALM_C, 7, 30);
    seed_alarm(ALM_D, 8, 0);
    seed_alarm(ALM_E, 8, 30);
    CHECK(alarm_engine_start() == ESP_OK, "alarm_engine_start");
    CHECK(bus_client_start() == ESP_OK, "bus_client_start");

    /* base wall time 2026-12-21 06:29:50 UTC (tz 0 => wall == UTC);
     * the ring dates below are all "2026-12-21". */
    struct tm t0 = { .tm_year = 126, .tm_mon = 11, .tm_mday = 21,
                     .tm_hour = 6, .tm_min = 29, .tm_sec = 50 };
    clock_time_set_epoch(timegm(&t0), 0);
    CHECK(clock_time_epoch() == timegm(&t0), "fake wall clock set");

    /* the boot TELEMETRY (bus_client_start) rides the fake UART */
    drain_events();
    parse_tx();
    CHECK(tx_count(BUS_T_TELEMETRY, NULL, 0) >= 1, "boot TELEMETRY relayed");
    g_nframes = 0;   /* scenarios count from here */

    printf("\n== (S1) EXIT_PROOF_SEALED frame ends the RINGING require_exit alarm ==\n");
    CHECK(wait_for(c_ring_a, 15000), "ALM_A rang (06:30, real scheduler tick)");
    CHECK(alarm_is_active(), "alarm_is_active true while ringing");
    {
        int rings = ev_count(CLOCK_ALARM_RING, ALM_A);
        CHECK(rings == 1, "one RING event so far (%d)", rings);
    }
    CHECK(tx_count(BUS_T_ALARM_EVENT, NULL, 0) >= 1,
          "RING relayed to the C61 (ws sink -> BUS_T_ALARM_EVENT)");
    {
        bus_event_t want;
        memset(&want, 0, sizeof(want));
        want.kind = (uint8_t)CLOCK_ALARM_RING;
        memcpy(want.alm, ALM_A, strlen(ALM_A));
        CHECK(tx_count(BUS_T_ALARM_EVENT, &want, 1 + 48) == 1,
              "relay frame is the RING for ALM_A");
        bool req = false;
        for (int i = 0; i < g_nframes; i++) {
            if (g_frames[i].type == BUS_T_ALARM_EVENT &&
                g_frames[i].len == sizeof(bus_event_t)) {
                bus_event_t e;
                memcpy(&e, g_frames[i].body, sizeof(e));
                if (e.kind == (uint8_t)CLOCK_ALARM_RING &&
                    strcmp(e.alm, ALM_A) == 0) {
                    req = !!(e.flags & BUS_EVENT_F_REQUIRE_EXIT);
                }
            }
        }
        CHECK(req, "relay carries BUS_EVENT_F_REQUIRE_EXIT (v5.1)");
    }
    /* THE FIX: before session 30 this only closed the escalation slot —
     * the ring kept playing (audio/LED/banner/ALARM mode all stuck). */
    bus_exit_proof_t proof;
    memset(&proof, 0, sizeof(proof));
    memcpy(proof.alm, ALM_A, strlen(ALM_A));
    memcpy(proof.date, DATE, strlen(DATE));
    memcpy(proof.occ, "0011223344556677", 16);
    inject_frame(BUS_T_EXIT_PROOF_SEALED, &proof, sizeof(proof));
    CHECK(wait_for(c_sil_a, 10000), "SILENCED emitted (alarm ENDED)");
    CHECK(!alarm_is_active(), "alarm_is_active false after the proof");
    {
        bus_event_t want;
        memset(&want, 0, sizeof(want));
        want.kind = (uint8_t)CLOCK_ALARM_SILENCED;
        memcpy(want.alm, ALM_A, strlen(ALM_A));
        CHECK(tx_count(BUS_T_ALARM_EVENT, &want, 1 + 48) == 1,
              "SILENCED relayed to the C61 (§10 event)");
    }
    /* no 5-min escalation re-ring after the proof */
    pump_virt(400000, 30000);
    CHECK(ev_count(CLOCK_ALARM_RING, ALM_A) == 1,
          "no escalation re-ring after the proof (slot closed)");
    CHECK(!alarm_is_active(), "still not ringing after 400 s");

    printf("\n== (S5) radar dark + NO phone verdict: keeps ringing (night regression) ==\n");
    alarm_engine_presence_unknown();      /* the night modes cut the LD2450 */
    CHECK(wait_for(c_ring_b, 20000), "ALM_B rang (07:00)");
    pump_virt(70000, 20000);              /* > EXIT_ABSENCE_SECONDS (30) */
    CHECK(ev_count(CLOCK_ALARM_SILENCED, ALM_B) == 0,
          "no self-silence with no presence source (honest-sensor rule)");
    CHECK(alarm_is_active(), "still ringing");
    /* a proof for a DIFFERENT (already-ended) alarm must not end this one */
    inject_frame(BUS_T_EXIT_PROOF_SEALED, &proof, sizeof(proof));
    pump_virt(3000, 10000);
    CHECK(ev_count(CLOCK_ALARM_SILENCED, ALM_B) == 0,
          "stale-alm proof rejected (no matching outstanding occurrence)");
    CHECK(alarm_is_active(), "still ringing after the stale proof");
    bus_exit_proof_t pb;
    memset(&pb, 0, sizeof(pb));
    memcpy(pb.alm, ALM_B, strlen(ALM_B));
    memcpy(pb.date, DATE, strlen(DATE));
    inject_frame(BUS_T_EXIT_PROOF_SEALED, &pb, sizeof(pb));
    CHECK(wait_for(c_sil_b, 10000), "correct proof ends ALM_B");
    CHECK(ev_count(CLOCK_ALARM_RING, ALM_A) == 1, "still exactly one ALM_A ring");

    printf("\n== (S2) PRESENCE(0) (phone away, radar dark) -> absence proof ends it ==\n");
    CHECK(wait_for(c_ring_c, 30000), "ALM_C rang (07:30)");
    uint8_t away = 0, home = 1;
    inject_frame(BUS_T_PRESENCE, &away, 1);
    /* 30 s of held absence (CONFIG_CLOCK_ALARM_EXIT_ABSENCE_SECONDS) */
    pump_virt(40000, 30000);
    CHECK(ev_count(CLOCK_ALARM_SILENCED, ALM_C) >= 1,
          "phone-away absence ended the require_exit alarm (§11)");
    CHECK(!alarm_is_active(), "nothing ringing after the absence proof");
    {
        /* the local proof rides the bus app->engine (the C61 seals it;
         * §10 forbids the clock from ORIGINATING exit_proof on the WS) */
        bool seen = false;
        for (int i = 0; i < g_nframes; i++) {
            if (g_frames[i].type != BUS_T_EXIT_PROOF ||
                g_frames[i].len < sizeof(bus_exit_proof_t)) {
                continue;
            }
            bus_exit_proof_t p;
            memcpy(&p, g_frames[i].body, sizeof(p));
            if (strcmp(p.alm, ALM_C) == 0 && strcmp(p.date, DATE) == 0) {
                seen = true;
            }
        }
        CHECK(seen, "BUS_T_EXIT_PROOF (alm+date) relayed to the C61");
    }

    printf("\n== (S3) phone away then PRESENCE(1): absence canceled, keeps ringing ==\n");
    /* clear S2's away verdict + latch FIRST, so the cancel below is
     * non-vacuous (with the latch still armed D could never end and
     * the assertions would pass trivially) */
    inject_frame(BUS_T_PRESENCE, &home, 1);
    pump_virt(2000, 10000);
    CHECK(wait_for(c_ring_d, 30000), "ALM_D rang (08:00)");
    CHECK(alarm_is_active(), "ALM_D ringing");
    inject_frame(BUS_T_PRESENCE, &away, 1);
    pump_virt(20000, 20000);              /* below the 30 s window */
    CHECK(ev_count(CLOCK_ALARM_SILENCED, ALM_D) == 0 && alarm_is_active(),
          "absence below the window does not end it");
    inject_frame(BUS_T_PRESENCE, &home, 1);
    pump_virt(60000, 30000);               /* past the window */
    CHECK(ev_count(CLOCK_ALARM_SILENCED, ALM_D) == 0,
          "phone 'present' canceled the absence — no SILENCED");
    CHECK(alarm_is_active(), "ALM_D still ringing");
    bus_exit_proof_t pd;
    memset(&pd, 0, sizeof(pd));
    memcpy(pd.alm, ALM_D, strlen(ALM_D));
    memcpy(pd.date, DATE, strlen(DATE));
    inject_frame(BUS_T_EXIT_PROOF_SEALED, &pd, sizeof(pd));
    CHECK(wait_for(c_sil_d, 10000), "remote proof still ends it (S1 path)");

    printf("\n== (S4) radar present SHADOWS phone away (source priority) ==\n");
    alarm_engine_set_presence(true);       /* LD2450 on, sees the person */
    CHECK(wait_for(c_ring_e, 30000), "ALM_E rang (08:30)");
    inject_frame(BUS_T_PRESENCE, &away, 1);
    pump_virt(60000, 30000);
    CHECK(ev_count(CLOCK_ALARM_SILENCED, ALM_E) == 0,
          "radar verdict outranks the phone — no absence proof");
    CHECK(alarm_is_active(), "ALM_E still ringing");
    bus_exit_proof_t pe;
    memset(&pe, 0, sizeof(pe));
    memcpy(pe.alm, ALM_E, strlen(ALM_E));
    memcpy(pe.date, DATE, strlen(DATE));
    inject_frame(BUS_T_EXIT_PROOF_SEALED, &pe, sizeof(pe));
    pump_virt(5000, 10000);
    CHECK(!alarm_is_active(), "cleanup: remote proof ended ALM_E");

    printf("\n== (S6) idle PRESENCE / malformed body / stray proof: no-ops ==\n");
    g_nevents = 0;
    int proofs_before = tx_count(BUS_T_EXIT_PROOF, NULL, 0);
    inject_frame(BUS_T_PRESENCE, &away, 1);
    inject_frame(BUS_T_PRESENCE, &home, 1);
    inject_frame(BUS_T_PRESENCE, NULL, 0);          /* len 0: dropped */
    uint8_t two[2] = { 1, 2 };
    inject_frame(BUS_T_PRESENCE, two, 2);           /* extra byte: body[0] read */
    bus_exit_proof_t stray;
    memset(&stray, 0, sizeof(stray));
    memcpy(stray.alm, "alm:99999999-9999-4999-8999-999999999999", 39);
    memcpy(stray.date, DATE, strlen(DATE));
    inject_frame(BUS_T_EXIT_PROOF_SEALED, &stray, sizeof(stray));
    pump_virt(5000, 10000);
    drain_events();
    parse_tx();
    CHECK(g_nevents == 0, "no events from idle PRESENCE / stray proof");
    CHECK(tx_count(BUS_T_EXIT_PROOF, NULL, 0) == proofs_before,
          "no new proof relayed while nothing rings");

    printf("\n== (S7) require_exit escalation cap: MISSED ends the ring (P2-1) ==\n");
    /* ALM_F 09:00 require_exit: rings, then the wall clock jumps past
     * the 360-min escalation cap -> MISSED must emit AND untrack (the
     * pre-fix path never untracked: alarm_is_active() stuck true, the
     * banner stayed up, and any later end emitted a spurious
     * SILENCED). */
    seed_alarm(ALM_F, 9, 0);
    CHECK(wait_for(ev_ring_f, 60000), "ALM_F rang (09:00, require_exit)");
    CHECK(alarm_is_active(), "ringing before the cap");
    {
        /* +366 min: since_first >= 360 min AND since_last >= 5 min at
         * the very next engine tick. */
        clock_time_set_epoch(clock_time_epoch() + 366 * 60, 0);
        pump_virt(10000, 30000);
    }
    CHECK(ev_has(CLOCK_ALARM_MISSED, ALM_F), "MISSED emitted at the cap");
    CHECK(!alarm_is_active(), "alarm_is_active FALSE after MISSED (untracked)");
    CHECK(ev_count(CLOCK_ALARM_SILENCED, ALM_F) == 0,
          "no spurious SILENCED for the missed alarm");

    printf("\n== (S8) snooze re-ring cancelled when the row is disabled (P2-2) ==\n");
    /* ALM_G 15:30 (weekly, require_exit=false): ring -> snooze 5 min
     * -> disable the row mid-snooze -> the re-ring must NOT fire (and
     * last_fired is not consumed: nothing rings). */
    {
        clock_alarm_t a;
        memset(&a, 0, sizeof(a));
        snprintf(a.id, sizeof(a.id), "%s", ALM_G);
        a.kind = CLOCK_ALARM_WEEKLY;
        a.days = 0x7F; a.hh = 15; a.mm = 30;
        a.enabled = true;
        a.require_exit = false;   /* snoozable class */
        clock_alarm_t all[CLOCK_ALARM_MAX];
        size_t n = clock_row_cache_alarms(all, CLOCK_ALARM_MAX);
        if (n < CLOCK_ALARM_MAX) {
            all[n++] = a;
        }
        clock_row_cache_replace(all, n);
    }
    CHECK(wait_for(ev_ring_g, 60000), "ALM_G rang (15:30)");
    CHECK(alarm_is_active(), "ALM_G ringing");
    alarm_user_snooze(5);
    drain_events();
    CHECK(ev_has(CLOCK_ALARM_SNOOZED, ALM_G), "SNOOZED emitted");
    CHECK(!alarm_is_active(), "not ringing while snoozed");
    {
        /* disable the row mid-snooze */
        clock_alarm_t all[CLOCK_ALARM_MAX];
        size_t n = clock_row_cache_alarms(all, CLOCK_ALARM_MAX);
        for (size_t i = 0; i < n; i++) {
            if (strcmp(all[i].id, ALM_G) == 0) {
                all[i].enabled = false;
            }
        }
        clock_row_cache_replace(all, n);
    }
    pump_virt(6 * 60 * 1000, 60000);   /* past the 15:35 re-ring */
    CHECK(ev_count(CLOCK_ALARM_RING, ALM_G) == 1,
          "NO re-ring after the row was disabled mid-snooze");
    CHECK(!alarm_is_active(), "still quiet after the cancelled re-ring");

    fs_stop_all();
    printf("\n%s (failures: %d)\n", g_fail ? "P4 SELFTEST FAILED" : "P4 SELFTEST PASSED", g_fail);
    return g_fail ? 1 : 0;
}
