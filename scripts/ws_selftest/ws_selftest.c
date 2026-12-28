#define _GNU_SOURCE
/*
 * ws_selftest.c — host selftest for the §10 WS radar wiring (session
 * 24). Compiles the REAL main/ws_frame.c + main/ws_client.c +
 * main/crypto_engine.c + main/bus_proto.c against fake_idf shims and
 * drives the client state machine over a real loopback POSIX socket
 * with a virtual clock (fast: 30->600 s backoff runs in milliseconds).
 *
 * Independent cross-checks: K_c2u HKDF, the GCM AAD binding and the
 * occ HMAC are re-derived HERE with plain OpenSSL and must agree with
 * the device code paths (non-vacuous: the test never calls the device
 * builders for its expected values).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <time.h>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/kdf.h>

#include "fake_sched.h"
#include "esp_websocket_client.h"
#include "clock_model.h"
#include "ws_frame.h"
#include "ws_client.h"
#include "crypto_engine.h"
#include "bus_proto.h"

/* ---- test state --------------------------------------------------------- */

static const uint8_t AES1[32] = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
    17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32
};
static const char ALM1[] = "alm:11111111-1111-4111-8111-111111111111";
static const char ALM2[] = "alm:22222222-2222-4222-8222-222222222222";
static const char ALM3[] = "alm:33333333-3333-4333-8333-333333333333";
static const char ALM9[] = "alm:99999999-9999-4999-8999-999999999999";
static const char DATE1[] = "2026-12-20";
static const char DATE2[] = "2026-12-21";

static uint8_t K_c2u[32];
static uint8_t K_data[32];

static int g_fail;
#define CHECK(cond, ...) do {                                        \
    if (!(cond)) {                                                    \
        g_fail++;                                                     \
        printf("FAIL %s:%d: ", __FILE__, __LINE__);                   \
        printf(__VA_ARGS__);                                          \
        printf("\n");                                                 \
    } else {                                                          \
        printf("ok   " __VA_ARGS__);                                   \
        printf("\n");                                                 \
    }                                                                 \
} while (0)

static uint64_t now_us_real(void)
{
    struct timespec t; clock_gettime(CLOCK_REALTIME, &t);
    return (uint64_t)t.tv_sec * 1000000ULL + t.tv_nsec / 1000;
}

/* wall clock override (ws_time_now is weak in ws_client.c) */
uint32_t ws_time_now(void) { return (uint32_t)(fs_now_ms() / 1000); }

static bool wait_for(bool (*cond)(void), uint64_t real_ms)
{
    uint64_t dl = now_us_real() + real_ms * 1000ULL;
    while (!cond()) {
        uint64_t now = now_us_real();
        if (now > dl) return false;
        /* pump in small slices so the condition is re-checked often —
         * a single fs_pump(dl) would burn the whole window */
        uint64_t slice = now + 25000ULL > dl ? dl : now + 25000ULL;
        fs_pump(slice);
    }
    return true;
}

/* ---- independent crypto (plain OpenSSL, not the shims) ------------------ */

static void xhkdf(uint8_t out[32], const char *info)
{
    uint8_t salt[32] = { 0 };   /* absent salt == HashLen zeros (RFC 5869) */
    EVP_PKEY_CTX *p = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, NULL);
    size_t olen = 32;
    if (!p || EVP_PKEY_derive_init(p) <= 0 ||
        EVP_PKEY_CTX_set_hkdf_md(p, EVP_sha256()) <= 0 ||
        EVP_PKEY_CTX_set1_hkdf_salt(p, salt, sizeof(salt)) <= 0 ||
        EVP_PKEY_CTX_set1_hkdf_key(p, AES1, 32) <= 0 ||
        EVP_PKEY_CTX_add1_hkdf_info(p, (const uint8_t *)info, (int)strlen(info)) <= 0 ||
        EVP_PKEY_derive(p, out, &olen) <= 0) {
        printf("FATAL: hkdf\n"); exit(1);
    }
    EVP_PKEY_CTX_free(p);
}

static void xhmac(uint8_t out[32], const void *key, size_t klen,
                 const void *msg, size_t mlen)
{
    unsigned int l = 0;
    if (!HMAC(EVP_sha256(), key, (int)klen, msg, mlen, out, &l)) {
        printf("FATAL: hmac\n"); exit(1);
    }
}

static void xocc_hex(char out[17], const char *alm, const char *date)
{
    char msg[128];
    int n = snprintf(msg, sizeof(msg), "occ:%s:%s", alm, date);
    uint8_t mac[32];
    xhmac(mac, K_c2u, 32, msg, (size_t)n);
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++) {
        out[i * 2] = hx[mac[i] >> 4];
        out[i * 2 + 1] = hx[mac[i] & 0xF];
    }
    out[16] = 0;
}

/* independent GCM seal with explicit key (device path never used) */
static size_t xgcm_seal(uint8_t *out, const uint8_t key[32], const uint8_t nonce[12],
                        const uint8_t *aad, size_t aad_len,
                        const uint8_t *pt, size_t pt_len)
{
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int n = 0, total = 0;
    uint8_t tag[16];
    EVP_EncryptInit_ex(c, EVP_aes_256_gcm(), NULL, NULL, NULL);
    EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_IVLEN, 12, NULL);
    EVP_EncryptInit_ex(c, NULL, NULL, key, nonce);
    EVP_EncryptUpdate(c, NULL, &n, aad, (int)aad_len);
    if (pt_len) EVP_EncryptUpdate(c, out, &n, pt, (int)pt_len);
    total = n;
    EVP_EncryptFinal_ex(c, out + total, &n);
    total += n;
    EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, tag);
    memcpy(out + total, tag, 16);
    EVP_CIPHER_CTX_free(c);
    return (size_t)total + 16;
}

static int xgcm_open(uint8_t *out, const uint8_t key[32], const uint8_t nonce[12],
                     const uint8_t *aad, size_t aad_len,
                     const uint8_t *ct, size_t ct_len)
{
    if (ct_len < 16) return -1;
    size_t body = ct_len - 16;
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int n = 0, total = 0, ok = -1;
    EVP_DecryptInit_ex(c, EVP_aes_256_gcm(), NULL, NULL, NULL);
    EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_IVLEN, 12, NULL);
    EVP_DecryptInit_ex(c, NULL, NULL, key, nonce);
    EVP_DecryptUpdate(c, NULL, &n, aad, (int)aad_len);
    if (body == 0 || EVP_DecryptUpdate(c, out, &n, ct, (int)body)) {
        total = n;
        if (EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_TAG, 16, (void *)(ct + body)) == 1 &&
            EVP_DecryptFinal_ex(c, out + total, &n) == 1) ok = (int)(total + n);
    }
    EVP_CIPHER_CTX_free(c);
    return ok;
}

/* independent §10 frame build (server-side peer) */
static size_t xframe(uint8_t *out, uint8_t kind, uint32_t ts, const char *pt)
{
    uint8_t aad[7] = { 'w', 's', kind, (uint8_t)(ts >> 24), (uint8_t)(ts >> 16),
                       (uint8_t)(ts >> 8), (uint8_t)ts };
    uint8_t nonce[12];
    for (int i = 0; i < 12; i++) nonce[i] = (uint8_t)(fs_rand() & 0xFF);
    out[0] = kind;
    out[1] = (uint8_t)(ts >> 24); out[2] = (uint8_t)(ts >> 16);
    out[3] = (uint8_t)(ts >> 8); out[4] = (uint8_t)ts;
    size_t n = xgcm_seal(out + 5 + 12, K_c2u, nonce, aad, 7,
                         (const uint8_t *)pt, strlen(pt));
    memcpy(out + 5, nonce, 12);
    return 5 + 12 + n;
}

/* ---- fake bus_server relay target (records SEALED proofs) ---------------- */

typedef struct { char alm[48]; char date[11]; char occ[17]; } sealed_t;
static sealed_t g_sealed[16];
static int g_nsealed;
static int g_exit_proof_tx_seen;   /* frames the CLIENT sent containing exit_proof */
static int g_presence_calls;       /* §10 ui status -> PRESENCE relays (session 30) */
static int g_presence_log[64];

static void auth_header(char *out, size_t cap)
{
    const uint8_t *tok = AES1;   /* any 32B NVS blob stands in for AUTH_CLOCK */
    (void)cap;
    snprintf(out, 128, "Bearer ");
    for (int i = 0; i < 32; i++) snprintf(out + 7 + i * 2, 3, "%02x", tok[i]);
}
void crypto_engine_auth_header(char *out, size_t cap) { auth_header(out, cap); }

void bus_server_exit_proof_sealed(const char *alm, const char *date, const char *occ)
{
    if (g_nsealed < 16) {
        snprintf(g_sealed[g_nsealed].alm, 48, "%s", alm);
        snprintf(g_sealed[g_nsealed].date, 11, "%s", date);
        snprintf(g_sealed[g_nsealed].occ, 17, "%s", occ);
        g_nsealed++;
    }
    printf("[bus] EXIT_PROOF_SEALED %s %s occ=%s\n", alm, date, occ);
}

/* session 30: the engine relays the phone's §10 status "state" verdict
 * to the P4 as the §18.4 sketch PRESENCE frame (ws_client.c RX path). */
void bus_server_presence(bool present)
{
    if (g_presence_calls < 64) {
        g_presence_log[g_presence_calls] = present ? 1 : 0;
    }
    g_presence_calls++;
    printf("[bus] PRESENCE relay present=%d\n", present ? 1 : 0);
}

/* ---- server side (loopback socket) --------------------------------------- */

typedef struct { uint64_t at_ms; uint8_t type; int len; uint8_t data[1200]; } rec_t;
static rec_t g_srv[512];
static int g_nsrv;
static int g_srv_fd = -1;
static int g_acc_fd = -1;

static void srv_record(uint8_t type, const uint8_t *data, int len)
{
    if (g_nsrv < 256) {
        g_srv[g_nsrv].at_ms = fs_now_ms();
        g_srv[g_nsrv].type = type;
        g_srv[g_nsrv].len = len;
        if (len > 1200) len = 1200;
        memcpy(g_srv[g_nsrv].data, data, (size_t)len);
        g_srv[g_nsrv].len = len;
        g_nsrv++;
    }
}

static void srv_poll(void *unused)
{
    (void)unused;
    /* Runs from fs_pump/fs_poll_only hooks: MUST be non-blocking. A
     * blocking accept()/read() here freezes virtual time (fs_pump is
     * the only clock advancer) while the ws task sleeps a virtual
     * backoff — both sides wait forever (the original hang). */
    if (g_acc_fd < 0 && g_srv_fd >= 0) {
        int fd = accept4(g_srv_fd, NULL, NULL, SOCK_NONBLOCK);
        if (fd >= 0) g_acc_fd = fd;
    }
    if (g_acc_fd < 0) return;
    static uint8_t buf[8192]; static size_t have;
    for (;;) {
        if (have >= sizeof(buf)) break;
        ssize_t r = read(g_acc_fd, buf + have, sizeof(buf) - have);
        if (r > 0) { have += (size_t)r; continue; }
        if (r == 0) {                    /* peer closed: reset the link */
            close(g_acc_fd); g_acc_fd = -1; have = 0; return;
        }
        if (errno == EINTR) continue;
        break;                           /* EAGAIN — nothing more for now */
    }
    while (have >= 5) {
        uint32_t len = ((uint32_t)buf[1] << 24) | ((uint32_t)buf[2] << 16) |
                       ((uint32_t)buf[3] << 8) | buf[4];
        if (have < 5 + (size_t)len) break;
        srv_record(buf[0], buf + 5, (int)len);
        if (buf[0] == 0x02) {
            /* did the clock ever ORIGINATE exit_proof on the WS? The
             * payload is sealed — open it with the shared key first
             * (a raw scan of the ciphertext can never match). */
            ws_frame_t p;
            if (ws_frame_parse(buf + 5, (size_t)len, &p) == 0 &&
                memmem(p.pt, p.pt_len, WS_EV_EXIT_PROOF,
                       strlen(WS_EV_EXIT_PROOF))) {
                g_exit_proof_tx_seen++;
            }
        }
        memmove(buf, buf + 5 + len, have - 5 - len);
        have -= 5 + len;
    }
}

static void srv_listen(void)
{
    /* NONBLOCK: srv_poll runs from pump hooks and must never block */
    g_srv_fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(0x7F000001); a.sin_port = 0;
    if (bind(g_srv_fd, (struct sockaddr *)&a, sizeof(a)) != 0) { perror("bind"); exit(1); }
    listen(g_srv_fd, 1);
    socklen_t sl = sizeof(a);
    getsockname(g_srv_fd, (struct sockaddr *)&a, &sl);
    wsfake_set_port(ntohs(a.sin_port));
    printf("[srv] listening on 127.0.0.1:%d\n", ntohs(a.sin_port));
}

/* bounded non-blocking write: the accepted socket is O_NONBLOCK (it
 * must be — srv_poll drains it from pump hooks) */
static bool srv_send_chunk(const uint8_t *b, size_t n)
{
    size_t off = 0;
    uint64_t dl = now_us_real() + 50000;   /* 50 ms budget, then drop loudly */
    while (off < n) {
        ssize_t w = write(g_acc_fd, b + off, n - off);
        if (w > 0) { off += (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (now_us_real() > dl) return false;
            usleep(200);
            continue;
        }
        return false;
    }
    return true;
}

static void srv_send_record(uint8_t type, const uint8_t *data, int len)
{
    if (g_acc_fd < 0) return;
    uint8_t hdr[5] = { type, (uint8_t)((uint32_t)len >> 24), (uint8_t)((uint32_t)len >> 16),
                       (uint8_t)((uint32_t)len >> 8), (uint8_t)len };
    if (!srv_send_chunk(hdr, 5) || !srv_send_chunk(data, (size_t)len)) {
        printf("[srv] WARNING: record send stalled (type %u)\n", type);
    }
}

/* ---- record helpers ------------------------------------------------------- */

/* Open (authenticate+decrypt) a stored 0x02 record. The stored bytes are
 * sealed frames — any plaintext assertion must go through this. */
static int srv_open(int i, ws_frame_t *p)
{
    if (i < 0 || i >= g_nsrv) return -1;
    if (g_srv[i].type != 0x02 || g_srv[i].len < 5 + 12 + 16) return -1;
    if (ws_frame_parse(g_srv[i].data, (size_t)g_srv[i].len, p) != 0) return -1;
    return 0;
}

static int srv_find_pt(uint8_t ws_kind, const char *needle)
{
    ws_frame_t p;
    for (int i = 0; i < g_nsrv; i++) {
        if (g_srv[i].type != 0x02) continue;
        if (g_srv[i].len < 5 + 12 + 16) continue;
        if (g_srv[i].data[0] != ws_kind) continue;
        if (srv_open(i, &p) != 0) continue;
        if (needle && !memmem(p.pt, p.pt_len, needle, strlen(needle))) continue;
        return i;
    }
    return -1;
}

/* condition wrappers */
static bool c_have_ring1(void) { return srv_find_pt(WS_KIND_EVENT, ALM1) >= 0; }
static bool c_have_status(void)
{
    for (int i = 0; i < g_nsrv; i++)
        if (g_srv[i].type == 0x02 && g_srv[i].len > 5 && g_srv[i].data[0] == WS_KIND_STATUS)
            return true;
    return false;
}
static bool c_status_away(void)
{
    ws_frame_t p;
    for (int i = g_nsrv - 1; i >= 0; i--)
        if (g_srv[i].type == 0x02 && g_srv[i].data[0] == WS_KIND_STATUS &&
            srv_open(i, &p) == 0 && memmem(p.pt, p.pt_len, "\"away\"", 6)) return true;
    return false;
}
static bool c_status_missed9(void)
{
    ws_frame_t p;
    for (int i = g_nsrv - 1; i >= 0; i--)
        if (g_srv[i].type == 0x02 && g_srv[i].data[0] == WS_KIND_STATUS &&
            srv_open(i, &p) == 0 &&
            memmem(p.pt, p.pt_len, ALM9, strlen(ALM9))) return true;
    return false;
}
static bool c_attempts7(void) { return wsfake_connect_attempts() >= 7; }
static bool c_connected(void) { return g_acc_fd >= 0; }

/* ---- main ----------------------------------------------------------------- */

int main(void)
{
    /* Pin the C library to UTC — same rationale as p4_selftest.c /
     * stress_driver.c / ui_visual_harness.c (commit 4dccc5c): the
     * product treats localtime_r(epoch + tz_offset) as local wall time
     * and the target never sets TZ; a host glibc honoring $TZ
     * double-shifts alarm dates / occurrence windows. */
    setenv("TZ", "UTC", 1);
    tzset();
    fs_init();
    fs_poll_hook(srv_poll);
    xhkdf(K_data, "clock-v5/K_data");
    xhkdf(K_c2u, "clock-v5/K_c2u");

    printf("== (0) provisioning (AES1 + AUTH_CLOCK in fake NVS) ==\n");
    uint8_t auth[32];
    for (int i = 0; i < 32; i++) auth[i] = (uint8_t)(0xA0 + i);
    uint32_t ep = 1;
    nvs_test_put("clock", "aes1", AES1, 32);
    nvs_test_put("clock", "auth_clock", auth, 32);
    nvs_test_put("clock", "ep", &ep, 4);
    CHECK(crypto_engine_init() == 0, "crypto_engine_init");
    CHECK(crypto_engine_provisioned(), "provisioned from NVS");

    printf("\n== (a) codec roundtrips incl. AAD binding ==\n");
    {
        char pt[300];
        size_t n = ws_pt_event(pt, sizeof(pt), WS_EV_RING, ALM1, DATE1, "0123456789abcdef");
        CHECK(n > 0 && strcmp(pt,
              "{\"event\":\"ring\",\"alm\":\"alm:11111111-1111-4111-8111-111111111111\","
              "\"date\":\"2026-12-20\",\"occ\":\"0123456789abcdef\"}") == 0,
              "ws_pt_event ring JSON exact (%s)", pt);
        ws_event_pt_t ev;
        CHECK(ws_pt_parse_event(pt, &ev) == 0 && strcmp(ev.event, "ring") == 0 &&
              strcmp(ev.alm, ALM1) == 0 && strcmp(ev.date, DATE1) == 0 &&
              strcmp(ev.occ, "0123456789abcdef") == 0, "event pt parse roundtrip");
        n = ws_pt_event(pt, sizeof(pt), WS_EV_SILENCED, ALM1, NULL, "fedcba9876543210");
        CHECK(n > 0 && strstr(pt, "\"date\"") == NULL, "silenced pt carries no date (%s)", pt);
        char sp[400];
        const char *missed[2] = { ALM9, ALM3 };
        n = ws_pt_status(sp, sizeof(sp), "night", missed, 2);
        CHECK(n > 0 && strstr(sp, "\"src\":\"clock\"") && strstr(sp, "\"battery\":null") &&
              strstr(sp, "\"charging\":null") && strstr(sp, "\"state\":\"night\"") &&
              strstr(sp, ALM9) && strstr(sp, ALM3), "status pt shape (%s)", sp);
        n = ws_pt_status(sp, sizeof(sp), NULL, NULL, 0);
        CHECK(n > 0 && strstr(sp, "\"state\":null") && strstr(sp, "\"missed\":[]"),
              "status pt null/empty shape (%s)", sp);
        CHECK(strcmp(ws_state_str(CLOCK_MODE_ACTIVE), "present") == 0 &&
              strcmp(ws_state_str(CLOCK_MODE_ALARM), "present") == 0 &&
              strcmp(ws_state_str(CLOCK_MODE_DAY_IDLE), "away") == 0 &&
              strcmp(ws_state_str(CLOCK_MODE_NIGHT_SLEEP), "night") == 0 &&
              strcmp(ws_state_str(CLOCK_MODE_NIGHT_STANDBY), "night") == 0 &&
              ws_state_str(0xEE) == NULL, "power mode -> state mapping");
        CHECK(ws_frame_build(3, 1, (const uint8_t *)"x", 1, (uint8_t *)sp, sizeof(sp)) == 0,
              "unknown kind rejected by builder");

        uint8_t f[600];
        uint32_t ts = 1700000000;
        const char *payload = "{\"event\":\"ring\",\"alm\":\"x\"}";
        n = ws_frame_build(WS_KIND_EVENT, ts, (const uint8_t *)payload,
                           strlen(payload), f, sizeof(f));
        CHECK(n == 5 + 12 + strlen(payload) + 16, "frame size = hdr+nonce+pt+tag (%u)", (unsigned)n);
        ws_frame_t p;
        CHECK(ws_frame_parse(f, n, &p) == 0 && p.kind == WS_KIND_EVENT && p.ts == ts &&
              p.pt_len == strlen(payload) && strcmp((char *)p.pt, payload) == 0,
              "frame build/parse roundtrip");
        /* INDEPENDENT open: OpenSSL, K_c2u derived here, AAD "ws"||kind||ts */
        {
            uint8_t aad[7] = { 'w', 's', WS_KIND_EVENT, (uint8_t)(ts >> 24),
                               (uint8_t)(ts >> 16), (uint8_t)(ts >> 8), (uint8_t)ts };
            uint8_t out[600];
            int r = xgcm_open(out, K_c2u, f + 5, aad, 7, f + 17, n - 17);
            CHECK(r == (int)strlen(payload) && memcmp(out, payload, (size_t)r) == 0,
                  "INDEPENDENT OpenSSL open matches (K_c2u domain + AAD binding)");
        }
        /* AAD binding: flip kind / ts / ct / nonce -> auth must fail */
        f[0] = WS_KIND_STATUS;
        CHECK(ws_frame_parse(f, n, &p) != 0, "flipped kind fails auth (AAD)");
        f[0] = WS_KIND_EVENT;
        f[4] ^= 1;
        CHECK(ws_frame_parse(f, n, &p) != 0, "flipped ts fails auth (AAD)");
        f[4] ^= 1;
        f[5 + 3] ^= 1;
        CHECK(ws_frame_parse(f, n, &p) != 0, "flipped nonce fails auth");
        f[5 + 3] ^= 1;
        f[n - 1] ^= 1;
        CHECK(ws_frame_parse(f, n, &p) != 0, "flipped ct fails auth");
        /* independent seal -> device parse must open it (interop both ways) */
        {
            uint8_t g2[600];
            const char *ppt = "{\"event\":\"exit_proof\",\"alm\":\"z\"}";
            size_t m = xframe(g2, WS_KIND_EVENT, ts, ppt);
            CHECK(m > 0 && ws_frame_parse(g2, m, &p) == 0 &&
                  strcmp((char *)p.pt, ppt) == 0,
                  "INDEPENDENT seal opens via device parse");
        }
        /* occ: device derivation vs independent HMAC */
        {
            char occ[17], want[17];
            crypto_engine_occ_hex(ALM1, DATE1, occ);
            xocc_hex(want, ALM1, DATE1);
            CHECK(strcmp(occ, want) == 0 && strlen(occ) == 16,
                  "occ = hex16(HMAC-SHA256(K_c2u, \"occ:\"||alm||\":\"||date)[0:8]) (%s)", occ);
        }
        /* replay window */
        uint32_t now = 1700000100;
        CHECK(ws_replay_ok(now - 120, now) == 1 && ws_replay_ok(now + 120, now) == 1 &&
              ws_replay_ok(now - 121, now) == 0 && ws_replay_ok(now + 121, now) == 0,
              "replay window: ±120 accept, ±121 reject");

        /* session 30: §10 status plaintext parse (ui state -> PRESENCE) */
        ws_status_pt_t st;
        CHECK(ws_pt_parse_status("{\"src\":\"ui\",\"state\":\"away\",\"battery\":null}",
                                 &st) == 0 &&
              strcmp(st.src, "ui") == 0 && strcmp(st.state, "away") == 0,
              "status pt parse ui/away (battery ignored)");
        CHECK(ws_pt_parse_status("{\"src\":\"ui\",\"state\":null}", &st) == 0 &&
              strcmp(st.src, "ui") == 0 && st.state[0] == 0,
              "state:null -> empty string (no verdict)");
        CHECK(ws_pt_parse_status("{\"src\":\"ui\"}", &st) == 0 &&
              st.state[0] == 0, "absent state field -> empty string");
        CHECK(ws_pt_parse_status("{\"src\":\"clock\",\"state\":\"night\",\"missed\":[]}",
                                 &st) == 0 &&
              strcmp(st.src, "clock") == 0 && strcmp(st.state, "night") == 0,
              "clock status parses (missed array ignored)");
        CHECK(ws_pt_parse_status("{\"battery\":90,\"charging\":true}", &st) != 0,
              "no src field -> malformed");
    }

    printf("\n== (a2) new bus frames roundtrip (BUS_T_ALARM_EVENT/_EXIT_PROOF_SEALED) ==\n");
    {
        uint8_t wire[16 + 120];
        bus_event_t e;
        memset(&e, 0, sizeof(e));
        e.kind = (uint8_t)CLOCK_ALARM_RING;
        e.ts = 123;
        e.flags = BUS_EVENT_F_REQUIRE_EXIT;
        memcpy(e.alm, ALM1, strlen(ALM1));
        memcpy(e.date, DATE1, strlen(DATE1));
        size_t n = bus_frame_encode(BUS_T_ALARM_EVENT, (const uint8_t *)&e, sizeof(e), wire);
        bus_frame_t f;
        CHECK(bus_frame_parse(wire, n, &f) == (int)n && f.type == BUS_T_ALARM_EVENT &&
              f.len == sizeof(e), "alarm event bus frame roundtrip");
        bus_exit_proof_t q;
        memset(&q, 0, sizeof(q));
        memcpy(q.alm, ALM2, strlen(ALM2));
        memcpy(q.date, DATE1, strlen(DATE1));
        memcpy(q.occ, "0123456789abcdef", 16);
        n = bus_frame_encode(BUS_T_EXIT_PROOF_SEALED, (const uint8_t *)&q, sizeof(q), wire);
        CHECK(bus_frame_parse(wire, n, &f) == (int)n && f.type == BUS_T_EXIT_PROOF_SEALED &&
              f.len == sizeof(q), "sealed-proof bus frame roundtrip");
        /* session 30: the §18.4 sketch PRESENCE frame (u8 present) */
        uint8_t p1 = 1;
        n = bus_frame_encode(BUS_T_PRESENCE, &p1, 1, wire);
        CHECK(bus_frame_parse(wire, n, &f) == (int)n && f.type == BUS_T_PRESENCE &&
              f.len == 1 && f.body[0] == 1, "PRESENCE bus frame roundtrip");
    }

    printf("\n== (e1) reconnect backoff 30->600 s with jitter (no listener) ==\n");
    CHECK(ws_client_start() == 0, "ws_client_start (offline)");
    CHECK(wait_for(c_attempts7, 10000), "7 connect attempts made (virtual time)");
    for (int i = 1; i < 7; i++) {
        uint64_t gap = wsfake_attempt_ms(i) - wsfake_attempt_ms(i - 1);
        uint32_t lo = 30u << (i - 1); if (lo > 600) lo = 600;
        uint32_t hi = lo + 30;
        CHECK(gap >= (uint64_t)lo * 1000 && gap <= (uint64_t)hi * 1000,
              "backoff gap %u: %llu ms in [%u,%u] s",
              i, (unsigned long long)gap, lo, hi);
    }
    CHECK(strstr(wsfake_last_headers(), "Authorization: Bearer ") != NULL,
          "WS upgrade carries the AUTH_CLOCK bearer header");

    printf("\n== (d) emission + status over a live link ==\n");
    /* Settling runs the hooks with the virtual clock FROZEN: a full
     * fs_pump races one keepalive tick (~300 s virtual) per iteration,
     * which would push every frame's |now - ts| out of the replay
     * window before the rx path ever sees it. */
#define RX_SETTLE_MS 300
    srv_listen();
    CHECK(wait_for(c_connected, 10000), "engine connected to the test server");
    CHECK(wait_for(c_have_status, 10000), "immediate status frame after CONNECTED");
    {
        int i = srv_find_pt(WS_KIND_STATUS, NULL);
        ws_frame_t p;
        /* needle lengths are strlen(), NOT sizeof(): the literals' C
         * NUL terminators are not part of the sealed plaintext */
        CHECK(i >= 0 && srv_open(i, &p) == 0 &&
              memmem(p.pt, p.pt_len, "\"state\":null", 12) &&
              memmem(p.pt, p.pt_len, "\"battery\":null", 14) &&
              memmem(p.pt, p.pt_len, "\"charging\":null", 15) &&
              memmem(p.pt, p.pt_len, "\"missed\":[]", 11),
              "status frame shape (src/battery/charging/state/missed) [pt=%.*s]",
              i >= 0 && srv_open(i, &p) == 0 ? (int)p.pt_len : 0,
              i >= 0 && srv_open(i, &p) == 0 ? (char *)p.pt : "");
    }
    ws_client_set_presence((uint8_t)CLOCK_MODE_DAY_IDLE);
    CHECK(wait_for(c_status_away, 10000), "next status carries state=away (from TELEMETRY)");

    /* ring (require_exit) -> §10 event frame with occ sealed by the engine */
    ws_client_send_alarm_event((uint8_t)CLOCK_ALARM_RING, ALM1, DATE1, ws_time_now(), true);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);   /* drain, clock frozen */
    CHECK(wait_for(c_have_ring1, 10000), "ring event frame delivered");
    {
        int i = srv_find_pt(WS_KIND_EVENT, ALM1);
        ws_frame_t p;
        CHECK(i >= 0 && ws_frame_parse(g_srv[i].data, (size_t)g_srv[i].len, &p) == 0,
              "server can open the ring frame (keys agree)");
        ws_event_pt_t ev;
        CHECK(ws_pt_parse_event((const char *)p.pt, &ev) == 0 &&
              strcmp(ev.event, "ring") == 0 && strcmp(ev.date, DATE1) == 0,
              "ring JSON: event/alm/date present");
        char want[17];
        xocc_hex(want, ALM1, DATE1);
        CHECK(strcmp(ev.occ, want) == 0, "ring occ sealed by the engine matches");
    }

    printf("\n== (c) exit_proof acceptance vs rejection ==\n");
    char occ1[17], occ2d[17], occ3[17];
    xocc_hex(occ1, ALM1, DATE1);
    xocc_hex(occ2d, ALM2, DATE2);
    xocc_hex(occ3, ALM3, DATE1);
    char pt[300];
    uint8_t fr[600];
    size_t m;
    int sealed_before;
    /* Settling runs the hooks with the virtual clock FROZEN (RX_SETTLE_MS). */

    /* correct proof over WS -> accepted + relayed to the P4 */
    sealed_before = g_nsealed;
    snprintf(pt, sizeof(pt),
             "{\"event\":\"exit_proof\",\"alm\":\"%s\",\"date\":\"%s\",\"occ\":\"%s\"}",
             ALM1, DATE1, occ1);
    m = xframe(fr, WS_KIND_EVENT, ws_time_now(), pt);
    srv_send_record(0x02, fr, (int)m);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);
    CHECK(g_nsealed == sealed_before + 1, "valid WS exit_proof accepted (occ + outstanding)");
    CHECK(strcmp(g_sealed[g_nsealed - 1].alm, ALM1) == 0, "relay carries alm");
    CHECK(strcmp(g_sealed[g_nsealed - 1].occ, occ1) == 0, "relay carries occ");

    /* wrong date (occ binds alm+date) -> rejected */
    sealed_before = g_nsealed;
    ws_client_send_alarm_event((uint8_t)CLOCK_ALARM_RING, ALM2, DATE1, ws_time_now(), true);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);   /* drain the ring */
    snprintf(pt, sizeof(pt),
             "{\"event\":\"exit_proof\",\"alm\":\"%s\",\"date\":\"%s\",\"occ\":\"%s\"}",
             ALM2, DATE2, occ2d);
    m = xframe(fr, WS_KIND_EVENT, ws_time_now(), pt);
    srv_send_record(0x02, fr, (int)m);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);
    CHECK(g_nsealed == sealed_before, "wrong-date occ rejected (stateless binding, §10)");

    /* wrong alm: occ derived from ANOTHER alarm -> rejected */
    snprintf(pt, sizeof(pt),
             "{\"event\":\"exit_proof\",\"alm\":\"%s\",\"date\":\"%s\",\"occ\":\"%s\"}",
             ALM2, DATE1, occ1);
    m = xframe(fr, WS_KIND_EVENT, ws_time_now(), pt);
    srv_send_record(0x02, fr, (int)m);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);
    CHECK(g_nsealed == sealed_before, "wrong-alm occ rejected (occ != derivation)");

    /* no outstanding occurrence -> rejected */
    snprintf(pt, sizeof(pt),
             "{\"event\":\"exit_proof\",\"alm\":\"%s\",\"date\":\"%s\",\"occ\":\"%s\"}",
             ALM3, DATE1, occ3);
    m = xframe(fr, WS_KIND_EVENT, ws_time_now(), pt);
    srv_send_record(0x02, fr, (int)m);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);
    CHECK(g_nsealed == sealed_before, "no-outstanding proof rejected");

    /* local proof (P4 EXIT_PROOF, sealed engine-side) -> accepted */
    ws_client_send_alarm_event((uint8_t)CLOCK_ALARM_RING, ALM3, DATE1, ws_time_now(), true);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);   /* outstanding must exist first */
    ws_client_proof_local(ALM3, DATE1);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);
    CHECK(g_nsealed == sealed_before + 1, "local proof sealed + accepted engine-side");
    CHECK(g_exit_proof_tx_seen == 0, "clock NEVER originated exit_proof on the WS (§10)");

    /* silenced/snoozed shape: occ present, no date field */
    ws_client_send_alarm_event((uint8_t)CLOCK_ALARM_SILENCED, ALM1, DATE1, ws_time_now(), false);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);
    int i2 = srv_find_pt(WS_KIND_EVENT, "\"event\":\"silenced\"");
    CHECK(i2 >= 0, "silenced event frame delivered");
    if (i2 >= 0) {
        ws_frame_t p;
        CHECK(srv_open(i2, &p) == 0 &&
              strstr((char *)p.pt, "\"date\"") == NULL &&
              strstr((char *)p.pt, occ1) != NULL,
              "silenced JSON: occ only, no date (§10 table)");
    }
    ws_client_send_alarm_event((uint8_t)CLOCK_ALARM_SNOOZED, ALM1, DATE1, ws_time_now(), false);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);
    int i3 = srv_find_pt(WS_KIND_EVENT, "\"event\":\"snoozed\"");
    CHECK(i3 >= 0, "snoozed event frame delivered");
    if (i3 >= 0) {
        ws_frame_t p;
        CHECK(srv_open(i3, &p) == 0 &&
              strstr((char *)p.pt, "\"date\"") == NULL &&
              strstr((char *)p.pt, occ1) != NULL,
              "snoozed JSON: occ only, no date (§10 table)");
    }

    /* MISSED: status-only (never a §10 event) */
    ws_client_send_alarm_event((uint8_t)CLOCK_ALARM_MISSED, ALM9, DATE1, ws_time_now(), true);
    CHECK(wait_for(c_status_missed9, 10000), "missed reported in the status frame (§11)");
    {
        bool ev_missed = false;
        ws_frame_t p;
        for (int j = 0; j < g_nsrv; j++)
            if (g_srv[j].type == 0x02 && g_srv[j].data[0] == WS_KIND_EVENT &&
                srv_open(j, &p) == 0 &&
                memmem(p.pt, p.pt_len, ALM9, strlen(ALM9))) ev_missed = true;
        CHECK(!ev_missed, "MISSED never emitted as a WS event frame");
    }

    printf("\n== (b) replay window on incoming frames ==\n");
    char occ2[17];
    xocc_hex(occ2, ALM2, DATE1);   /* VALID proof for the outstanding ALM2/DATE1 */
    ws_client_send_alarm_event((uint8_t)CLOCK_ALARM_RING, ALM2, DATE1, ws_time_now(), true);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);   /* drain the ring */
    sealed_before = g_nsealed;
    snprintf(pt, sizeof(pt),
             "{\"event\":\"exit_proof\",\"alm\":\"%s\",\"date\":\"%s\",\"occ\":\"%s\"}",
             ALM2, DATE1, occ2);
    /* frozen virtual clock: |now - ts| must stay exactly what we build */
    m = xframe(fr, WS_KIND_EVENT, ws_time_now() - 121, pt);   /* stale */
    srv_send_record(0x02, fr, (int)m);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);
    CHECK(g_nsealed == sealed_before, "stale ts (now-121) rejected on authenticated ts");
    m = xframe(fr, WS_KIND_EVENT, ws_time_now() + 121, pt);   /* future */
    srv_send_record(0x02, fr, (int)m);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);
    CHECK(g_nsealed == sealed_before, "future ts (now+121) rejected");
    m = xframe(fr, WS_KIND_EVENT, ws_time_now() - 120, pt);   /* boundary */
    srv_send_record(0x02, fr, (int)m);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);
    CHECK(g_nsealed == sealed_before + 1, "boundary ts (now-120) accepted");
    CHECK(g_exit_proof_tx_seen == 0, "still no exit_proof originated by the clock");

    /* ui status frame is advisory; clock-class ring from the server is dropped */
    int presence_before = g_presence_calls;
    m = xframe(fr, WS_KIND_STATUS, ws_time_now(), "{\"src\":\"ui\",\"state\":\"present\"}");
    srv_send_record(0x02, fr, (int)m);
    snprintf(pt, sizeof(pt),
             "{\"event\":\"ring\",\"alm\":\"%s\",\"date\":\"%s\",\"occ\":\"%s\"}",
             ALM1, DATE1, occ1);
    m = xframe(fr, WS_KIND_EVENT, ws_time_now(), pt);
    srv_send_record(0x02, fr, (int)m);
    sealed_before = g_nsealed;
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);
    CHECK(g_nsealed == sealed_before, "clock-class ring ignored (§10 classes)");
    CHECK(g_exit_proof_tx_seen == 0, "still no exit_proof originated by the clock");

    printf("\n== (b2) §10 ui status state -> PRESENCE relay ==\n");
    /* "present" above already relayed: */
    CHECK(g_presence_calls == presence_before + 1 &&
          g_presence_log[g_presence_calls - 1] == 1,
          "ui status present -> PRESENCE(1) relay");
    m = xframe(fr, WS_KIND_STATUS, ws_time_now(), "{\"src\":\"ui\",\"state\":\"away\"}");
    srv_send_record(0x02, fr, (int)m);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);
    CHECK(g_presence_calls == presence_before + 2 &&
          g_presence_log[g_presence_calls - 1] == 0,
          "ui status away -> PRESENCE(0) relay");
    m = xframe(fr, WS_KIND_STATUS, ws_time_now(), "{\"src\":\"ui\",\"state\":\"night\"}");
    srv_send_record(0x02, fr, (int)m);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);
    CHECK(g_presence_calls == presence_before + 3 &&
          g_presence_log[g_presence_calls - 1] == 1,
          "ui status night -> PRESENCE(1) relay (user home, asleep)");
    /* no verdict -> no relay */
    m = xframe(fr, WS_KIND_STATUS, ws_time_now(), "{\"src\":\"ui\",\"state\":null}");
    srv_send_record(0x02, fr, (int)m);
    m = xframe(fr, WS_KIND_STATUS, ws_time_now(), "{\"src\":\"ui\"}");
    srv_send_record(0x02, fr, (int)m);
    /* unknown state value -> dropped (§17 unknown fields, but the state
     * VALUE is the payload — an unknown one carries no verdict) */
    m = xframe(fr, WS_KIND_STATUS, ws_time_now(), "{\"src\":\"ui\",\"state\":\"jogging\"}");
    srv_send_record(0x02, fr, (int)m);
    /* clock-class echo on a clock connection -> dropped (§10 classes) */
    m = xframe(fr, WS_KIND_STATUS, ws_time_now(), "{\"src\":\"clock\",\"state\":\"away\"}");
    srv_send_record(0x02, fr, (int)m);
    /* malformed (no src) -> dropped */
    m = xframe(fr, WS_KIND_STATUS, ws_time_now(), "{\"battery\":90}");
    srv_send_record(0x02, fr, (int)m);
    fs_poll_only(now_us_real() + RX_SETTLE_MS * 1000ULL);
    CHECK(g_presence_calls == presence_before + 3,
          "null/absent/unknown/clock-src/malformed states relay NOTHING");

    printf("\n== (e2) ping cadence 300s±60 + periodic status piggyback ==\n");
    {
        uint64_t t0 = fs_now_ms();
        fs_pump(now_us_real() + 5000000);   /* ~5 s real >> 40 min virtual */
        uint64_t virt = fs_now_ms() - t0;
        CHECK(virt >= 20000000, "virtual time advanced past 20000 s (%llu)",
              (unsigned long long)virt);
        int pings = 0, statuses = 0;
        uint64_t last = 0, gaps_ok = 1;
        for (int j = 0; j < g_nsrv; j++) {
            if (g_srv[j].type != 0x09) continue;
            if (last && g_srv[j].at_ms > t0) {
                uint64_t g = g_srv[j].at_ms - last;
                if (g < 240000 || g > 360000) gaps_ok = 0;
            }
            if (g_srv[j].at_ms > t0) { last = g_srv[j].at_ms; pings++; }
        }
        for (int j = 0; j < g_nsrv; j++)
            if (g_srv[j].type == 0x02 && g_srv[j].data[0] == WS_KIND_STATUS &&
                g_srv[j].at_ms > t0) statuses++;
        CHECK(pings >= 5, "pings sent on cadence (%d seen)", pings);
        CHECK(gaps_ok, "every ping gap within [240,360] s");
        CHECK(statuses >= 5, "status frames piggyback the ping cadence (%d)", statuses);
    }

    fs_stop_all();
    printf("\n%s (failures: %d)\n", g_fail ? "WS SELFTEST FAILED" : "WS SELFTEST PASSED", g_fail);
    return g_fail ? 1 : 0;
}
