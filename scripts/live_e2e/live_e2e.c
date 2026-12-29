#define _GNU_SOURCE
/*
 * live_e2e.c — LIVE end-to-end test of the C61's REAL protocol stack
 * against the deployed production Worker (protocol v5.1,
 * https://api.sh-clock.workers.dev). Wave 4, session 49 (agent I).
 *
 * What runs here is the PRODUCT code, unchanged: main/ws_frame.c +
 * main/ws_client.c + main/crypto_engine.c + main/bus_proto.c +
 * main/net_rows.c + main/net_client.c (single TU, the net_selftest
 * pattern — drives its static sync_rows), compiled against the
 * ws_selftest fake_idf core (virtual-time FreeRTOS, OpenSSL-backed
 * PSA, in-memory NVS) plus the live_e2e transport shims (REAL
 * TLS + RFC 6455 websocket, REAL HTTPS). No hardware.
 *
 * Credentials (§8.6 invite + test password) are read at RUNTIME from
 * the owner's download dir / env — nothing secret is compiled in or
 * committed. The engine's AES1/AUTH_CLOCK are derived in the harness
 * exactly like the phone does (argon2id KEK -> GCM unwrap, AAD
 * "boot") and installed through the PRODUCT entry point
 * crypto_engine_setup_install() — the same call the §8.5 setup channel
 * makes on the device.
 *
 * Scenario (each step PASS/FAIL, non-zero exit on any fail):
 *   S0  connectivity: no-auth GET /version (any HTTP answer = up; the
 *       silent 404 is the documented no-auth behavior). No route ->
 *       "SKIPPED: no route to worker", exit 0.
 *   S1  invite unlock: KEK=argon2id(pw,salt), AES1=unwrap(wrapped),
 *       HKDF subkeys; AUTH_UI must equal invite.auth_ui (proves the C
 *       derivation == the JS derivation the worker was built against).
 *   S2  engine provisioning via crypto_engine_setup_install + subkey
 *       cross-check (engine PSA HKDF vs independent OpenSSL HKDF) +
 *       product bearer builder (net_rows.c) vs the derived AUTH_CLOCK.
 *   S3  GET /config through the product net_get() path: ep==1, kdf
 *       params match the invite.
 *   S4  UI-class row write (PUT /rows/alm:live-e2e-1): harness-side
 *       GCM seal with the §6 AAD + AUTH_UI bearer (the clock's write
 *       surface is empty by design §0 — this is the phone role).
 *   S5  engine manifest walk: product sync_rows() -> GET /rows ->
 *       GET /rows/{id} -> net_rows_ingest -> crypto_engine_row_decrypt
 *       -> ROWS_BATCH onto the bus; the harness decodes the bus frame
 *       with the product bus_proto codec and the payload must match.
 *       Second sync proves the §9a R1 bandwidth skip (no re-GET).
 *   S6  WS, live: product ws_client connects (engine class, real wss,
 *       Authorization bearer); a Node UI-class counterparty
 *       (ui_side.js, the verified-good reference crypto) checks the
 *       clock->ui status+ring frames decrypt under K_c2u, then sends
 *       ui->clock status (away) + exit_proof + a stale-ts replay
 *       frame; the harness checks the engine's PRESENCE /
 *       EXIT_PROOF_SEALED bus deliveries and the §10 replay drop.
 *   S7  cleanup: UI-class DELETE + idempotent re-DELETE + engine GET
 *       must 404 (silent drop).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>

#include "fake_sched.h"
#include "esp_websocket_client.h"
#include "clock_model.h"
#include "ws_frame.h"
#include "ws_client.h"
#include "crypto_engine.h"
#include "bus_proto.h"
#include "net_client.h"

/* argon2id (system libargon2.so.1 — the dev header isn't installed in
 * this sandbox, so the exported prototype is declared locally; the
 * m_cost unit in the C API is KiB, exactly the invite's m_kib) */
extern int argon2id_hash_raw(const uint32_t t_cost, const uint32_t m_cost,
                             const uint32_t parallelism,
                             const void *pwd, size_t pwdlen,
                             const void *salt, size_t saltlen,
                             void *hash, size_t hashlen);

/* the REAL engine net client, single TU (net_selftest pattern): gives
 * this harness the static sync_rows() manifest walk */
#include "net_client.c"

/* live shims (harness extras) */
extern bool live_ws_connected(void);
extern uint64_t live_ws_tx_frames(void);
extern int live_https_request(const char *method, const char *path,
                              const char *auth_value, const char *ctype,
                              const char *body, size_t body_len,
                              char *resp, size_t cap, size_t *out_len);
extern int live_http_get_count(const char *needle);

/* ---- scenario constants --------------------------------------------------- */

/* per-run row id: the worker keeps a DELETE tombstone floor per id, so
 * a re-run with the same id would hit "PUT ver=1 -> silent rebase,
 * stays deleted" (observed live). A fresh id per run keeps every run an
 * honest first-write; the UI counterparty gets it via LIVE_E2E_ALM. */
static char ROW_ID[40];
static char ROW_PATH[64];
static const char ROW_PAYLOAD[] =
    "{\"kind\":\"once\",\"date\":\"2026-12-30\",\"hh\":7,\"mm\":30,"
    "\"label\":\"live-e2e\",\"enabled\":true,\"require_exit\":true}";
static const char OCC_DATE[] = "2026-12-29";
#define UI_LOG "/tmp/live_e2e_ui.log"

/* ---- state ----------------------------------------------------------------- */

static uint8_t g_aes1[32];       /* from the invite (the phone path) */
static uint8_t g_auth_clock[32];
static uint8_t g_k_data[32];     /* harness-side (UI-role) subkeys */
static uint8_t g_k_c2u[32];
static char g_auth_ui_hex[65];
static char g_bearer_ui[80];     /* "Bearer <hex64 AUTH_UI>" */

static int g_fail;
static int g_checks;

#define CHECK(cond, ...) do {                                            \
    g_checks++;                                                          \
    if (!(cond)) {                                                       \
        g_fail++;                                                        \
        printf("FAIL %s:%d: ", __FILE__, __LINE__);                      \
        printf(__VA_ARGS__);                                             \
        printf("\n");                                                    \
    } else {                                                             \
        printf("ok   " __VA_ARGS__);                                     \
        printf("\n");                                                    \
    }                                                                    \
} while (0)

static uint64_t real_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (uint64_t)t.tv_sec * 1000ULL + (uint64_t)t.tv_nsec / 1000000ULL;
}

/* ---- independent crypto (plain OpenSSL — never the device paths) ----------- */

static void xhkdf(uint8_t out[32], const uint8_t ikm[32], const char *info)
{
    uint8_t salt[32] = { 0 };   /* absent salt == HashLen zeros (RFC 5869) */
    EVP_PKEY_CTX *p = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, NULL);
    size_t olen = 32;
    if (!p || EVP_PKEY_derive_init(p) <= 0 ||
        EVP_PKEY_CTX_set_hkdf_md(p, EVP_sha256()) <= 0 ||
        EVP_PKEY_CTX_set1_hkdf_salt(p, salt, sizeof(salt)) <= 0 ||
        EVP_PKEY_CTX_set1_hkdf_key(p, ikm, 32) <= 0 ||
        EVP_PKEY_CTX_add1_hkdf_info(p, (const uint8_t *)info,
                                    (int)strlen(info)) <= 0 ||
        EVP_PKEY_derive(p, out, &olen) <= 0) {
        printf("FATAL: hkdf\n");
        exit(1);
    }
    EVP_PKEY_CTX_free(p);
}

static int xgcm_open(uint8_t *out, const uint8_t key[32], const uint8_t *nonce,
                     const uint8_t *aad, size_t aad_len,
                     const uint8_t *ct, size_t ct_len, size_t *out_len)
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
        if (EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_TAG, 16,
                                (void *)(ct + body)) == 1 &&
            EVP_DecryptFinal_ex(c, out + total, &n) == 1) {
            ok = 0;
            *out_len = (size_t)(total + n);
        }
    }
    EVP_CIPHER_CTX_free(c);
    return ok;
}

static size_t xgcm_seal(uint8_t *out, const uint8_t key[32], const uint8_t *nonce,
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
    EVP_EncryptUpdate(c, out, &n, pt, (int)pt_len);
    total = n;
    EVP_EncryptFinal_ex(c, out + total, &n);
    total += n;
    EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, tag);
    memcpy(out + total, tag, 16);
    EVP_CIPHER_CTX_free(c);
    return (size_t)total + 16;
}

static void hexs(const uint8_t *b, size_t n, char *out)
{
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = hx[b[i] >> 4];
        out[i * 2 + 1] = hx[b[i] & 0xF];
    }
    out[n * 2] = 0;
}

static int hexparse(const char *s, uint8_t *out, size_t cap)
{
    size_t n = strlen(s) / 2;
    if (n > cap) return -1;
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (sscanf(s + i * 2, "%2x", &v) != 1) return -1;
        out[i] = (uint8_t)v;
    }
    return (int)n;
}

static size_t b64enc(const uint8_t *in, size_t n, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                            "abcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < n) v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < n) v |= in[i + 2];
        out[o++] = t[(v >> 18) & 63];
        out[o++] = t[(v >> 12) & 63];
        out[o++] = (i + 1 < n) ? t[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < n) ? t[v & 63] : '=';
    }
    out[o] = 0;
    return o;
}

/* ---- fake bus endpoint: decode what the ENGINE put on the bus -------------- */

static struct {
    char id[80];
    uint32_t ver;
    uint8_t blob[2048];
    size_t blob_len;
    int deliveries;
} g_rows[16];
static int g_nrows;

static int g_presence_calls;
static int g_presence_log[16];
static int g_sealed_calls;
static char g_sealed_alm[16][48];
static char g_sealed_occ[16][17];
static int g_config_ver_calls;
static uint32_t g_config_ver_log[4];

/* decode ONE bus frame from the wire with the PRODUCT codec and record
 * its meaning — this is exactly what the P4's bus_client.c does */
static void bus_rx(const uint8_t *wire, size_t len)
{
    bus_frame_t f;
    if (bus_frame_parse(wire, len, &f) <= 0) {
        printf("note: bus frame parse failed (%u bytes)\n", (unsigned)len);
        return;
    }
    if (f.type == BUS_T_ROWS_BATCH && f.len >= 2 + 8) {
        uint16_t count = (uint16_t)(f.body[0] | (f.body[1] << 8));
        if (count != 1 || (f.body[1] << 8 | f.body[0]) == BUS_ROWS_CHUNK_FLAG) {
            return;   /* chunked rows: not produced by this scenario */
        }
        bus_row_hdr_t h;
        memcpy(&h, f.body + 2, sizeof(h));
        if (h.id_len == 0 || h.id_len > 64 ||
            2 + sizeof(h) + h.id_len + h.blob_len > f.len) {
            return;
        }
        char id[65];
        memcpy(id, f.body + 2 + sizeof(h), h.id_len);
        id[h.id_len] = 0;
        for (int i = 0; i < g_nrows; i++) {
            if (strcmp(g_rows[i].id, id) == 0) {
                g_rows[i].deliveries++;
                return;   /* re-emission of a known row */
            }
        }
        if (g_nrows < 16) {
            snprintf(g_rows[g_nrows].id, sizeof(g_rows[0].id), "%s", id);
            g_rows[g_nrows].ver = h.ver;
            g_rows[g_nrows].blob_len =
                h.blob_len < sizeof(g_rows[0].blob) ? h.blob_len
                                                    : sizeof(g_rows[0].blob);
            memcpy(g_rows[g_nrows].blob, f.body + 2 + sizeof(h) + h.id_len,
                   g_rows[g_nrows].blob_len);
            g_rows[g_nrows].deliveries = 1;
            g_nrows++;
        }
    } else if (f.type == BUS_T_PRESENCE && f.len == 1) {
        if (g_presence_calls < 16) {
            g_presence_log[g_presence_calls] = f.body[0] ? 1 : 0;
        }
        g_presence_calls++;
    } else if (f.type == BUS_T_EXIT_PROOF_SEALED && f.len >= sizeof(bus_exit_proof_t)) {
        bus_exit_proof_t p;
        memcpy(&p, f.body, sizeof(p));
        if (g_sealed_calls < 16) {
            snprintf(g_sealed_alm[g_sealed_calls], 48, "%.*s", 47, p.alm);
            snprintf(g_sealed_occ[g_sealed_calls], 17, "%.*s", 16, p.occ);
        }
        g_sealed_calls++;
    } else if (f.type == BUS_T_CONFIG_VER && f.len == 4) {
        uint32_t ep = ((uint32_t)f.body[0] << 24) | ((uint32_t)f.body[1] << 16) |
                      ((uint32_t)f.body[2] << 8) | f.body[3];
        if (g_config_ver_calls < 4) {
            g_config_ver_log[g_config_ver_calls] = ep;
        }
        g_config_ver_calls++;
    }
}

static void bus_tx(uint8_t type, const uint8_t *body, uint16_t len)
{
    /* the real bus_server.c frames + drives the UART; the harness loops
     * the frame straight back through the PRODUCT parser */
    uint8_t wire[BUS_FRAME_OVERHEAD + BUS_BODY_MAX];
    size_t n = bus_frame_encode(type, body, len, wire);
    bus_rx(wire, n);
}

void bus_server_rows_batch(const uint8_t *body, uint16_t len)
{
    bus_tx(BUS_T_ROWS_BATCH, body, len);
}

void bus_server_config_ver(uint32_t ep)
{
    uint8_t b[4] = { (uint8_t)(ep >> 24), (uint8_t)(ep >> 16),
                     (uint8_t)(ep >> 8), (uint8_t)ep };
    bus_tx(BUS_T_CONFIG_VER, b, 4);
}

void bus_server_net_state(bool up, int8_t rssi)
{
    (void)up; (void)rssi;   /* engine link-state heartbeat: not asserted */
}

void bus_server_presence(bool present)
{
    uint8_t b = present ? 1 : 0;
    bus_tx(BUS_T_PRESENCE, &b, 1);
}

void bus_server_exit_proof_sealed(const char *alm, const char *date, const char *occ)
{
    bus_exit_proof_t p;
    memset(&p, 0, sizeof(p));
    snprintf(p.alm, sizeof(p.alm), "%s", alm);
    snprintf(p.date, sizeof(p.date), "%s", date);
    snprintf(p.occ, sizeof(p.occ), "%s", occ);
    bus_tx(BUS_T_EXIT_PROOF_SEALED, (const uint8_t *)&p, sizeof(p));
}

/* ---- invite parsing (fixed shape, strict field extraction) ----------------- */

static char *g_invite;

static const char *invite_str(const char *key)
{
    static char buf[256];
    char needle[32];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *k = strstr(g_invite, needle);
    if (!k) return NULL;
    const char *q = strchr(k + strlen(needle), '"');
    if (!q) return NULL;
    q++;
    const char *e = strchr(q, '"');
    if (!e || (size_t)(e - q) >= sizeof(buf)) return NULL;
    memcpy(buf, q, (size_t)(e - q));
    buf[e - q] = 0;
    return buf;
}

static bool invite_u32(const char *key, uint32_t *out)
{
    char needle[32];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *k = strstr(g_invite, needle);
    if (!k) return false;
    char *p = strchr(k + strlen(needle), ':');
    if (!p) return false;
    long v = strtol(p + 1, NULL, 10);
    if (v < 0 || v > 0xFFFFFFFFL) return false;
    *out = (uint32_t)v;
    return true;
}

/* UI-side node log helpers */
static bool ui_log_has(const char *needle)
{
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "grep -Fq '%s' %s 2>/dev/null", needle, UI_LOG);
    return system(cmd) == 0;
}

static bool ui_log_field(const char *needle, char *out, size_t cap)
{
    char cmd[512];
    snprintf(cmd, sizeof(cmd),
             "grep -F '%s' %s 2>/dev/null | head -1 | awk '{print $NF}'", needle, UI_LOG);
    FILE *f = popen(cmd, "r");
    if (!f) return false;
    bool ok = fgets(out, (int)cap, f) != NULL;
    pclose(f);
    if (ok) {
        out[strcspn(out, "\n")] = 0;
    }
    return ok;
}

static void wait_ms_pumping(uint64_t ms)
{
    uint64_t dl = real_ms() + ms;
    while (real_ms() < dl) {
        fs_poll_only((real_ms() + 25 > dl ? dl : real_ms() + 25) * 1000ULL);
    }
}

/* ---- main ------------------------------------------------------------------- */

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    snprintf(ROW_ID, sizeof(ROW_ID), "alm:live-e2e-%06u",
             (unsigned)(time(NULL) % 1000000u));
    snprintf(ROW_PATH, sizeof(ROW_PATH), "/rows/%s", ROW_ID);
    printf("== C61 LIVE E2E vs https://api.sh-clock.workers.dev (proto v5.1) ==\n");
    printf("== row under test: %s ==\n\n", ROW_ID);

    /* -------- S0: connectivity (no auth: the silent drop path) -------- */
    char resp[512];
    size_t rl = 0;
    int st = live_https_request("GET", "/version", NULL, NULL, NULL, 0,
                                resp, sizeof(resp) - 1, &rl);
    if (st < 0) {
        printf("SKIPPED: no route to worker (transport failure on /version)\n");
        return 0;
    }
    resp[rl] = 0;
    printf("S0 connectivity: GET /version (no auth) -> HTTP %d %s\n",
           st, st == 404 ? "(silent 404 — the documented no-auth behavior)"
                         : resp);
    CHECK(st == 200 || st == 404 || st == 401,
          "S0 worker reachable over real TLS (status %d)", st);

    /* -------- S1: invite unlock (the phone path, in C) -------- */
    const char *invite_path = getenv("LIVE_E2E_INVITE");
    if (!invite_path || !invite_path[0]) {
        printf("FAIL S1: LIVE_E2E_INVITE not set (run.sh provides it)\n");
        return 1;
    }
    const char *password = getenv("LIVE_E2E_PASSWORD");
    if (!password || strlen(password) < 40) {
        printf("FAIL S1: LIVE_E2E_PASSWORD missing or < 40 chars\n");
        return 1;
    }
    FILE *f = fopen(invite_path, "rb");
    if (!f) {
        printf("FAIL S1: cannot open invite %s\n", invite_path);
        return 1;
    }
    static char ibuf[4096];
    size_t il = fread(ibuf, 1, sizeof(ibuf) - 1, f);
    fclose(f);
    ibuf[il] = 0;
    g_invite = ibuf;

    /* invite_str() returns one static buffer — copy each field out
     * before the next call or they alias each other */
    char salt_hex[128] = "", wrapped_b64[256] = "", auth_ui_hex[128] = "";
    const char *f1 = invite_str("salt");
    if (f1) snprintf(salt_hex, sizeof(salt_hex), "%s", f1);
    const char *f2 = invite_str("wrapped");
    if (f2) snprintf(wrapped_b64, sizeof(wrapped_b64), "%s", f2);
    const char *f3 = invite_str("auth_ui");
    if (f3) snprintf(auth_ui_hex, sizeof(auth_ui_hex), "%s", f3);
    uint32_t m_kib = 0, t_cost = 0, par = 0, ep_invite = 0;
    bool have_kdf = invite_u32("m_kib", &m_kib) && invite_u32("t", &t_cost) &&
                    invite_u32("p", &par) && invite_u32("ep", &ep_invite);
    CHECK(salt_hex[0] && wrapped_b64[0] && auth_ui_hex[0] && have_kdf &&
          strstr(g_invite, "argon2id"),
          "S1 invite parsed (v1, ep=%u, argon2id m=%u t=%u p=%u)",
          ep_invite, m_kib, t_cost, par);
    if (g_fail) {
        return 1;
    }

    uint8_t salt[16];
    CHECK(hexparse(salt_hex, salt, sizeof(salt)) == 16, "S1 salt is 16 bytes");

    /* KEK = argon2id(password, salt, m_kib, t, p) — REAL argon2 (the
     * system library), not a stub: same KDF the worker's config names */
    uint8_t kek[32];
    int arc = argon2id_hash_raw(t_cost, m_kib, par, password, strlen(password),
                                salt, 16, kek, 32);
    CHECK(arc == 0, "S1 KEK derived (argon2id m=%u KiB t=%u p=%u, rc=%d)",
          m_kib, t_cost, par, arc);
    if (g_fail) {
        return 1;
    }

    /* AES1 = GCM-open(KEK, wrapped[12 nonce || 32 ct || 16 tag], "boot") */
    uint8_t wrapped[60];
    {
        /* b64 decode (the harness decoder — strict standard alphabet) */
        size_t wl = 0;
        uint32_t acc = 0;
        int bits = 0;
        for (const char *p = wrapped_b64; *p && *p != '='; p++) {
            const char *pos = strchr(
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/", *p);
            if (!pos) break;
            acc = (acc << 6) | (uint32_t)(pos -
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/");
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                if (wl < sizeof(wrapped)) wrapped[wl++] = (uint8_t)(acc >> bits);
            }
        }
        CHECK(wl == 60, "S1 wrapped blob decodes to 60 bytes (got %u)",
              (unsigned)wl);
    }
    uint8_t aad_boot[4] = { 'b', 'o', 'o', 't' };
    size_t al = 0;
    CHECK(xgcm_open(g_aes1, kek, wrapped, aad_boot, 4, wrapped + 12, 48,
                    &al) == 0 && al == 32,
          "S1 AES1 unwrapped (argon2id KEK + GCM, AAD \"boot\")");
    if (g_fail) {
        return 1;
    }

    /* subkeys (phone ledger): AUTH_UI must match the invite — this is
     * the C-vs-JS derivation cross-check the whole test rests on */
    uint8_t auth_ui[32];
    xhkdf(auth_ui, g_aes1, "clock-v5/AUTH_UI");
    hexs(auth_ui, 32, g_auth_ui_hex);
    CHECK(strcmp(g_auth_ui_hex, auth_ui_hex) == 0 &&
          strlen(auth_ui_hex) == 64,
          "S1 HKDF(AES1,\"clock-v5/AUTH_UI\") == invite.auth_ui "
          "(C derivation matches the JS-deployed one)");
    xhkdf(g_k_data, g_aes1, "clock-v5/K_data");
    xhkdf(g_k_c2u, g_aes1, "clock-v5/K_c2u");
    xhkdf(g_auth_clock, g_aes1, "clock-v5/AUTH_CLOCK");
    snprintf(g_bearer_ui, sizeof(g_bearer_ui), "Bearer %s", g_auth_ui_hex);

    /* -------- S2: engine provisioning through the PRODUCT entry point --- */
    fs_init();
    fs_rand_seed((uint32_t)time(NULL) * 2654435761u + (uint32_t)getpid());
    CHECK(crypto_engine_init() == ESP_OK, "S2 crypto_engine_init");
    CHECK(crypto_engine_setup_install(g_aes1, g_auth_clock) == ESP_OK,
          "S2 AES1 + AUTH_CLOCK installed (crypto_engine_setup_install — "
          "the §8.5 setup-channel entry point)");

    /* engine subkeys vs the independent OpenSSL derivation: seal a
     * frame with the ENGINE (PSA shim) and open it with plain OpenSSL */
    {
        uint8_t frame[5 + 12 + 64 + 16];
        size_t fl = 0;
        const char probe[] = "subkey-probe";
        uint32_t now = (uint32_t)time(NULL);
        CHECK(crypto_engine_ws_encrypt(WS_KIND_STATUS, now,
                                       (const uint8_t *)probe, strlen(probe),
                                       frame, sizeof(frame), &fl) == ESP_OK &&
              fl > 5 + 12 + 16,
              "S2 engine seals a §10 frame (PSA/openssl shim HKDF+GCM)");
        uint8_t pt[64];
        size_t pl = 0;
        uint8_t aad[7] = { 'w', 's', WS_KIND_STATUS,
                           (uint8_t)(now >> 24), (uint8_t)(now >> 16),
                           (uint8_t)(now >> 8), (uint8_t)now };
        /* crypto_engine_ws_encrypt output = nonce(12) || ct || tag
         * (the kind/ts header is ws_frame_build's job, not this call) */
        CHECK(xgcm_open(pt, g_k_c2u, frame, aad, 7, frame + 12, fl - 12,
                        &pl) == 0 && pl == strlen(probe) &&
              memcmp(pt, probe, pl) == 0,
              "S2 engine K_c2u == independent HKDF derivation");
    }

    /* the product bearer builder (net_rows.c) reads NVS — must echo the
     * derived AUTH_CLOCK */
    {
        char hdr[128];
        crypto_engine_auth_header(hdr, sizeof(hdr));
        char want[80];
        char hex[65];
        hexs(g_auth_clock, 32, hex);
        snprintf(want, sizeof(want), "Bearer %s", hex);
        CHECK(strcmp(hdr, want) == 0,
              "S2 product crypto_engine_auth_header == hex(AUTH_CLOCK)");
    }

    /* -------- S3: GET /config through the product engine path -------- */
    {
        static char cfg[2048];
        size_t clen = 0;
        CHECK(net_get("/config", cfg, sizeof(cfg) - 1, &clen) == ESP_OK,
              "S3 engine net_get(\"/config\") over real TLS (AUTH_CLOCK "
              "bearer, product HTTP path)");
        if (clen) {
            cfg[clen] = 0;
            /* the product ingest: strict ep validation + CONFIG_VER bus frame */
            net_config_ingest(cfg, clen);
            CHECK(crypto_engine_epoch() == ep_invite,
                  "S3 product net_config_ingest: engine ep == %u", ep_invite);
            CHECK(g_config_ver_calls == 1 && g_config_ver_log[0] == ep_invite,
                  "S3 CONFIG_VER delivered on the bus (bus_proto decoded)");
            char needle[64];
            snprintf(needle, sizeof(needle), "\"m_kib\":%u", m_kib);
            CHECK(strstr(cfg, needle) != NULL &&
                  strstr(cfg, "\"argon2id\"") != NULL,
                  "S3 /config kdf params match the invite (argon2id m_kib=%u)",
                  m_kib);
            snprintf(needle, sizeof(needle), "\"ep\":%u", ep_invite);
            CHECK(strstr(cfg, needle) != NULL, "S3 /config ep field == %u",
                  ep_invite);
            CHECK(strstr(cfg, salt_hex) != NULL,
                  "S3 /config salt matches the invite salt");
        }
    }

    /* -------- S4: UI-class row write (harness plays the phone) -------- */
    {
        uint8_t nonce[12];
        RAND_bytes(nonce, sizeof(nonce));
        /* §6 AAD = u8(len(id)) || id || u32be(ver) || u32be(ep) */
        uint8_t aad[1 + 64 + 8];
        size_t idn = strlen(ROW_ID);
        aad[0] = (uint8_t)idn;
        memcpy(aad + 1, ROW_ID, idn);
        aad[1 + idn] = 0; aad[2 + idn] = 0; aad[3 + idn] = 0; aad[4 + idn] = 1;
        aad[5 + idn] = 0; aad[6 + idn] = 0; aad[7 + idn] = 0; aad[8 + idn] = (uint8_t)ep_invite;
        uint8_t ct[256];
        size_t ctl = xgcm_seal(ct, g_k_data, nonce, aad, 1 + idn + 8,
                               (const uint8_t *)ROW_PAYLOAD, strlen(ROW_PAYLOAD));
        char nb64[32], cb64[512];
        b64enc(nonce, 12, nb64);
        b64enc(ct, ctl, cb64);
        char body[1024];
        snprintf(body, sizeof(body),
                 "{\"ver\":1,\"ep\":%u,\"nonce\":\"%s\",\"ct\":\"%s\"}",
                 ep_invite, nb64, cb64);
        int pst = live_https_request("PUT", ROW_PATH, g_bearer_ui,
                                     "application/json", body, strlen(body),
                                     resp, sizeof(resp) - 1, &rl);
        resp[rl] = 0;
        CHECK(pst == 200, "S4 UI-class PUT %s -> HTTP %d %s",
              ROW_ID, pst, pst == 200 ? resp : "");
        CHECK(pst == 200 && strstr(resp, "\"ver\":1") &&
              !strstr(resp, "\"deleted\":true"),
              "S4 server accepted the row at ver 1 (live, not a tombstone "
              "rebase)");
    }

    /* -------- S5: engine manifest walk + decrypt (product) -------- */
    {
        net_rows_cache_reset();
        (void)live_http_get_count(ROW_PATH);
        size_t fetched = sync_rows();
        CHECK(fetched >= 1, "S5 product sync_rows() dispatched %u GET(s) "
              "(empty manifest = the row never landed)", (unsigned)fetched);
        int hit = -1;
        for (int i = 0; i < g_nrows; i++) {
            if (strcmp(g_rows[i].id, ROW_ID) == 0) hit = i;
        }
        CHECK(hit >= 0, "S5 row %s landed on the bus (ROWS_BATCH)", ROW_ID);
        if (hit >= 0) {
            CHECK(g_rows[hit].ver == 1, "S5 delivered ver == 1 (envelope AAD authority)");
            CHECK(g_rows[hit].blob_len == strlen(ROW_PAYLOAD) &&
                  memcmp(g_rows[hit].blob, ROW_PAYLOAD, g_rows[hit].blob_len) == 0,
                  "S5 decrypted payload MATCHES (crypto_engine_row_decrypt "
                  "over the live envelope)");
        }
        /* §9a R1: an unchanged manifest ver is re-EMITTED from the cache
         * with no new GET for THIS row (other rows' GETs don't matter) */
        int before = live_http_get_count(ROW_PATH);
        int deliveries_before = hit >= 0 ? g_rows[hit].deliveries : 0;
        (void)sync_rows();
        int after = live_http_get_count(ROW_PATH);
        CHECK(after == before &&
              (hit < 0 || g_rows[hit].deliveries == deliveries_before + 1),
              "S5 second sync: §9a R1 bandwidth skip (no re-GET of %s, row "
              "re-emitted from the delivered-row cache)", ROW_ID);
    }

    /* -------- S6: WS, live -------- */
    {
        unlink(UI_LOG);
        char cmd[768];
        const char *script = getenv("LIVE_E2E_UI_JS");
        if (!script || !script[0]) {
            script = "ui_side.js";   /* run.sh cds into the harness dir */
        }
        snprintf(cmd, sizeof(cmd),
                 "LIVE_E2E_ALM=%s node %s > %s 2>&1 &", ROW_ID, script, UI_LOG);
        CHECK(system(cmd) == 0, "S6 UI counterparty (node) launched");
        /* wait for its socket before the engine connects */
        uint64_t dl_ui = real_ms() + 10000;
        while (real_ms() < dl_ui && !ui_log_has("ui_open")) {
            usleep(50000);
        }
        CHECK(ui_log_has("ui_open"),
              "S6 UI socket up (wss sub-protocol auth, AUTH_UI class)");

        CHECK(ws_client_start() == ESP_OK, "S6 product ws_client started");
        uint64_t dl_conn = real_ms() + 15000;
        while (real_ms() < dl_conn && !live_ws_connected()) {
            usleep(50000);
        }
        CHECK(live_ws_connected(),
              "S6 ENGINE connected: real TLS + RFC 6455 upgrade, "
              "Authorization: Bearer AUTH_CLOCK accepted (§4)");

        /* fast-forward the ws task's initial virtual 30 s backoff: ONE
         * bounded pump; from then on only fs_poll_only (frozen virtual
         * time — a full pump would race through the 300 s keepalive
         * cadence and spam status frames at pump rate) */
        uint64_t dl_tx = real_ms() + 5000;
        while (real_ms() < dl_tx && live_ws_tx_frames() == 0) {
            fs_pump((real_ms() + 2) * 1000ULL);
        }
        CHECK(live_ws_tx_frames() >= 1,
              "S6 engine sent its post-connect §10 status frame (clock->ui)");
        wait_ms_pumping(1500);   /* let the DO relay it to the UI socket */

        /* ring: require_exit -> outstanding occurrence + ring frame */
        uint32_t now = (uint32_t)time(NULL);
        ws_client_send_alarm_event(CLOCK_ALARM_RING, ROW_ID, OCC_DATE,
                                   now, true);
        wait_ms_pumping(2500);

        char occ[17];
        crypto_engine_occ_hex(ROW_ID, OCC_DATE, occ);   /* product derivation */

        /* the ui side evidence */
        char ui_occ[32] = "";
        ui_log_field("ring_frame", ui_occ, sizeof(ui_occ));
        CHECK(ui_log_has("status_frame clock"),
              "S6 UI socket received + decrypted the engine status frame "
              "(K_c2u, independent JS crypto)");
        CHECK(ui_log_has("ring_frame"), "S6 UI socket received the ring event");
        CHECK(ui_occ[0] && strcmp(ui_occ, occ) == 0,
              "S6 ring occ: engine HMAC == JS deriveOcc == %s", occ);

        /* ui->clock: status(away) -> PRESENCE(0); exit_proof -> sealed */
        wait_ms_pumping(3000);
        CHECK(ui_log_has("sent_away"), "S6 UI sent status {src:ui,state:away}");
        CHECK(g_presence_calls == 1 && g_presence_log[0] == 0,
              "S6 engine relayed PRESENCE(0) onto the bus (bus_proto decoded)");
        CHECK(ui_log_has("sent_proof"), "S6 UI sent exit_proof");
        CHECK(g_sealed_calls == 1 &&
              strcmp(g_sealed_alm[0], ROW_ID) == 0 &&
              strcmp(g_sealed_occ[0], occ) == 0,
              "S6 engine validated the exit_proof (occ + outstanding) and "
              "delivered EXIT_PROOF_SEALED");

        /* replay: a stale-ts frame must NOT move the engine */
        wait_ms_pumping(2500);
        CHECK(ui_log_has("sent_stale"), "S6 UI sent a stale-ts frame (now-400s)");
        CHECK(g_presence_calls == 1 && g_sealed_calls == 1,
              "S6 stale frame rejected: no further PRESENCE/proof (§10 "
              "replay window; the DO window drops it first, the engine's "
              "own §10 window agrees)");

        /* the ENGINE's own §10 window, proven directly with the product
         * codec (independent of the DO's relay policy) */
        {
            uint8_t fr[128];
            size_t fl = ws_frame_build(WS_KIND_STATUS, now - 400,
                                       (const uint8_t *)"{\"src\":\"ui\"}", 12,
                                       fr, sizeof(fr));
            ws_frame_t pf;
            CHECK(fl > 0 && ws_frame_parse(fr, fl, &pf) == 0 &&
                  ws_replay_ok(pf.ts, now) == 0,
                  "S6 product ws_replay_ok: stale (now-400s) frame fails the "
                  "engine window");
            fl = ws_frame_build(WS_KIND_STATUS, now,
                                (const uint8_t *)"{\"src\":\"ui\"}", 12,
                                fr, sizeof(fr));
            CHECK(fl > 0 && ws_frame_parse(fr, fl, &pf) == 0 &&
                  ws_replay_ok(pf.ts, now) == 1,
                  "S6 product ws_replay_ok: fresh frame passes");
        }

        /* wait for the ui counterparty to finish writing its log */
        uint64_t dl_done = real_ms() + 15000;
        while (real_ms() < dl_done && !ui_log_has("done")) {
            usleep(100000);
        }
        CHECK(ui_log_has("done"), "S6 UI counterparty finished");
    }

    /* -------- S7: cleanup (UI class) -------- */
    {
        char path[96];
        snprintf(path, sizeof(path), "/rows/%s?ver=1", ROW_ID);
        int dst = live_https_request("DELETE", path, g_bearer_ui, NULL, NULL,
                                     0, resp, sizeof(resp) - 1, &rl);
        CHECK(dst == 200, "S7 UI-class DELETE -> HTTP %d", dst);
        int dst2 = live_https_request("DELETE", path, g_bearer_ui, NULL, NULL,
                                      0, resp, sizeof(resp) - 1, &rl);
        CHECK(dst2 == 200, "S7 idempotent re-DELETE -> HTTP %d", dst2);
        const char *gpath = ROW_PATH;
        static char rbuf[512];
        size_t gl = 0;
        esp_err_t g = net_get(gpath, rbuf, sizeof(rbuf) - 1, &gl);
        CHECK(g != ESP_OK,
              "S7 engine GET after delete: silent drop (non-200), row gone");
    }

    {
        extern esp_websocket_client_handle_t wsfake_current(void);
        esp_websocket_client_stop(wsfake_current());
    }
    fs_stop_all();
    usleep(300000);   /* let the parked ws task settle before exit */

    printf("\n== LIVE E2E: %d check(s), %d failure(s) ==\n", g_checks, g_fail);
    if (g_fail == 0) {
        printf("LIVE E2E PASSED (C61 protocol stack <-> production worker, "
               "proto v5.1)\n");
        return 0;
    }
    printf("LIVE E2E FAILED\n");
    return 1;
}
