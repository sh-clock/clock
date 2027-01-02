/*
 * net_selftest.c — host proof for the v5.7 net/row ingest chain
 * (session-24 fixes S2/S3 + the §12/§13 calendar/todo ingest).
 *
 * What runs here is the REAL firmware code, both personalities:
 *   engine side : net_client.c (manifest walk + sync_rows — included
 *                 single-TU so its statics are drivable), net_rows.c
 *                 (envelope ingest + plain/chunked ROWS_BATCH send),
 *                 crypto_engine.c (real HKDF/AES-GCM via the psa shim
 *                 over OpenSSL), bus_proto.c (real framing)
 *   app side    : row_json.c (rows_batch_apply + reassembly + cal/todo
 *                 parsers), clock_app.c (the real row caches)
 * The HTTP layer is a scripted in-process server (fake_idf/
 * esp_http_client.c) that counts GETs per path — the "fetched exactly
 * once" oracle. The bus "wire" is a byte buffer the recorder fills
 * with REAL bus_frame_encode output and the test feeds back through
 * REAL bus_frame_parse + rows_batch_apply — the same bytes a UART
 * would carry.
 *
 * Independent crypto: the test derives K_data with OpenSSL's own HKDF
 * and seals every row with OpenSSL AES-256-GCM (the psa shim maps the
 * firmware's PSA calls onto OpenSSL too, but through different code
 * paths than this test's direct EVP use — a cross-check, not a
 * mirror).
 *
 * Covered (see the check() names):
 *   T1  99-row §7 working-set manifest walk: every row fetched EXACTLY
 *       once (infinite-loop regression: the pre-24b walk re-fetched
 *       row 2 forever), all envelopes requested, sync_rows returns 99.
 *   T2  caches after the sync: 12 alarms / 23 buckets / 64 todos, the
 *       16-event buckets intact field-for-field.
 *   T3  idempotent re-sync: counts unchanged, replace-by-id (no dups).
 *   T4  truncated manifest (clipped at 4095 — the OLD buffer size):
 *       ZERO rows fetched (a prefix is never ingested).
 *   T5  oversized manifest (> 16 KiB): ZERO rows fetched.
 *   T6  boundary: a COMPLETE manifest exactly at the 16382-byte read
 *       cap is fully ingested (no off-by-one rejection).
 *   T7  field-order robustness: manifest rows with reordered keys and
 *       whitespace still walk correctly (no cross-row bleed).
 *   T8  manifest lies / envelope authority: ver/ep come from the
 *       ENVELOPE, not the manifest (§9) — a manifest claiming wrong
 *       ver/ep does not break decryption; a ct sealed under a
 *       different id/ver/ep tag-fails and is dropped (AAD binding).
 *   T9  chunked transport: the ~2.4 KB 16-event bucket crosses the bus
 *       as 3 ROWS_BATCH chunk frames + plain frames for every small
 *       row (efficiency law), reassembles bit-exactly, applies once.
 *   T10 missing chunk: a drained gap drops the row (no splice, no
 *       cache poison); a fresh full burst recovers.
 *   T11 replayed chunk 0 mid-row restarts cleanly and still completes.
 *   T12 forged chunk admission: blob_len <= plain cap, blob_len >
 *       reassembly cap, id_len 0/oversize, chunk past blob_len — all
 *       refused (ASan proves the no-copy-before-admission rule).
 *   T13 malformed rows: truncated JSON, unknown fields (incl. braces
 *       inside strings), bad event prefix, bad event date, uppercase/
 *       illegal manifest id, tampered ct, oversized ct, envelope
 *       id/ct mismatch — each dropped WITHOUT poisoning the cache
 *       (the previous good version survives).
 *   T14 todo parse matrix: done_at null vs u32, pri default, missing
 *       text rejected, unknown fields ignored; 65th distinct todo
 *       refused (cap 64); 24th bucket refused (cap 23).
 *   T15 alarm re-sync preserves last_fired (runtime state survives a
 *       row refresh).
 *   T16 §7 live-set: a row DELETEd server-side (absent from a complete
 *       manifest) is removed from the cache and stops rendering; a
 *       new-day bucket in the same session replaces it (rotation).
 *   T17 §12 window slide WITHOUT the session marker (direct merge):
 *       >23 distinct bucket-days -> oldest evicted, new accepted,
 *       out-of-window old dates refused, today+7 still renders.
 *   T18 §13 roll-off eviction at cap: the done todo with the smallest
 *       done_at is evicted for a new id; all-open cache still refuses.
 *   T19 §5 number forward-compat: unknown fields with 1.5 / 2e3 /
 *       -1.5E-3 / nested arrays of floats ingest fine; malformed
 *       number tokens and float values in KNOWN fields still drop.
 *   T20 done_at full u32: 4294967295 and 2000000001 round-trip exact;
 *       4294967296 and negatives rejected.
 *   T21 net_task cadence (virtual clock): association -> sync -> 300 s
 *       -> sync AGAIN on the same association (the bit is no longer
 *       cleared by the wait); SNTP runs on the first online pass and
 *       re-runs only after 7 virtual days; disconnect clears the bit
 *       and the loop falls back to the 60 s down heartbeat.
 *   T22 §10 replay predicate (wrap-safe): in-window future/old ts
 *       pass, out-of-window both ways fail — the exact rule the
 *       ws_send_event stale-drop now uses (audit P2-3); a real sealed
 *       frame with a future in-window ts round-trips through the
 *       actual crypto pipeline.
 *   T23 §6 64-char ids (F6, was the audit P2-2 pending deviation): the
 *       whole chain (manifest walk -> envelope -> bus -> P4 apply) now
 *       accepts §6-legal 64-char ids; ids longer than a namespace's own
 *       format (§11 "alm:{uuid4}" = 40, §13 "todo:{uuid4}" = 41) are
 *       dropped at the namespace gate with a log — never truncated.
 *   T24 §9a R1 ver floor (F1): a stale envelope replay (ver <= cached)
 *       is dropped, re-fetched once, and the cache keeps the newer row;
 *       the P4-side floor rejects a stale bus row directly.
 *   T25 §9a R2 alarm delete propagation (F3): a phone-evicted alarm
 *       stays cached through the session that observed the deletion
 *       (L4: no transient gap) and is swept at the NEXT session marker.
 *   T26 §9a R1 manifest rollback: a manifest ver below the delivered
 *       ver is fetched once; the floor keeps the newer cache.
 *   T27 delivered-row cache churn (wave-7 P2): a row that grows 24
 *       versions straight against a filled working set compacts the
 *       pool's dead bytes instead of wrapping it — zero wholesale
 *       resets, the static set survives, the grown row's ver floor
 *       holds (wrap/compact counters asserted as deltas).
 *   T31 boot pre-seed (S52 audit test-gap, from branch s52-test-gaps):
 *       after a modeled P4 reboot (statics zeroed, NVS intact) the
 *       restore pre-seeds the seen-set so the FIRST post-boot marker
 *       sweeps nothing; the two-miss rule still sweeps on subsequent
 *       empty sessions and the sweep persists across a second reboot.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <pthread.h>

#include <openssl/evp.h>
#include <openssl/kdf.h>

#include "bus_proto.h"
#include "crypto_engine.h"
#include "clock_app.h"
#include "row_json.h"
#include "ws_frame.h"
#include "fake_idf/esp_http_client.h"
#include "fake_idf/fake_time.h"

/* the REAL engine net client, single-TU (drives its static sync_rows) */
#include "net_client.c"

static int s_checks, s_fails;
static void check(int ok, const char *name)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    fflush(stdout);
    s_checks++;
    if (!ok) {
        s_fails++;
    }
}

/* ---- T32: two-writer seqlock hammer (wave-10 P1) -----------------
 * The sensor task (sensor_hal_poll_all -> clock_sensors_store) and
 * the GPS task (gps_nmea -> write_begin/commit RMW) BOTH write the
 * snapshot. Pre-fix, clock_sensors_store was a bare seqlock: two
 * unsynchronized seq++ pairs let the shared counter read EVEN while a
 * write was in flight, so a reader could accept a torn struct. The
 * fix serializes writers on sensors_write_lock (clock_app.c); readers
 * stay lock-free. This hammers the REAL store/begin/commit paths from
 * two pthreads (the fake_idf mutexes are real pthread mutexes) while
 * a third thread validates that every accepted snapshot is entirely
 * the product of ONE writer: the marker triple (gps_uncertainty,
 * co2_ppm, lux) must agree on both tag and iteration index. */
struct t32_writer_arg { uint32_t tag; int iters; int rmw; };
static volatile int s_t32_run = 1;
static volatile long s_t32_torn;

static void *t32_writer(void *p)
{
    struct t32_writer_arg *a = p;
    clock_sensors_t sn;
    memset(&sn, 0, sizeof(sn));
    for (int i = 0; i < a->iters; i++) {
        uint32_t v = a->tag + (uint32_t)i;
        if (a->rmw) {
            clock_sensors_write_begin(&sn);   /* the GPS-task shape */
            sn.gps_uncertainty = v;
            sn.co2_ppm = (float)v;
            sn.lux = (float)v;
            clock_sensors_write_commit(&sn);
        } else {
            sn.gps_uncertainty = v;           /* the sensor-poll shape */
            sn.co2_ppm = (float)v;
            sn.lux = (float)v;
            clock_sensors_store(&sn);
        }
    }
    return NULL;
}

static void *t32_reader(void *p)
{
    (void)p;
    clock_sensors_t sn;
    while (s_t32_run) {
        clock_sensors_load(&sn);
        /* torn <=> the three markers disagree (mixed writers or a
         * half-written struct); tags 1000000+ / 2000000+ and index
         * are both encoded in each marker, so any interleave that is
         * not ONE complete write is detected */
        if (!(sn.co2_ppm == sn.lux &&
              (uint32_t)sn.co2_ppm == sn.gps_uncertainty)) {
            s_t32_torn++;
        }
    }
    return NULL;
}

static long seqlock_hammer(void)
{
    struct t32_writer_arg a1 = { 1000000u, 60000, 0 };
    struct t32_writer_arg a2 = { 2000000u, 60000, 1 };
    pthread_t w1, w2, rd;
    s_t32_run = 1;
    s_t32_torn = 0;
    pthread_create(&w1, NULL, t32_writer, &a1);
    pthread_create(&w2, NULL, t32_writer, &a2);
    pthread_create(&rd, NULL, t32_reader, NULL);
    pthread_join(w1, NULL);
    pthread_join(w2, NULL);
    s_t32_run = 0;
    pthread_join(rd, NULL);
    return s_t32_torn;
}

/* Bounded string append for the fixtures below. snprintf returns the
 * WOULD-BE length, so the naive `o += snprintf(buf + o, cap - o, ...)`
 * walks `o` past `cap` once the text no longer fits and `cap - o`
 * underflows — exactly the first crash of this selftest (the 16-event
 * long-title bucket is ~2.4 KB, the fixture buffer was 2048: snprintf
 * wrote 176 B past the end of a stack array and segfaulted the plain
 * build before the first check printed). Aborting loudly is the right
 * failure mode here: fixture sizes are known-good, a silent truncation
 * would corrupt the row under test instead. */
__attribute__((format(printf, 4, 5)))
static void sappend(char *buf, size_t cap, size_t *o, const char *fmt, ...)
{
    assert(buf != NULL && o != NULL && *o < cap);
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(buf + *o, cap - *o, fmt, ap);
    va_end(ap);
    assert(w >= 0);
    *o += (size_t)w;
    assert(*o < cap);   /* fixture JSON outgrew its buffer: grow it */
}

/* ---- test key material + independent crypto ---------------------------- */

static const uint8_t AES1[32] = {
    0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
    0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00,
    0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80,
    0x90, 0xa0, 0xb0, 0xc0, 0xd0, 0xe0, 0xf0, 0x0f,
};
static uint8_t K_DATA[32];   /* derived independently below */

/* HKDF-SHA256(ikm=AES1, salt="", info="clock-v5/K_data") via OpenSSL */
static void derive_k_data(void)
{
    EVP_PKEY_CTX *p = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, NULL);
    uint8_t salt[32] = { 0 };
    assert(p);
    assert(EVP_PKEY_derive_init(p) > 0);
    assert(EVP_PKEY_CTX_set_hkdf_md(p, EVP_sha256()) > 0);
    assert(EVP_PKEY_CTX_set1_hkdf_salt(p, salt, sizeof(salt)) > 0);
    assert(EVP_PKEY_CTX_set1_hkdf_key(p, AES1, sizeof(AES1)) > 0);
    assert(EVP_PKEY_CTX_add1_hkdf_info(p, (const uint8_t *)"clock-v5/K_data",
                                       15) > 0);
    size_t olen = sizeof(K_DATA);
    assert(EVP_PKEY_derive(p, K_DATA, &olen) > 0 && olen == 32);
    EVP_PKEY_CTX_free(p);
}

/* AES-256-GCM seal -> out = ct||tag (mbedtls/PSA convention) */
static size_t aead_seal(const uint8_t *nonce, const uint8_t *aad,
                        size_t aad_len, const uint8_t *pt, size_t pt_len,
                        uint8_t *out)
{
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int len = 0;
    assert(EVP_EncryptInit_ex(c, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1);
    EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_IVLEN, 12, NULL);
    assert(EVP_EncryptInit_ex(c, NULL, NULL, K_DATA, nonce) == 1);
    if (aad_len) {
        assert(EVP_EncryptUpdate(c, NULL, &len, aad, (int)aad_len) == 1);
    }
    assert(EVP_EncryptUpdate(c, out, &len, pt, (int)pt_len) == 1);
    size_t total = (size_t)len;
    assert(EVP_EncryptFinal_ex(c, out + total, &len) == 1);
    total += (size_t)len;
    EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, out + total);
    total += 16;
    EVP_CIPHER_CTX_free(c);
    return total;
}

static void b64_encode(const uint8_t *in, size_t n, char *out)
{
    static const char T[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        int rem = 1;
        if (i + 1 < n) {
            v |= (uint32_t)in[i + 1] << 8;
            rem = 2;
        }
        if (i + 2 < n) {
            v |= in[i + 2];
            rem = 3;
        }
        out[o++] = T[(v >> 18) & 0x3F];
        out[o++] = T[(v >> 12) & 0x3F];
        out[o++] = rem > 1 ? T[(v >> 6) & 0x3F] : '=';
        out[o++] = rem > 2 ? T[v & 0x3F] : '=';
    }
    out[o] = 0;
}

/* ---- row table: envelopes served + manifest ---------------------------- */

#define ROW_POOL 400
typedef struct {
    char id[80];
    char env[24 * 1024];   /* envelope body (b64 of up to 8 KiB ct) */
    char mrow[160];        /* manifest entry (normal key order) */
    char mrow_scram[160];  /* manifest entry (scrambled key order) */
} row_rec_t;
static row_rec_t s_rows[ROW_POOL];
static int s_rown;
static char s_manifest[64 * 1024];
static size_t s_manifest_len;

/* Seal + serve ONE row; appends its manifest entry. */
static void row_add(const char *id, uint32_t ver, uint32_t ep, const char *pt)
{
    assert(s_rown < ROW_POOL);
    row_rec_t *r = &s_rows[s_rown];
    snprintf(r->id, sizeof(r->id), "%s", id);

    uint8_t aad[1 + 64 + 8];
    size_t idn = strlen(id);
    aad[0] = (uint8_t)idn;
    memcpy(aad + 1, id, idn);
    aad[1 + idn] = (uint8_t)(ver >> 24);
    aad[2 + idn] = (uint8_t)(ver >> 16);
    aad[3 + idn] = (uint8_t)(ver >> 8);
    aad[4 + idn] = (uint8_t)ver;
    aad[5 + idn] = (uint8_t)(ep >> 24);
    aad[6 + idn] = (uint8_t)(ep >> 16);
    aad[7 + idn] = (uint8_t)(ep >> 8);
    aad[8 + idn] = (uint8_t)ep;

    uint8_t nonce[12];
    for (int i = 0; i < 12; i++) {
        nonce[i] = (uint8_t)(s_rown * 7 + i * 3);
    }
    uint8_t ct[16384];
    size_t ct_len = aead_seal(nonce, aad, 9 + idn, (const uint8_t *)pt,
                              strlen(pt), ct);
    /* cb64 sized for the worst REAL seal (ct[16384] + 16 B tag -> 21872
     * b64 chars), which provably fits r->env[24 KiB]: keeps gcc's
     * format-truncation analysis honest instead of warning about a
     * 32768-char cb64 that can never exist. */
    char nb64[32], cb64[22000];
    b64_encode(nonce, 12, nb64);
    b64_encode(ct, ct_len, cb64);
    int wn = snprintf(r->env, sizeof(r->env),
                      "{\"id\":\"%s\",\"ver\":%u,\"ep\":%u,\"nonce\":\"%s\",\"ct\":\"%s\"}",
                      id, (unsigned)ver, (unsigned)ep, nb64, cb64);
    assert(wn > 0 && (size_t)wn < sizeof(r->env));   /* envelope fits */
    snprintf(r->mrow, sizeof(r->mrow),
             "{\"id\":\"%s\",\"ver\":%u,\"ep\":%u}",
             id, (unsigned)ver, (unsigned)ep);
    snprintf(r->mrow_scram, sizeof(r->mrow_scram),
             "{\"ep\":%u,\"ver\":%u,\"id\":\"%s\"}",
             (unsigned)ep, (unsigned)ver, id);

    char path[96];
    snprintf(path, sizeof(path), "/rows/%s", id);
    fake_http_serve(path, 200, r->env, strlen(r->env));
    s_rown++;
}

/* Build the manifest from the rows added so far (scrambled = reorder the
 * entry keys to prove per-row bounded parsing). */
static const char *manifest_build(int scrambled)
{
    s_manifest_len = 0;
    s_manifest_len += (size_t)snprintf(s_manifest + s_manifest_len,
                                       sizeof(s_manifest) - s_manifest_len,
                                       "{\"rows\":[");
    for (int i = 0; i < s_rown; i++) {
        s_manifest_len += (size_t)snprintf(s_manifest + s_manifest_len,
                                           sizeof(s_manifest) - s_manifest_len,
                                           "%s%s", i ? "," : "",
                                           scrambled ? s_rows[i].mrow_scram
                                                     : s_rows[i].mrow);
    }
    s_manifest_len += (size_t)snprintf(s_manifest + s_manifest_len,
                                       sizeof(s_manifest) - s_manifest_len,
                                       "]}");
    return s_manifest;
}

static void rows_reset(void)
{
    s_rown = 0;
    fake_http_clear();
    /* v5.10/F1: the fixture world changed — the engine's delivered-row
     * cache must not leak vers from the previous fixture into this one
     * (a ver match would skip a GET the scenario expects). Scenarios
     * that re-sync the SAME fixture (T3) never cross a rows_reset. */
    net_rows_cache_reset();
}

/* Build a §9 envelope for (id, ver, ep) over arbitrary plaintext bytes
 * (T27 drives net_rows_ingest directly with binary-ish payloads — the
 * cache mechanics under test do not parse the row JSON). Same AAD law
 * as row_add: u8(len(id)) || id || u32be(ver) || u32be(ep). */
static void seal_env(const char *id, uint32_t ver, uint32_t ep,
                     const uint8_t *pt, size_t pt_len, char *out, size_t cap)
{
    uint8_t aad[1 + 64 + 8];
    size_t idn = strlen(id);
    assert(idn > 0 && idn <= 64);
    aad[0] = (uint8_t)idn;
    memcpy(aad + 1, id, idn);
    aad[1 + idn] = (uint8_t)(ver >> 24);
    aad[2 + idn] = (uint8_t)(ver >> 16);
    aad[3 + idn] = (uint8_t)(ver >> 8);
    aad[4 + idn] = (uint8_t)ver;
    aad[5 + idn] = (uint8_t)(ep >> 24);
    aad[6 + idn] = (uint8_t)(ep >> 16);
    aad[7 + idn] = (uint8_t)(ep >> 8);
    aad[8 + idn] = (uint8_t)ep;
    static uint8_t nonce_salt;
    uint8_t nonce[12];
    for (int i = 0; i < 12; i++) {
        nonce[i] = (uint8_t)(nonce_salt * 13 + i * 5 + 1);
    }
    nonce_salt++;
    uint8_t ct[1280];
    assert(pt_len <= 1024);   /* NET_ROW_PT_MAX headroom: ct = pt + tag */
    size_t ct_len = aead_seal(nonce, aad, 9 + idn, pt, pt_len, ct);
    char nb64[32], cb64[2200];
    b64_encode(nonce, 12, nb64);
    b64_encode(ct, ct_len, cb64);
    int wn = snprintf(out, cap,
                      "{\"id\":\"%s\",\"ver\":%u,\"ep\":%u,"
                      "\"nonce\":\"%s\",\"ct\":\"%s\"}",
                      id, (unsigned)ver, (unsigned)ep, nb64, cb64);
    assert(wn > 0 && (size_t)wn < cap);
}

/* "/rows/{id}" — the registered row's envelope path. Built with a
 * bounded copy, not a format call: gcc's format-truncation analysis
 * reads `s_rows[i].id` (an array-of-struct member) as possibly
 * spanning the whole enclosing 400-entry array, and that survives
 * inlining into a helper — while the §6 contract is ids of 1..63
 * chars, asserted here. */
static void row_path(char *out, size_t cap, const char *id)
{
    size_t n = strlen(id);           /* §6 row ids: 1..64 chars (F6) */
    assert(n > 0 && n <= 64);
    assert(cap >= 6 + n + 1);
    memcpy(out, "/rows/", 6);
    memcpy(out + 6, id, n);
    out[6 + n] = 0;
}

/* ---- the bus "wire": recorder + drain ----------------------------------- */

static uint8_t s_wire[256 * 1024];
static size_t s_wire_len;
static int s_wire_frames;    /* ROWS_BATCH frames captured */
static int s_applied_rows;  /* complete rows applied by rows_batch_apply */

void bus_server_rows_batch(const uint8_t *body, uint16_t len)
{
    assert(s_wire_len + BUS_FRAME_OVERHEAD + len <= sizeof(s_wire));
    s_wire_len += bus_frame_encode(BUS_T_ROWS_BATCH, body, len,
                                   s_wire + s_wire_len);
    s_wire_frames++;
}

void bus_server_config_ver(uint32_t ep) { (void)ep; }

/* NET_STATE recorder: the net_task cadence test (T21) asserts the P4
 * is never told "down" while the association is up, and that the 60 s
 * down-heartbeat resumes after a disconnect. */
static int s_net_down_reports;
void bus_server_net_state(bool up, int8_t rssi)
{
    (void)rssi;
    if (!up) {
        s_net_down_reports++;
    }
}
void ota_engine_config_relay(const char *cfg, size_t len)
{
    (void)cfg; (void)len;
}

/* Feed every captured frame through the real codec + rows_batch_apply
 * (the bus_rx_task's job, minus resync). skip_frame = a frame index to
 * pretend was lost (bus resync drops a CRC-failed frame whole). */
static void wire_drain(int skip_frame)
{
    size_t off = 0;
    int idx = 0;
    while (off < s_wire_len) {
        bus_frame_t f;
        int used = bus_frame_parse(s_wire + off, s_wire_len - off, &f);
        assert(used > 0);
        if (idx != skip_frame && f.type == BUS_T_ROWS_BATCH &&
            rows_batch_apply(f.body, f.len)) {
            s_applied_rows++;
        }
        off += (size_t)used;
        idx++;
    }
    s_wire_len = 0;
    s_wire_frames = 0;
}

/* ---- cache helpers ------------------------------------------------------ */

static void caches_reset(void)
{
    clock_alarm_t a[1] = { 0 };
    clock_cal_bucket_t b[1] = { 0 };
    clock_todo_t t[1] = { 0 };
    clock_row_cache_replace(a, 0);
    clock_row_cache_cal_replace(b, 0);
    clock_row_cache_todo_replace(t, 0);
    row_json_floor_reset();   /* a simulated fresh P4 has no ver floors */
}

static size_t alarm_count(void)
{
    clock_alarm_t a[CLOCK_ALARM_MAX];
    return clock_row_cache_alarms(a, CLOCK_ALARM_MAX);
}

static size_t bucket_count(void)
{
    clock_cal_bucket_t b[CLOCK_CAL_BUCKETS_MAX];
    size_t n = CLOCK_CAL_BUCKETS_MAX;
    clock_row_cache_cal(b, &n);
    return n;
}

static size_t todo_count(void)
{
    clock_todo_t t[CLOCK_TODO_MAX];
    size_t n = CLOCK_TODO_MAX;
    clock_row_cache_todo(t, &n);
    return n;
}

/* find a bucket copy by id (host test: full snapshot is fine here) */
static bool bucket_find(const char *id, clock_cal_bucket_t *out)
{
    static clock_cal_bucket_t b[CLOCK_CAL_BUCKETS_MAX];
    size_t n = CLOCK_CAL_BUCKETS_MAX;
    clock_row_cache_cal(b, &n);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(b[i].id, id) == 0) {
            *out = b[i];
            return true;
        }
    }
    return false;
}

static bool todo_find_text(const char *text, clock_todo_t *out)
{
    static clock_todo_t t[CLOCK_TODO_MAX];
    size_t n = CLOCK_TODO_MAX;
    clock_row_cache_todo(t, &n);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(t[i].text, text) == 0) {
            *out = t[i];
            return true;
        }
    }
    return false;
}

/* find an alarm copy by label (T25 sweep assertions) */
static bool alarm_find_label(const char *label, clock_alarm_t *out)
{
    static clock_alarm_t a[CLOCK_ALARM_MAX];
    size_t n = clock_row_cache_alarms(a, CLOCK_ALARM_MAX);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(a[i].label, label) == 0) {
            *out = a[i];
            return true;
        }
    }
    return false;
}

static bool todo_find_id(const char *id, clock_todo_t *out)
{
    static clock_todo_t t[CLOCK_TODO_MAX];
    size_t n = CLOCK_TODO_MAX;
    clock_row_cache_todo(t, &n);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(t[i].id, id) == 0) {
            *out = t[i];
            return true;
        }
    }
    return false;
}

/* ---- T17/T18 helpers: direct-merge fixtures + render oracles --------- */

/* (y-2000)<<9|m<<5|d — the same pack rule the parser enforces. */
static uint16_t pack_date(int y, int m, int d)
{
    return (uint16_t)(((y - 2000) << 9) | (m << 5) | d);
}

/* Render oracle: how many events the UI would draw for that date
 * (§12: the reader path ui_calendar uses). */
static size_t day_events(int y, int m, int d)
{
    clock_cal_event_t ev[CLOCK_CAL_EVENTS_MAX];
    return clock_row_cache_cal_events(pack_date(y, m, d), ev,
                                      CLOCK_CAL_EVENTS_MAX);
}

/* "cal:{yyyymmdd}" for base date + add days (mktime normalizes the
 * rollover — the T17 window crosses New Year on purpose, proving the
 * yyyymmdd-as-integer compare is monotone across it). */
static void day_id(char *out, size_t cap, int y, int m, int d, int add)
{
    struct tm t = { 0 };
    t.tm_year = y - 1900;
    t.tm_mon = m - 1;
    t.tm_mday = d + add;
    t.tm_isdst = -1;
    mktime(&t);
    snprintf(out, cap, "cal:%04d%02d%02d",
             t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
}

/* A minimal one-event bucket whose event date IS the bucket day (so
 * day_events() is the render oracle for it). */
static clock_cal_bucket_t mk_bucket(const char *id, const char *title)
{
    clock_cal_bucket_t b;
    memset(&b, 0, sizeof(b));
    snprintf(b.id, sizeof(b.id), "%s", id);
    int y, m, d;
    sscanf(id + 4, "%4d%2d%2d", &y, &m, &d);
    b.count = 1;
    b.events[0].date_packed = pack_date(y, m, d);
    snprintf(b.events[0].id, sizeof(b.events[0].id),
             "d:direct000-0000-4000-8000-%010u",
             (unsigned)b.events[0].date_packed);
    b.events[0].hh = 8;
    b.events[0].mm = 0;
    snprintf(b.events[0].title, sizeof(b.events[0].title), "%s", title);
    b.events[0].priority = 0;
    return b;
}

/* A todo row for direct clock_row_cache_todo_merge calls. */
static clock_todo_t mk_todo(const char *id, const char *text, bool done,
                           uint32_t done_at)
{
    clock_todo_t t;
    memset(&t, 0, sizeof(t));
    snprintf(t.id, sizeof(t.id), "%s", id);
    snprintf(t.text, sizeof(t.text), "%s", text);
    t.done = done;
    t.done_at = done_at;
    t.pri = 0;
    return t;
}

/* ---- working-set builders ----------------------------------------------- */

/* The 16-event buckets' title. One macro for BOTH the builder and the
 * T2 field check so they cannot drift — and it must stay <= 63 chars
 * (clock_cal_event_t.title is CLOCK_ALARM_LABEL_MAX=64 incl. NUL;
 * a longer title is legal JSON but the model's bounded copy truncates
 * it, which is by design). */
#define BIG_TITLE_FMT "Long event %d - padded title to measure one hundred bytes"

static void working_set_add(void)
{
    char id[80], pt[4096];   /* 16-event long-title buckets are ~2.4 KB */
    /* 12 alarms */
    for (int i = 0; i < 12; i++) {
        snprintf(id, sizeof(id), "alm:aaaaaaaa-0000-4000-8000-%012d", i);
        snprintf(pt, sizeof(pt),
                 "{\"kind\":\"weekly\",\"days\":%d,\"hh\":%d,\"mm\":%d,"
                 "\"label\":\"Alarm %d\",\"enabled\":true,\"require_exit\":%s}",
                 0x1F, 5 + i, i * 5, i, i == 3 ? "true" : "false");
        row_add(id, 1 + (uint32_t)i, 1, pt);
    }
    /* 23 buckets; two of them are full 16-event buckets that exceed the
     * 1018-byte single-frame cap (the S2 defect) */
    for (int d = 1; d <= 23; d++) {
        snprintf(id, sizeof(id), "cal:202612%02d", d);
        if (d == 20) {
            /* long titles: ~150 B/event -> ~2.4 KB -> 3 chunks */
            size_t o = 0;
            sappend(pt, sizeof(pt), &o, "{\"events\":[");
            for (int e = 0; e < 16; e++) {
                sappend(pt, sizeof(pt), &o,
                    "%s{\"id\":\"d:cccccccc-0000-4000-8000-%012d\","
                    "\"date\":\"2026-12-20\",\"hh\":%d,\"mm\":%d,"
                    "\"title\":\"" BIG_TITLE_FMT "\","
                    "\"priority\":%d}", e ? "," : "", e, e / 2, e * 3, e, e % 3);
            }
            sappend(pt, sizeof(pt), &o, "]}");
            assert(o > 2 * BUS_ROW_CHUNK_DATA_MAX);   /* really chunked */
            row_add(id, 4, 1, pt);
        } else if (d == 21) {
            /* short titles: ~110 B/event -> ~1.9 KB -> 2 chunks */
            size_t o = 0;
            sappend(pt, sizeof(pt), &o, "{\"events\":[");
            for (int e = 0; e < 16; e++) {
                sappend(pt, sizeof(pt), &o,
                    "%s{\"id\":\"t:dddddddd-0000-4000-8000-%012d\","
                    "\"date\":\"2026-12-21\",\"hh\":%d,\"mm\":%d,"
                    "\"title\":\"Ev %d\",\"priority\":%d}",
                    e ? "," : "", e, e / 2, e * 3, e, e % 3);
            }
            sappend(pt, sizeof(pt), &o, "]}");
            assert(o > BUS_ROW_CHUNK_DATA_MAX);      /* really chunked */
            row_add(id, 4, 1, pt);
        } else {
            snprintf(pt, sizeof(pt),
                     "{\"events\":[{\"id\":\"d:eeeeeeee-0000-4000-8000-%08d\","
                     "\"date\":\"2026-12-%02d\",\"hh\":8,\"mm\":0,"
                     "\"title\":\"Day %d\",\"priority\":2}]}", d, d, d);
            row_add(id, 2, 1, pt);
        }
    }
    /* 64 todos */
    for (int i = 0; i < 64; i++) {
        snprintf(id, sizeof(id), "todo:bbbbbbbb-0000-4000-8000-%012d", i);
        if (i % 4 == 0) {
            snprintf(pt, sizeof(pt),
                     "{\"text\":\"Done thing %d\",\"done\":true,"
                     "\"done_at\":%u,\"pri\":7}", i, 1795000000u + i);
        } else {
            snprintf(pt, sizeof(pt),
                     "{\"text\":\"Todo %d\",\"done\":false,\"done_at\":null,"
                     "\"pri\":%d}", i, i % 5);
        }
        row_add(id, 1 + (uint32_t)i, 1, pt);
    }
}

/* ---- scenario helpers ---------------------------------------------------- */

/* Serve a manifest and run ONE sync cycle, returning sync_rows()' count. */
static size_t run_sync(const char *mf, size_t mf_len)
{
    fake_http_clear();
    /* re-serve every registered row envelope */
    for (int i = 0; i < s_rown; i++) {
        char path[96];
        row_path(path, sizeof(path), s_rows[i].id);
        fake_http_serve(path, 200, s_rows[i].env, strlen(s_rows[i].env));
    }
    fake_http_serve("/rows", 200, mf, mf_len);
    return sync_rows();
}

static size_t run_sync_working_set(void)
{
    return run_sync(s_manifest, s_manifest_len);
}

/* Numbered section banner: unbuffered, so a crash anywhere inside a
 * section names the section in the log (the first crash of this
 * selftest lost its output to stdio buffering). */
static void banner(const char *s)
{
    printf("\n=== %s ===\n", s);
    fflush(stdout);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* crash output is never lost */
    /* provision the engine: AES1 + AUTH_CLOCK + ep in fake NVS, then
     * the real crypto_engine_init() derives K_data via PSA-HKDF */
    uint8_t auth[32];
    for (int i = 0; i < 32; i++) {
        auth[i] = (uint8_t)(0xA0 + i);
    }
    uint32_t ep1 = 1;
    nvs_test_put("clock", "aes1", AES1, sizeof(AES1));
    nvs_test_put("clock", "auth_clock", auth, sizeof(auth));
    nvs_test_put("clock", "ep", &ep1, 4);
    assert(crypto_engine_init() == ESP_OK);
    derive_k_data();   /* independent derivation for the test's sealing */

    assert(clock_app_init() == ESP_OK);

    /* ================= T1/T2: the full §7 working set ================= */
    banner("T1/T2 full 99-row working-set sync");
    working_set_add();
    manifest_build(0);
    size_t n = run_sync_working_set();
    check(n == 99, "T1 sync_rows walks the 99-row manifest (returns 99)");
    check(fake_http_get_count("/rows") == 1, "T1 /rows fetched exactly once");
    int all_once = 1;
    for (int i = 0; i < s_rown; i++) {
        char path[96];
        row_path(path, sizeof(path), s_rows[i].id);
        if (fake_http_get_count(path) != 1) {
            printf("  id fetched %d times: %s\n",
                   fake_http_get_count(path), s_rows[i].id);
            all_once = 0;
        }
    }
    check(all_once, "T1 every envelope fetched EXACTLY once (no infinite loop)");

    wire_drain(-1);
    check(s_applied_rows == 99, "T9 all 99 rows applied through the wire");
    check(s_wire_frames == 0, "T9 wire drained clean");

    check(alarm_count() == 12, "T2 alarm cache holds 12 rows");
    check(bucket_count() == 23, "T2 cal cache holds 23 buckets");
    check(todo_count() == 64, "T2 todo cache holds 64 rows");

    clock_cal_bucket_t big;
    check(bucket_find("cal:20261220", &big), "T2 big bucket cal:20261220 cached");
    check(big.count == 16, "T2 16-event bucket fully reassembled (16 events)");
    {
        int fields_ok = 1;
        for (int e = 0; e < 16; e++) {
            char want_id[64], want_title[80];
            snprintf(want_id, sizeof(want_id),
                     "d:cccccccc-0000-4000-8000-%012d", e);
            snprintf(want_title, sizeof(want_title), BIG_TITLE_FMT, e);
            if (strcmp(big.events[e].id, want_id) != 0 ||
                strcmp(big.events[e].title, want_title) != 0 ||
                big.events[e].hh != e / 2 || big.events[e].mm != e * 3 ||
                big.events[e].priority != e % 3 ||
                big.events[e].date_packed != (uint16_t)((26u << 9) | (12u << 5) | 20u)) {
                fields_ok = 0;
            }
        }
        check(fields_ok, "T2 every 16-event bucket field round-trips exactly");
    }
    {
        clock_todo_t t;
        check(todo_find_text("Todo 9", &t) && !t.done && t.pri == 4 &&
              strcmp(t.id, "todo:bbbbbbbb-0000-4000-8000-000000000009") == 0,
              "T2 todo row round-trips (id/text/done/pri)");
        check(todo_find_text("Done thing 8", &t) && t.done &&
              t.done_at == 1795000008u,
              "T2 done todo carries done_at");
    }
    {
        clock_alarm_t a[CLOCK_ALARM_MAX];
        size_t an = clock_row_cache_alarms(a, CLOCK_ALARM_MAX);
        int found = 0;
        for (size_t i = 0; i < an; i++) {
            if (strcmp(a[i].label, "Alarm 3") == 0) {
                found = a[i].require_exit && a[i].hh == 8 && a[i].mm == 15;
            }
        }
        check(found, "T2 alarm row round-trips (require_exit/hh/mm)");
    }

    /* frame shape: the two big buckets were chunked, every other row
     * plain — prove it via the recorder during a fresh sync */
    {
        banner("T3 idempotent re-sync + T9 frame shape");
        s_applied_rows = 0;   /* fresh count for THIS drain (T1 left 99) */
        fake_http_clear();
        for (int i = 0; i < s_rown; i++) {
            char path[96];
            row_path(path, sizeof(path), s_rows[i].id);
            fake_http_serve(path, 200, s_rows[i].env, strlen(s_rows[i].env));
        }
        fake_http_serve("/rows", 200, s_manifest, s_manifest_len);
        size_t got = sync_rows();
        /* v5.10/F1 (§9a R1): the manifest vers are UNCHANGED since T1,
         * so the engine re-emits every cacheable row from its
         * delivered-row cache with NO GET — only the two ~2.4 KB
         * buckets (over NET_ROW_PT_MAX) re-fetch. */
        check(got == 2,
              "T3 re-sync skips unchanged rows (§9a R1): only the 2 "
              "over-cache-cap buckets re-fetch; the other 97 re-emit "
              "from the engine's delivered-row cache (0 GETs)");
        char p0[96];
        row_path(p0, sizeof(p0), s_rows[0].id);
        check(fake_http_get_count(p0) == 0,
              "T3 an unchanged cacheable row is NOT re-fetched");
        /* frame math: 97 plain rows + 3 + 2 chunk frames for the two
         * oversized buckets + 1 session marker (count==0, §7 live-set
         * reset — every complete manifest walk leads with one) — the
         * re-emitted rows ride the SAME frames a fetch would */
        check(s_wire_frames == 97 + 3 + 2 + 1,
              "T9 oversized rows chunked (3+2 frames), all others plain "
              "+ 1 session marker (efficiency law)");
        wire_drain(-1);
        check(s_applied_rows == 99, "T3 re-sync applies 99 rows again "
              "(re-emitted rows still land on the P4)");
        check(alarm_count() == 12 && bucket_count() == 23 &&
              todo_count() == 64,
              "T3 idempotent re-sync: cache counts unchanged (replace-by-id)");
    }

    /* ================= T4: truncated manifest ======================== */
    {
        banner("T4 truncated manifest");
        caches_reset();
        s_applied_rows = 0;
        const char *mf = manifest_build(0);
        size_t cut = 4095;   /* exactly the OLD 4096-byte buffer's cap */
        size_t got = run_sync(mf, cut);
        check(got == 0, "T4 truncated manifest ingests ZERO rows");
        check(fake_http_get_count("/rows") == 1 &&
              fake_http_total_gets() == 1,
              "T4 only the manifest itself was fetched (no prefix ingest)");
        wire_drain(-1);
        check(s_applied_rows == 0 && alarm_count() == 0 &&
              bucket_count() == 0 && todo_count() == 0,
              "T4 caches untouched by a truncated manifest");
    }

    /* ================= T5: oversized manifest ========================= */
    {
        banner("T5 oversized manifest (> 16 KiB)");
        caches_reset();
        s_applied_rows = 0;
        /* 260 extra rows -> manifest ~17 KB > the 16 KiB buffer */
        rows_reset();
        working_set_add();
        char id[80], pt[128];
        for (int i = 100; i < 360; i++) {
            snprintf(id, sizeof(id), "todo:ffffffff-0000-4000-8000-%012d", i);
            snprintf(pt, sizeof(pt),
                     "{\"text\":\"Filler %d\",\"done\":false}", i);
            row_add(id, 1, 1, pt);
        }
        manifest_build(0);
        check(s_manifest_len > MANIFEST_MAX,
              "T5 fixture: manifest bigger than the 16 KiB buffer");
        size_t got = run_sync_working_set();
        check(got == 0, "T5 oversized manifest ingests ZERO rows");
        check(fake_http_total_gets() == 1,
              "T5 no envelope fetched for an oversized manifest");
        wire_drain(-1);
        check(bucket_count() == 0, "T5 cache untouched by an oversized manifest");

        /* restore the normal working set for later scenarios */
        rows_reset();
        working_set_add();
        manifest_build(0);
    }

    /* ================= T6: complete manifest exactly at cap =========== */
    {
        banner("T6 manifest exactly at the 16382-byte read cap");
        caches_reset();
        s_applied_rows = 0;
        const char *mf = manifest_build(0);
        size_t base = s_manifest_len;
        /* pad with spaces inside the array so the body is EXACTLY the
         * 16382 bytes net_get can read at cap (MANIFEST_MAX-2) */
        assert(base + 2 < 16382);
        static char pad_mf[64 * 1024];
        size_t pad = 16382 - base - 2;   /* keep "]}" at the very end */
        memcpy(pad_mf, mf, base);
        memset(pad_mf + base, ' ', pad);
        pad_mf[base + pad] = ']';
        pad_mf[base + pad + 1] = '}';
        size_t got = run_sync(pad_mf, base + pad + 2);
        check(got == 99, "T6 complete manifest exactly at the read cap "
                         "is fully ingested");
        wire_drain(-1);
        check(s_applied_rows == 99, "T6 all 99 rows applied at the boundary");
    }

    /* ================= T7: field-order robustness ===================== */
    {
        banner("T7 reordered manifest keys");
        caches_reset();
        s_applied_rows = 0;
        net_rows_cache_reset();   /* cold engine: the WALK is under test */
        manifest_build(1);   /* {"ep":N,"ver":N,"id":"..."} entries */
        size_t got = run_sync_working_set();
        check(got == 99, "T7 reordered manifest keys still walk (99 rows)");
        wire_drain(-1);
        check(s_applied_rows == 99 && bucket_count() == 23,
              "T7 reordered manifest: no cross-row ver/ep bleed");
        manifest_build(0);   /* restore normal order */
    }

    /* ============ T8: envelope authority / AAD binding ================ */
    {
        banner("T8 envelope authority / AAD binding");
        /* the manifest lies about ver/ep; the envelope tells the truth
         * and the ct is sealed under the envelope's values -> parses */
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        char pt[128];
        snprintf(pt, sizeof(pt), "{\"text\":\"Truth test\",\"done\":false}");
        row_add("todo:eeeeeeee-0000-4000-8000-000000000001", 7, 1, pt);
        /* overwrite the manifest entry with a lying ver/ep (the
         * envelope still says ver=7, ep=1) */
        snprintf(s_rows[0].mrow, sizeof(s_rows[0].mrow),
                 "{\"id\":\"%s\",\"ver\":999,\"ep\":99}", s_rows[0].id);
        manifest_build(0);
        size_t got = run_sync_working_set();
        check(got == 1, "T8 manifest ver/ep lie does not break the fetch");
        wire_drain(-1);
        clock_todo_t t;
        check(todo_find_text("Truth test", &t),
              "T8 ver/ep come from the ENVELOPE, not the manifest (§9)");
    }
    {
        /* envelope claims id A but ct was sealed under id B -> tag fail */
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        char pt[128];
        snprintf(pt, sizeof(pt), "{\"text\":\"Swapped\",\"done\":false}");
        row_add("todo:eeeeeeee-0000-4000-8000-000000000002", 3, 1, pt);
        /* re-seal under a DIFFERENT id, keep the envelope claiming A */
        {
            const char *other = "todo:eeeeeeee-0000-4000-8000-000000000003";
            uint8_t aad[1 + 64 + 8];
            size_t idn = strlen(other);
            aad[0] = (uint8_t)idn;
            memcpy(aad + 1, other, idn);
            aad[1 + idn] = 0; aad[2 + idn] = 0; aad[3 + idn] = 0; aad[4 + idn] = 3;
            aad[5 + idn] = 0; aad[6 + idn] = 0; aad[7 + idn] = 0; aad[8 + idn] = 1;
            uint8_t nonce[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
            uint8_t ct[256];
            size_t ct_len = aead_seal(nonce, aad, 9 + idn,
                                      (const uint8_t *)pt, strlen(pt), ct);
            char nb64[32], cb64[512];
            b64_encode(nonce, 12, nb64);
            b64_encode(ct, ct_len, cb64);
            snprintf(s_rows[0].env, sizeof(s_rows[0].env),
                     "{\"id\":\"%s\",\"ver\":3,\"ep\":1,\"nonce\":\"%s\","
                     "\"ct\":\"%s\"}", s_rows[0].id, nb64, cb64);
        }
        manifest_build(0);
        size_t got = run_sync_working_set();
        check(got == 1, "T8 swapped-id envelope is fetched once");
        wire_drain(-1);
        check(s_applied_rows == 0 && todo_count() == 0,
              "T8 AAD binds the id: a swapped-id envelope tag-fails and "
              "is dropped (T2)");
    }

    /* ============ T9/T10/T11: chunk transport edge cases ============= */
    {
        banner("T9/T10/T11 chunk transport: gap, recovery, replay");
        /* one 3-chunk bucket alone; drain with the MIDDLE frame lost */
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        char id[80], pt[4096];
        snprintf(id, sizeof(id), "cal:20261231");
        size_t o = 0;
        sappend(pt, sizeof(pt), &o, "{\"events\":[");
        for (int e = 0; e < 16; e++) {
            sappend(pt, sizeof(pt), &o,
                "%s{\"id\":\"d:cccccccc-0000-4000-8000-%012d\","
                "\"date\":\"2026-12-31\",\"hh\":%d,\"mm\":%d,"
                "\"title\":\"Gap test event %d - padded title text to measure about one hundred bytes\","
                "\"priority\":%d}",
                e ? "," : "", e, e / 2, e * 3, e, e % 3);
        }
        sappend(pt, sizeof(pt), &o, "]}");
        row_add(id, 2, 1, pt);
        manifest_build(0);
        size_t chunks = (o + BUS_ROW_CHUNK_DATA_MAX - 1) / BUS_ROW_CHUNK_DATA_MAX;
        check(chunks == 3, "T10 fixture: the gap-test bucket is 3 chunks");

        (void)run_sync_working_set();
        /* wire: [session marker, chunk0, chunk1, chunk2] */
        check(s_wire_frames == 4, "T10 marker + 3 chunk frames captured");
        wire_drain(2);   /* lose the middle CHUNK (index 2 after the marker) */
        check(s_applied_rows == 0 && !bucket_find("cal:20261231", &(clock_cal_bucket_t){0}),
              "T10 a lost middle chunk drops the row (no splice)");
        /* a fresh full burst recovers cleanly */
        (void)run_sync_working_set();
        wire_drain(-1);
        check(s_applied_rows == 1 && bucket_find("cal:20261231", &(clock_cal_bucket_t){0}),
              "T10 recovery: the next full burst applies the row");

        /* replayed chunk 0 mid-row restarts and still completes */
        (void)run_sync_working_set();
        {
            /* split the 3 captured CHUNK frames apart, replay frame 0
             * twice (the session marker frame is not a chunk and is
             * left out of the replay) */
            static uint8_t f0[2048], f1[2048], f2[2048];
            size_t l0 = 0, l1 = 0, l2 = 0, off = 0;
            int idx = 0;
            while (off < s_wire_len) {
                bus_frame_t f;
                int used = bus_frame_parse(s_wire + off, s_wire_len - off, &f);
                assert(used > 0);
                uint16_t cnt = f.len >= 2
                    ? (uint16_t)(f.body[0] | ((uint16_t)f.body[1] << 8))
                    : 0;
                if (f.type == BUS_T_ROWS_BATCH && (cnt & BUS_ROWS_CHUNK_FLAG)) {
                    assert(idx < 3);
                    size_t dst = idx == 0 ? l0 : idx == 1 ? l1 : l2;
                    uint8_t *d = idx == 0 ? f0 : idx == 1 ? f1 : f2;
                    memcpy(d + dst, s_wire + off, (size_t)used);
                    if (idx == 0) { l0 += (size_t)used; }
                    if (idx == 1) { l1 += (size_t)used; }
                    if (idx == 2) { l2 += (size_t)used; }
                    idx++;
                }
                off += (size_t)used;
            }
            s_wire_len = 0;
            check(idx == 3, "T11 fixture: 3 separate chunk frames");
            /* order: f0, f1, f0(replay), f1, f2 — a mid-burst replay
             * of chunk 0 RESTARTS the row per the v5.7 rule (bus_proto.h:
             * "a chunk at chunk_off==0 (re)starts the row"), so the
             * reassembly wipes f1's earlier progress and the remaining
             * chunks must arrive CONTIGUOUSLY from the restart — exactly
             * like an engine that re-bursts the row from the top. The
             * row then completes exactly once. (f0,f1,f0,f2 would be a
             * GAP after the restart — that drop is T10's job, not a
             * completion.) */
            memcpy(s_wire + s_wire_len, f0, l0); s_wire_len += l0;
            memcpy(s_wire + s_wire_len, f1, l1); s_wire_len += l1;
            memcpy(s_wire + s_wire_len, f0, l0); s_wire_len += l0;
            memcpy(s_wire + s_wire_len, f1, l1); s_wire_len += l1;
            memcpy(s_wire + s_wire_len, f2, l2); s_wire_len += l2;
        }
        caches_reset();
        s_applied_rows = 0;
        wire_drain(-1);
        clock_cal_bucket_t bk;
        check(s_applied_rows == 1 && bucket_find("cal:20261231", &bk) &&
              bk.count == 16,
              "T11 replayed chunk 0 restarts the row and it still "
              "completes exactly once");
    }

    /* ============ T12: forged chunk admission ========================== */
    {
        banner("T12 forged chunk admission");
        caches_reset();
        uint8_t body[2 + sizeof(bus_row_chunk_t) + 64 + BUS_ROW_CHUNK_DATA_MAX];
        size_t base = 2 + sizeof(bus_row_chunk_t) + 12;   /* id "cal:20261220" */
        int ok = 1;
        /* blob_len <= plain cap: must use the plain frame (refused) */
        {
            bus_row_chunk_t h = { .id_len = 12, .chunk_off = 0,
                                 .blob_len = 500, .ver = 1 };
            size_t o = 2;
            memcpy(body, &h, sizeof(h)); body[0] = BUS_ROWS_CHUNK_FLAG & 0xFF;
            body[1] = BUS_ROWS_CHUNK_FLAG >> 8;
            o = 2 + sizeof(h);
            memcpy(body + o, "cal:20261220", 12);
            memset(body + o + 12, 'x', 500);
            o += 12 + 500;
            ok &= !rows_batch_apply(body, (uint16_t)o);
            ok &= base == 2 + sizeof(bus_row_chunk_t) + 12;
        }
        check(ok, "T12 blob_len <= plain cap is refused (chunking is for "
                  "oversized payloads only)");
        /* blob_len above the reassembly cap: refused BEFORE any copy */
        {
            bus_row_chunk_t h = { .id_len = 12, .chunk_off = 0,
                                 .blob_len = BUS_ROW_REASM_MAX + 1, .ver = 1 };
            memcpy(body + 2, &h, sizeof(h));
            body[0] = BUS_ROWS_CHUNK_FLAG & 0xFF;
            body[1] = BUS_ROWS_CHUNK_FLAG >> 8;
            size_t o = 2 + sizeof(h);
            memcpy(body + o, "cal:20261220", 12);
            memset(body + o + 12, 'x', 32);
            check(!rows_batch_apply(body, (uint16_t)(o + 12 + 32)),
                  "T12 blob_len > BUS_ROW_REASM_MAX refused (ASan-proven "
                  "no copy)");
        }
        /* id_len 0 and oversized id_len refused */
        {
            bus_row_chunk_t h = { .id_len = 0, .chunk_off = 0,
                                 .blob_len = 2000, .ver = 1 };
            memcpy(body + 2, &h, sizeof(h));
            body[0] = BUS_ROWS_CHUNK_FLAG & 0xFF;
            body[1] = BUS_ROWS_CHUNK_FLAG >> 8;
            check(!rows_batch_apply(body, 2 + sizeof(h) + 10),
                  "T12 id_len 0 refused");
            h.id_len = 200;
            memcpy(body + 2, &h, sizeof(h));
            check(!rows_batch_apply(body, (uint16_t)(2 + sizeof(h) + 64)),
                  "T12 oversized id_len refused (no size_t underflow)");
        }
        /* chunk past blob_len refused: 1901 + 100 data = 2001 > 2000 —
         * the admission gate itself must refuse this BEFORE any copy
         * (chunk_off 900 with blob_len 2000 would instead be caught by
         * the inactive-reassembly rule, proving nothing about the
         * admission bounds). */
        {
            bus_row_chunk_t h = { .id_len = 12, .chunk_off = 1901,
                                 .blob_len = 2000, .ver = 1 };
            memcpy(body + 2, &h, sizeof(h));
            body[0] = BUS_ROWS_CHUNK_FLAG & 0xFF;
            body[1] = BUS_ROWS_CHUNK_FLAG >> 8;
            size_t o = 2 + sizeof(h);
            memcpy(body + o, "cal:20261220", 12);
            memset(body + o + 12, 'x', 100);
            check(!rows_batch_apply(body, (uint16_t)(o + 12 + 100)),
                  "T12 chunk_off+data past blob_len refused");
        }
        check(bucket_count() == 0, "T12 no forged chunk reached the cache");
    }

    /* ============ T13: malformed rows never poison the cache =========== */
    {
        banner("T13 malformed-row matrix");
        /* a good bucket, then progressively broken variants of the SAME
         * row id: each must be dropped and the good version must
         * survive in the cache */
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        row_add("cal:20261215", 1, 1,
                "{\"events\":[{\"id\":\"d:abababab-0000-4000-8000-000000000001\","
                "\"date\":\"2026-12-15\",\"hh\":9,\"mm\":30,"
                "\"title\":\"Good\",\"priority\":1}]}");
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        clock_cal_bucket_t good;
        check(bucket_find("cal:20261215", &good) && good.count == 1 &&
              strcmp(good.events[0].title, "Good") == 0,
              "T13 fixture: good bucket cached");

        struct { const char *name; const char *pt; } bad[] = {
            { "truncated JSON",
              "{\"events\":[{\"id\":\"d:abababab-0000-4000-8000-000000000002\","
              "\"date\":\"2026-12-15\",\"hh\":1" },
            { "bad event ownership prefix",
              "{\"events\":[{\"id\":\"x:abababab-0000-4000-8000-000000000002\","
              "\"date\":\"2026-12-15\",\"hh\":1,\"mm\":0,\"title\":\"X\","
              "\"priority\":1}]}" },
            { "bad event date",
              "{\"events\":[{\"id\":\"d:abababab-0000-4000-8000-000000000002\","
              "\"date\":\"2026-13-40\",\"hh\":1,\"mm\":0,\"title\":\"X\","
              "\"priority\":1}]}" },
            { "missing events field",
              "{\"note\":{\"x\":[1,2]}}" },
            { "unterminated array",
              "{\"events\":[}" },
        };
        int all_bad_dropped = 1;
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            /* Phase 1 — sync the GOOD bucket (v2) and let it land in
             * the cache. Phase 2 — the SAME row id arrives again as a
             * malformed rewrite (v3): fetched, decrypted, parse-FAILED
             * -> dropped whole. v5.8 §7 live-set semantics: the rewrite
             * session's marker CLEARED the cache first, and the bad row
             * never re-populates it, so the honest end state is the
             * bucket being ABSENT (the server's current row IS the bad
             * blob — the old merge-only "good version survives" is
             * superseded by mirror-the-manifest). (One sync cannot
             * carry both: the fake server is path-keyed, so it holds
             * exactly ONE envelope per id — which is also the real §9
             * server shape: one envelope per id, rewritten by ver.) */
            rows_reset();
            caches_reset();
            s_applied_rows = 0;
            row_add("cal:20261215", 2, 1,
                    "{\"events\":[{\"id\":\"d:abababab-0000-4000-8000-000000000001\","
                    "\"date\":\"2026-12-15\",\"hh\":9,\"mm\":30,"
                    "\"title\":\"Good\",\"priority\":1}]}");
            manifest_build(0);
            (void)run_sync_working_set();
            wire_drain(-1);
            rows_reset();
            row_add("cal:20261215", 3, 1, bad[i].pt);   /* same id, bad blob */
            manifest_build(0);
            (void)run_sync_working_set();
            wire_drain(-1);
            clock_cal_bucket_t b;
            /* the load-bearing invariant: the malformed variant must
             * NEVER land in the cache. The deterministic end state
             * under the session marker is "absent". */
            int absent = !bucket_find("cal:20261215", &b);
            int poisoned = !absent && b.count == 1 &&
                           strcmp(b.events[0].title, "X") == 0;
            /* the good sync applied the row; the malformed rewrite
             * must never apply — assert both invariants directly */
            if (poisoned || !absent || s_applied_rows < 1) {
                printf("  poison via: %s\n", bad[i].name);
                all_bad_dropped = 0;
            }
        }
        check(all_bad_dropped,
              "T13 malformed bucket variants dropped whole — the cache "
              "mirrors the manifest (absent), never the bad blob");

        /* unknown fields (incl. braces inside a string value) parse */
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        row_add("cal:20261216", 1, 1,
                "{\"events\":[{\"id\":\"d:abababab-0000-4000-8000-000000000003\","
                "\"date\":\"2026-12-16\",\"hh\":8,\"mm\":0,\"title\":\"Forward\","
                "\"priority\":2,\"future\":[1,{\"x\":2}],\"note\":\"s}tricky]\"}],"
                "\"future_field\":{\"deep\":[true,null]}}");
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        clock_cal_bucket_t fw;
        check(bucket_find("cal:20261216", &fw) && fw.count == 1 &&
              strcmp(fw.events[0].title, "Forward") == 0,
              "T13 unknown fields ignored (§5), incl. braces in strings");

        /* illegal manifest id: that row skipped, others fetched */
        rows_reset();
        caches_reset();
        row_add("todo:abababab-0000-4000-8000-000000000004", 1, 1,
                "{\"text\":\"Fine\",\"done\":false}");
        manifest_build(0);
        /* hand-craft a manifest with an uppercase/space id entry */
        {
            static char mf[512];
            int m = snprintf(mf, sizeof(mf),
                            "{\"rows\":[{\"id\":\"BAD id\",\"ver\":1,\"ep\":1},"
                            "%s]}", s_rows[0].mrow);
            size_t got = run_sync(mf, (size_t)m);
            wire_drain(-1);
            check(got == 1 && fake_http_total_gets() == 2 &&
                  todo_count() == 1,
                  "T13 illegal manifest id skipped; legal rows unaffected");
        }

        /* tampered ct: flip a byte inside the b64 */
        rows_reset();
        caches_reset();
        row_add("todo:abababab-0000-4000-8000-000000000005", 1, 1,
                "{\"text\":\"Tamper\",\"done\":false}");
        {
            char *ct_q = strstr(s_rows[0].env, "\"ct\":\"");
            assert(ct_q);
            ct_q += 6;
            ct_q[10] = (ct_q[10] == 'A') ? 'B' : 'A';   /* corrupt */
        }
        manifest_build(0);
        size_t got = run_sync_working_set();
        wire_drain(-1);
        check(got == 1 && todo_count() == 0,
              "T13 tampered ct tag-fails -> row dropped");

        /* oversized ct (decodes > 8 KiB) */
        rows_reset();
        caches_reset();
        {
            uint8_t big[9000];
            for (size_t i = 0; i < sizeof(big); i++) {
                big[i] = (uint8_t)(i * 31);
            }
            char cb64[32768];
            b64_encode(big, sizeof(big), cb64);
            static char env[40 * 1024];
            snprintf(env, sizeof(env),
                     "{\"id\":\"todo:abababab-0000-4000-8000-000000000006\","
                     "\"ver\":1,\"ep\":1,\"nonce\":\"AAAAAAAAAAAAAAAA\","
                     "\"ct\":\"%s\"}", cb64);
            fake_http_serve("/rows", 200, "{\"rows\":"
                           "[{\"id\":\"todo:abababab-0000-4000-8000-000000000006\","
                           "\"ver\":1,\"ep\":1}]}", 0);   /* replaced below */
            static char mf[256];
            snprintf(mf, sizeof(mf),
                     "{\"rows\":[{\"id\":\"todo:abababab-0000-4000-8000-"
                     "000000000006\",\"ver\":1,\"ep\":1}]}");
            fake_http_serve("/rows/todo:abababab-0000-4000-8000-000000000006",
                            200, env, strlen(env));
            fake_http_serve("/rows", 200, mf, strlen(mf));
            size_t g = sync_rows();
            wire_drain(-1);
            check(g == 1 && todo_count() == 0,
                  "T13 oversized ct dropped without poison");
        }
    }

    /* ============ T14: todo parse matrix + caps ======================== */
    {
        banner("T14 todo parse matrix + caps");
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        char id[80], pt[160];
        snprintf(id, sizeof(id), "todo:cdcdcdcd-0000-4000-8000-000000000001");
        snprintf(pt, sizeof(pt), "{\"text\":\"Defaults\",\"done\":false}");
        row_add(id, 1, 1, pt);   /* no done/done_at/pri: defaults */
        snprintf(id, sizeof(id), "todo:cdcdcdcd-0000-4000-8000-000000000002");
        snprintf(pt, sizeof(pt),
                 "{\"text\":\"Full\",\"done\":true,\"done_at\":1795000100,"
                 "\"pri\":9,\"x\":{\"y\":[1,2]}}");
        row_add(id, 1, 1, pt);
        snprintf(id, sizeof(id), "todo:cdcdcdcd-0000-4000-8000-000000000003");
        snprintf(pt, sizeof(pt), "{\"done\":true}");   /* no text: dropped */
        row_add(id, 1, 1, pt);
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        clock_todo_t t;
        int defaults_ok = todo_find_text("Defaults", &t) && !t.done &&
                          t.done_at == 0 && t.pri == 0;
        int full_ok = todo_find_text("Full", &t) && t.done &&
                      t.done_at == 1795000100 && t.pri == 9;
        check(defaults_ok && full_ok && todo_count() == 2,
              "T14 todo matrix: defaults, full row, missing-text rejected");

        /* cap 64: a 65th DISTINCT todo — all 64 cached rows are OPEN,
         * so nothing is rolled off to evict: still refused */
        rows_reset();
        for (int i = 0; i < 65; i++) {
            snprintf(id, sizeof(id), "todo:efefefef-0000-4000-8000-%012d", i);
            snprintf(pt, sizeof(pt), "{\"text\":\"C %d\",\"done\":false}", i);
            row_add(id, 1, 1, pt);
        }
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        check(todo_count() == 64 && !todo_find_text("C 64", &(clock_todo_t){0}),
              "T14 todo cache capped at 64 (§13) — no rolled-off row to "
              "evict, the 65th OPEN id is refused");

        /* cap 23: a 24th DISTINCT bucket-day — the window slid, so the
         * oldest cached bucket is the one the rotation DELETEd
         * server-side: evict it, keep the newest 23 (was: flat refusal
         * — the frozen-calendar P0) */
        rows_reset();
        caches_reset();
        for (int d = 1; d <= 24; d++) {
            snprintf(id, sizeof(id), "cal:202701%02d", d);
            snprintf(pt, sizeof(pt),
                     "{\"events\":[{\"id\":\"d:efefefef-0000-4000-8000-%08d\","
                     "\"date\":\"2027-01-%02d\",\"hh\":1,\"mm\":1,"
                     "\"title\":\"B\",\"priority\":1}]}", d, d);
            row_add(id, 1, 1, pt);
        }
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        check(bucket_count() == 23 &&
              !bucket_find("cal:20270101", &(clock_cal_bucket_t){0}) &&
              bucket_find("cal:20270124", &(clock_cal_bucket_t){0}),
              "T14 cal cache capped at 23 (§12) — the slide evicts the "
              "oldest bucket and keeps the NEWEST window");
    }

    /* ============ T15: last_fired survives a row refresh =============== */
    {
        banner("T15 last_fired preservation");
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        row_add("alm:abababab-0000-4000-8000-000000000001", 1, 1,
                "{\"kind\":\"weekly\",\"days\":127,\"hh\":7,\"mm\":0,"
                "\"label\":\"Keep\",\"enabled\":true,\"require_exit\":false}");
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        clock_row_cache_set_last_fired("alm:abababab-0000-4000-8000-000000000001",
                                       "2026-12-20");
        /* ver+1 refresh of the same row */
        rows_reset();
        row_add("alm:abababab-0000-4000-8000-000000000001", 2, 1,
                "{\"kind\":\"weekly\",\"days\":127,\"hh\":7,\"mm\":0,"
                "\"label\":\"Keep\",\"enabled\":true,\"require_exit\":false}");
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        clock_alarm_t a[CLOCK_ALARM_MAX];
        size_t an = clock_row_cache_alarms(a, CLOCK_ALARM_MAX);
        int kept = 0;
        for (size_t i = 0; i < an; i++) {
            if (strcmp(a[i].id, "alm:abababab-0000-4000-8000-000000000001") == 0) {
                kept = strncmp(a[i].last_fired_date, "2026-12-20", 10) == 0;
            }
        }
        check(kept, "T15 last_fired survives a row refresh (§11 merge)");
    }

    /* ============ T16: §7 live-set — DELETE stops rendering ========== */
    {
        banner("T16 manifest live-set (§7): DELETE + rotation");
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        char id[80], pt[256];
        /* 23 buckets [2026-12-01 .. 2026-12-23] + 5 todos, all live */
        for (int d = 1; d <= 23; d++) {
            snprintf(id, sizeof(id), "cal:202612%02d", d);
            snprintf(pt, sizeof(pt),
                     "{\"events\":[{\"id\":\"d:11111111-0000-4000-8000-%08d\","
                     "\"date\":\"2026-12-%02d\",\"hh\":7,\"mm\":30,"
                     "\"title\":\"Live %d\",\"priority\":1}]}", d, d, d);
            row_add(id, 1, 1, pt);
        }
        for (int i = 0; i < 5; i++) {
            snprintf(id, sizeof(id), "todo:22222222-0000-4000-8000-%08d", i);
            snprintf(pt, sizeof(pt), "{\"text\":\"T16 todo %d\",\"done\":false}", i);
            row_add(id, 1, 1, pt);
        }
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        check(bucket_count() == 23 && todo_count() == 5,
              "T16 fixture: 23 buckets + 5 todos live");
        check(bucket_find("cal:20261201", &(clock_cal_bucket_t){0}) &&
              day_events(2026, 12, 1) == 1,
              "T16 fixture: oldest bucket cached and renders");

        /* next day: the server DELETEs cal:20261201 (rotation) and
         * todo 1 (rolled off), rotates in cal:20261224 */
        rows_reset();
        for (int d = 2; d <= 23; d++) {
            snprintf(id, sizeof(id), "cal:202612%02d", d);
            snprintf(pt, sizeof(pt),
                     "{\"events\":[{\"id\":\"d:11111111-0000-4000-8000-%08d\","
                     "\"date\":\"2026-12-%02d\",\"hh\":7,\"mm\":30,"
                     "\"title\":\"Live %d\",\"priority\":1}]}", d, d, d);
            row_add(id, 1, 1, pt);
        }
        snprintf(pt, sizeof(pt),
                 "{\"events\":[{\"id\":\"d:11111111-0000-4000-8000-00000024\","
                 "\"date\":\"2026-12-24\",\"hh\":9,\"mm\":0,"
                 "\"title\":\"New day\",\"priority\":1}]}");
        row_add("cal:20261224", 1, 1, pt);
        for (int i = 0; i < 5; i++) {
            if (i == 1) {
                continue;   /* rolled off (DELETEd server-side) */
            }
            snprintf(id, sizeof(id), "todo:22222222-0000-4000-8000-%08d", i);
            snprintf(pt, sizeof(pt), "{\"text\":\"T16 todo %d\",\"done\":false}", i);
            row_add(id, 1, 1, pt);
        }
        manifest_build(0);
        (void)run_sync_working_set();
        /* the marker leads every sync burst — prove the wire shape */
        {
            bus_frame_t f;
            int used = bus_frame_parse(s_wire, s_wire_len, &f);
            assert(used > 0);
            check(f.type == BUS_T_ROWS_BATCH && f.len == 2 &&
                  f.body[0] == 0 && f.body[1] == 0,
                  "T16 the §7 session marker (count==0, 2-byte body) "
                  "leads the sync burst");
        }
        wire_drain(-1);
        check(!bucket_find("cal:20261201", &(clock_cal_bucket_t){0}) &&
              day_events(2026, 12, 1) == 0,
              "T16 DELETEd bucket removed from cache AND stops rendering (§7)");
        check(bucket_find("cal:20261224", &(clock_cal_bucket_t){0}) &&
              bucket_count() == 23,
              "T16 the rotation's new bucket caches — no 'cache full' "
              "refusal (§12 slide)");
        check(!todo_find_text("T16 todo 1", &(clock_todo_t){0}) &&
              todo_count() == 4,
              "T16 rolled-off (DELETEd) todo removed from cache (§13)");
        clock_cal_bucket_t nb;
        check(bucket_find("cal:20261224", &nb) && nb.count == 1 &&
              strcmp(nb.events[0].title, "New day") == 0,
              "T16 the new bucket's content is intact");
    }

    /* ============ T17: §12 window slide WITHOUT the marker ============ */
    {
        banner("T17 cal window slide at cap (direct merge, no marker)");
        caches_reset();
        char bid[16];
        clock_cal_bucket_t b;
        /* today = 2026-12-21; the honest window [today-1 .. today+21]
         * crosses New Year — the yyyymmdd compare must stay monotone */
        for (int d = -1; d <= 21; d++) {
            day_id(bid, sizeof(bid), 2026, 12, 21, d);
            b = mk_bucket(bid, "win");
            clock_row_cache_cal_merge(&b);
        }
        check(bucket_count() == 23,
              "T17 fixture: the 23-bucket window cached (today-1..today+21)");
        /* slide 1: rotation DELETEs today-1, adds today+22 */
        day_id(bid, sizeof(bid), 2026, 12, 21, 22);
        b = mk_bucket(bid, "new22");
        clock_row_cache_cal_merge(&b);
        check(bucket_count() == 23,
              "T17 slide keeps the cache at 23 (no refusal — the P0 fix)");
        char old1[16], old2[16];
        day_id(old1, sizeof(old1), 2026, 12, 21, -1);
        day_id(old2, sizeof(old2), 2026, 12, 21, 0);
        check(!bucket_find(old1, &(clock_cal_bucket_t){0}) &&
              bucket_find(bid, &(clock_cal_bucket_t){0}),
              "T17 oldest out-of-window bucket evicted, new in-window "
              "bucket accepted");
        /* slide 2 */
        day_id(bid, sizeof(bid), 2026, 12, 21, 23);
        b = mk_bucket(bid, "new23");
        clock_row_cache_cal_merge(&b);
        check(bucket_count() == 23 && !bucket_find(old2, &(clock_cal_bucket_t){0}) &&
              bucket_find(bid, &(clock_cal_bucket_t){0}),
              "T17 second slide evicts the next-oldest, keeps the newest");
        /* the render contract survives both slides: today+7 exact */
        check(day_events(2026, 12, 28) == 1,
              "T17 today+7 still renders exactly after two slides (§12)");
        /* an out-of-window OLD arrival (long-DELETEd day) is refused */
        day_id(bid, sizeof(bid), 2026, 12, 21, -10);
        b = mk_bucket(bid, "ghost");
        clock_row_cache_cal_merge(&b);
        check(!bucket_find(bid, &(clock_cal_bucket_t){0}) &&
              bucket_count() == 23,
              "T17 a long-DELETEd (out-of-window) bucket is still refused");
        /* re-delivery of an EXISTING id merges (replace, no growth) */
        day_id(bid, sizeof(bid), 2026, 12, 21, 5);
        b = mk_bucket(bid, "updated");
        clock_row_cache_cal_merge(&b);
        {
            clock_cal_bucket_t b;
            check(bucket_count() == 23 && bucket_find(bid, &b) &&
                  b.count == 1 && strcmp(b.events[0].title, "updated") == 0,
                  "T17 an existing id still merges by id (replace, no growth)");
        }
    }

    /* ============ T18: §13 roll-off eviction at cap 64 ================ */
    {
        banner("T18 todo roll-off eviction at cap (direct merge)");
        caches_reset();
        char id[48];
        clock_todo_t td;
        /* 60 open + 4 done with staggered done_at */
        for (int i = 0; i < 60; i++) {
            snprintf(id, sizeof(id), "todo:op000000-0000-4000-8000-%08d", i);
            td = mk_todo(id, "open", false, 0);
            clock_row_cache_todo_merge(&td);
        }
        for (int k = 0; k < 4; k++) {
            snprintf(id, sizeof(id), "todo:dn000000-0000-4000-8000-%08d", k);
            clock_todo_t dn = mk_todo(id, "done", true, (uint32_t)(100u + 100u * k));
            clock_row_cache_todo_merge(&dn);
        }
        check(todo_count() == 64, "T18 fixture: 64 todos (60 open + 4 done)");
        /* a NEW id at cap evicts the done todo with the SMALLEST
         * done_at — the most rolled-off row (§13) */
        clock_todo_t n1 = mk_todo("todo:new00000-0000-4000-8000-00000001",
                                  "newcomer", false, 0);
        clock_row_cache_todo_merge(&n1);
        {
            clock_todo_t t;
            check(todo_count() == 64 &&
                  !todo_find_id("todo:dn000000-0000-4000-8000-00000000", &t) &&
                  todo_find_id("todo:dn000000-0000-4000-8000-00000001", &t) &&
                  todo_find_id("todo:dn000000-0000-4000-8000-00000003", &t) &&
                  todo_find_id("todo:new00000-0000-4000-8000-00000001", &t),
                  "T18 the oldest rolled-off todo is evicted for the new id "
                  "(§13) — newer completions survive");
        }
        /* the remaining done rows evict in done_at order */
        clock_todo_t n2 = mk_todo("todo:new00000-0000-4000-8000-00000002", "n2", false, 0);
        clock_todo_t n3 = mk_todo("todo:new00000-0000-4000-8000-00000003", "n3", false, 0);
        clock_todo_t n4 = mk_todo("todo:new00000-0000-4000-8000-00000004", "n4", false, 0);
        clock_row_cache_todo_merge(&n2);
        clock_row_cache_todo_merge(&n3);
        clock_row_cache_todo_merge(&n4);
        check(todo_count() == 64 &&
              !todo_find_id("todo:dn000000-0000-4000-8000-00000001", &(clock_todo_t){0}) &&
              !todo_find_id("todo:dn000000-0000-4000-8000-00000002", &(clock_todo_t){0}) &&
              !todo_find_id("todo:dn000000-0000-4000-8000-00000003", &(clock_todo_t){0}),
              "T18 further new ids evict the remaining done rows in "
              "done_at order");
        /* all 64 now OPEN: nothing rolled off to evict -> refused */
        clock_todo_t n5 = mk_todo("todo:new00000-0000-4000-8000-00000005",
                                  "n5", false, 0);
        clock_row_cache_todo_merge(&n5);
        check(todo_count() == 64 &&
              !todo_find_id("todo:new00000-0000-4000-8000-00000005", &(clock_todo_t){0}),
              "T18 at cap with all rows OPEN there is nothing rolled off "
              "to evict — the new id is refused (no live row dropped)");
    }

    /* ============ T19: §5 unknown-field numbers ======================= */
    {
        banner("T19 unknown-field JSON numbers (skip_value, §5)");
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        char id[80];
        snprintf(id, sizeof(id), "todo:33333333-0000-4000-8000-%08d", 1);
        row_add(id, 1, 1, "{\"text\":\"F1\",\"zz\":1.5}");
        snprintf(id, sizeof(id), "todo:33333333-0000-4000-8000-%08d", 2);
        row_add(id, 1, 1, "{\"text\":\"F2\",\"zz\":2e3}");
        snprintf(id, sizeof(id), "todo:33333333-0000-4000-8000-%08d", 3);
        row_add(id, 1, 1, "{\"text\":\"F3\",\"zz\":-1.5E-3}");
        snprintf(id, sizeof(id), "todo:33333333-0000-4000-8000-%08d", 4);
        row_add(id, 1, 1,
                "{\"text\":\"F4\",\"zz\":[1.5,{\"w\":[2e3,-0.5E+2]}]}");
        snprintf(id, sizeof(id), "todo:33333333-0000-4000-8000-%08d", 5);
        row_add(id, 1, 1, "{\"zz\":1.5,\"text\":\"F5\",\"done\":false}");
        snprintf(id, sizeof(id), "todo:33333333-0000-4000-8000-%08d", 6);
        row_add(id, 1, 1,
                "{\"text\":\"F6\",\"huge\":123456789012345678901234567890}");
        snprintf(id, sizeof(id), "todo:33333333-0000-4000-8000-%08d", 7);
        row_add(id, 1, 1, "{\"text\":\"F7\",\"neg\":-42}");
        /* the same bug class on the other two parsers */
        row_add("alm:33333333-0000-4000-8000-000000000001", 1, 1,
                "{\"kind\":\"weekly\",\"days\":1,\"hh\":6,\"mm\":0,"
                "\"label\":\"A\",\"enabled\":true,\"meta\":0.5}");
        row_add("cal:20261218", 1, 1,
                "{\"events\":[{\"id\":\"d:33333333-0000-4000-8000-000000000002\","
                "\"date\":\"2026-12-18\",\"hh\":8,\"mm\":0,\"title\":\"C\","
                "\"priority\":2,\"w\":2e-2}]}");
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        {
            clock_todo_t t;
            check(todo_count() == 7 &&
                  todo_find_text("F1", &t) && todo_find_text("F2", &t) &&
                  todo_find_text("F3", &t) && todo_find_text("F4", &t) &&
                  todo_find_text("F5", &t) && todo_find_text("F6", &t) &&
                  todo_find_text("F7", &t),
                  "T19 unknown fields with 1.5 / 2e3 / -1.5E-3 / nested "
                  "floats ingest (§5; was: whole row dropped)");
        }
        check(alarm_count() == 1 &&
              bucket_find("cal:20261218", &(clock_cal_bucket_t){0}),
              "T19 the alarm and cal parsers take the same fixed skip "
              "(unknown float fields ignored)");

        /* strictness preserved: malformed numbers still drop the row */
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        snprintf(id, sizeof(id), "todo:4444aaaa-0000-4000-8000-%08d", 1);
        row_add(id, 1, 1, "{\"text\":\"OK\",\"done\":false}");
        snprintf(id, sizeof(id), "todo:4444aaaa-0000-4000-8000-%08d", 2);
        row_add(id, 1, 1, "{\"text\":\"P\",\"pri\":1.5}");      /* known field */
        snprintf(id, sizeof(id), "todo:4444aaaa-0000-4000-8000-%08d", 3);
        row_add(id, 1, 1, "{\"text\":\"Q\",\"zz\":1.}");        /* dangling dot */
        snprintf(id, sizeof(id), "todo:4444aaaa-0000-4000-8000-%08d", 4);
        row_add(id, 1, 1, "{\"text\":\"R\",\"zz\":1e}");        /* dangling exp */
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        check(todo_count() == 1 && todo_find_text("OK", &(clock_todo_t){0}),
              "T19 float in a KNOWN field and malformed number tokens "
              "still drop the row (§5 strict)");
    }

    /* ============ T20: done_at full u32 round-trip (P2-1) ============= */
    {
        banner("T20 done_at u32 fidelity");
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        char id[80], pt[128];
        snprintf(id, sizeof(id), "todo:5555aaaa-0000-4000-8000-%08d", 1);
        snprintf(pt, sizeof(pt),
                 "{\"text\":\"Max\",\"done\":true,\"done_at\":4294967295,"
                 "\"pri\":1}");
        row_add(id, 1, 1, pt);
        snprintf(id, sizeof(id), "todo:5555aaaa-0000-4000-8000-%08d", 2);
        snprintf(pt, sizeof(pt),
                 "{\"text\":\"Over2e9\",\"done\":true,\"done_at\":2000000001,"
                 "\"pri\":1}");
        row_add(id, 1, 1, pt);
        snprintf(id, sizeof(id), "todo:5555aaaa-0000-4000-8000-%08d", 3);
        snprintf(pt, sizeof(pt),
                 "{\"text\":\"TooBig\",\"done\":true,\"done_at\":4294967296,"
                 "\"pri\":1}");
        row_add(id, 1, 1, pt);
        snprintf(id, sizeof(id), "todo:5555aaaa-0000-4000-8000-%08d", 4);
        snprintf(pt, sizeof(pt),
                 "{\"text\":\"Neg\",\"done\":true,\"done_at\":-5,\"pri\":1}");
        row_add(id, 1, 1, pt);
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        clock_todo_t t;
        check(todo_find_text("Max", &t) && t.done_at == 4294967295u,
              "T20 done_at 4294967295 round-trips EXACT (was: saturated "
              "to 2000000000)");
        check(todo_find_text("Over2e9", &t) && t.done_at == 2000000001u,
              "T20 done_at 2000000001 round-trips exact (past the old "
              "read_int saturation)");
        check(!todo_find_text("TooBig", &(clock_todo_t){0}) &&
              !todo_find_text("Neg", &(clock_todo_t){0}) && todo_count() == 2,
              "T20 done_at above u32 / negative still rejected (§5 strict)");
    }

    /* ============ T21: net_task cadence on a virtual clock ============ */
    {
        banner("T21 net_task: association, 300 s cadence, SNTP duty");
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        row_add("todo:55555555-0000-4000-8000-000000000001", 1, 1,
                "{\"text\":\"Cadence\",\"done\":false}");
        manifest_build(0);
        fake_http_clear();
        for (int i = 0; i < s_rown; i++) {
            char path[96];
            row_path(path, sizeof(path), s_rows[i].id);
            fake_http_serve(path, 200, s_rows[i].env, strlen(s_rows[i].env));
        }
        fake_http_serve("/rows", 200, s_manifest, s_manifest_len);
        fake_http_serve("/config", 200, "{\"ep\":1}", strlen("{\"ep\":1}"));

        fake_time_enable();
        fake_sntp_init_calls = 0;
        fake_sntp_stop_calls = 0;
        fake_delay_calls = 0;
        s_net_down_reports = 0;
        check(net_client_start() == ESP_OK,
              "T21 fixture: net client started (event group up)");
        /* association: the got-IP handler sets the bit */
        xEventGroupSetBits(s_events, WIFI_CONNECTED_BIT);
        net_task_step();
        wire_drain(-1);
        check(fake_http_get_count("/config") == 1 &&
              fake_http_get_count("/rows") == 1,
              "T21 first online pass: /config (§3) + the sync");
        check(todo_count() == 1,
              "T21 the session's row reached the cache");
        check(fake_sntp_init_calls == 1,
              "T21 fresh boot: the weekly SNTP duty runs on the FIRST "
              "online pass (never-synced sentinel)");
        check(fake_delay_calls == 1 &&
              fake_last_delay_ticks == NET_SYNC_PERIOD_S * 1000 &&
              fake_time_now_us() == 300000000u,
              "T21 the pass ends in the 300 s sync delay");

        /* 300 s later, SAME association: the wait must not have eaten
         * the bit (the P1-2 regression — pre-fix this timed out after
         * 60 s, reported net down, and never synced again) */
        net_task_step();
        wire_drain(-1);
        check(fake_http_get_count("/config") == 2 &&
              fake_http_get_count("/rows") == 2,
              "T21 the 300 s sync cadence holds across the association "
              "lifetime");
        check(s_net_down_reports == 0,
              "T21 no NET_STATE(down) reported while associated (the old "
              "loop said 'net down' every 60 s)");
        check(fake_sntp_init_calls == 1,
              "T21 within 7 days the SNTP duty does not re-run");
        check(todo_count() == 1,
              "T21 re-sync is idempotent (replace-by-id, live-set)");
        check(fake_time_now_us() == 600000000u,
              "T21 the second pass also paced itself at 300 s");

        /* a virtual week passes mid-association */
        fake_time_advance_ms(7u * 24u * 3600u * 1000u);
        net_task_step();
        wire_drain(-1);
        check(fake_sntp_init_calls == 2,
              "T21 the weekly SNTP duty re-runs on the 300 s cadence "
              "(§11 'when online'), not once per association");

        /* dissociation: the handler clears the bit + reports down */
        wifi_event(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, NULL);
        check(s_net_down_reports == 1,
              "T21 STA_DISCONNECTED reports down and clears the "
              "association bit");
        uint64_t t_before = fake_time_now_us();
        net_task_step();
        check(fake_http_get_count("/config") == 3,
              "T21 no further sync while down");
        check(s_net_down_reports == 2,
              "T21 the 60 s down-heartbeat reports net down");
        check(fake_time_now_us() - t_before == 60000000u,
              "T21 the down wait timed out after exactly 60 s");
    }

    /* ============ T22: §10 replay predicate (wrap-safe) =============== */
    {
        banner("T22 ws stale-drop predicate (wrap-safe, §10)");
        uint32_t now = 4000000000u;   /* near the u32 wrap */
        check(ws_replay_ok(now - 60, now) == 1,
              "T22 in-window OLD ts passes");
        check(ws_replay_ok(now + 60, now) == 1,
              "T22 in-window FUTURE ts passes (P4 clock ahead of the "
              "engine — the old now-ts compare underflowed here)");
        check(ws_replay_ok(now - (WS_REPLAY_WINDOW_S + 1), now) == 0,
              "T22 stale ts (queued through an outage) is out of window");
        check(ws_replay_ok(now + (WS_REPLAY_WINDOW_S + 1), now) == 0,
              "T22 far-future ts is out of window too");
        /* document the old broken expression against the fixed one */
        check(now - (now + 60) > WS_REPLAY_WINDOW_S,
              "T22 the OLD `now - ts > window` underflowed for a future "
              "ts (wrap -> ~4.29e9)");
        {
            uint32_t ts = now + 60;
            check(!(ts && !ws_replay_ok(ts, now)),
                  "T22 the fixed ws_send_event rule SENDS an in-window "
                  "future event");
        }
        {
            uint32_t ts = now - (WS_REPLAY_WINDOW_S + 1);
            check(ts && !ws_replay_ok(ts, now),
                  "T22 the fixed ws_send_event rule still drops a stale "
                  "event");
        }
        /* a real sealed frame with a future in-window ts round-trips
         * through the actual crypto pipeline */
        {
            const char *evpt =
                "{\"event\":\"ring\","
                "\"alm\":\"alm:44444444-0000-4000-8000-000000000001\","
                "\"date\":\"2026-12-21\",\"occ\":\"0123456789abcdef\"}";
            uint8_t frame[5 + 12 + 256 + 16];
            size_t n = ws_frame_build(WS_KIND_EVENT, now + 60,
                                      (const uint8_t *)evpt, strlen(evpt),
                                      frame, sizeof(frame));
            check(n > 0, "T22 fixture: future-ts ring event sealed");
            ws_frame_t out;
            check(n > 0 && ws_frame_parse(frame, n, &out) == 0 &&
                  out.ts == now + 60 && ws_replay_ok(out.ts, now) == 1,
                  "T22 a future-ts event round-trips and passes the "
                  "wrap-safe window (the §10 nudge is not lost)");
        }
    }

    /* ============ T23: §6 64-char ids ride the whole chain (F6) ======== */
    {
        banner("T23: §6-legal 64-char id accepted end-to-end");
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        row_add("todo:66666666-0000-4000-8000-000000000001", 1, 1,
                "{\"text\":\"Legal\",\"done\":false}");
        /* a §6-legal 64-char id: charset [a-z0-9:-], 1..64 chars —
         * built char-by-char so the length cannot drift */
        char id64[80];
        memcpy(id64, "todo:", 5);
        memset(id64 + 5, 'b', 64 - 5);
        id64[64] = 0;
        assert(strlen(id64) == 64);
        row_add(id64, 1, 1, "{\"text\":\"Long id\",\"done\":false}");
        manifest_build(0);
        size_t got = run_sync_working_set();
        wire_drain(-1);
        char p64[96];
        snprintf(p64, sizeof(p64), "/rows/%s", id64);
        check(got == 2 && fake_http_get_count(p64) == 1,
              "T23 the 64-char id is fetched (F6: walk + envelope + bus "
              "chain widened to §6's 64)");
        check(todo_find_text("Legal", &(clock_todo_t){0}) &&
              todo_count() == 1,
              "T23 the §13-shaped row caches; the 64-char id (longer "
              "than §13's \"todo:{uuid4}\" = 41) is dropped at the "
              "namespace gate with a log — never silently truncated");
    }

    /* ============ T24: §9a R1 ver floor — stale replay ================ */
    {
        banner("T24 §9a R1 ver floor (stale envelope replay)");
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        row_add("todo:77777777-0000-4000-8000-000000000001", 2, 1,
                "{\"text\":\"Fresh v2\",\"done\":false}");
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        check(todo_find_text("Fresh v2", &(clock_todo_t){0}),
              "T24 fixture: v2 row cached");
        /* the server re-serves the OLD v1 envelope under a manifest
         * claiming v3 (fresher): fetch -> STALE -> one re-fetch ->
         * still stale -> cache keeps v2 (§9a R1 read-replay hole) */
        char env_v1[2048];
        {
            const char *id = s_rows[0].id;
            const char *pt = "{\"text\":\"Stale v1\",\"done\":false}";
            uint8_t aad[1 + 64 + 8];
            size_t idn = strlen(id);
            aad[0] = (uint8_t)idn;
            memcpy(aad + 1, id, idn);
            aad[1 + idn] = 0; aad[2 + idn] = 0; aad[3 + idn] = 0; aad[4 + idn] = 1;
            aad[5 + idn] = 0; aad[6 + idn] = 0; aad[7 + idn] = 0; aad[8 + idn] = 1;
            uint8_t nonce[12] = { 9 };
            uint8_t ct[256];
            size_t ct_len = aead_seal(nonce, aad, 9 + idn,
                                      (const uint8_t *)pt, strlen(pt), ct);
            char nb64[32], cb64[512];
            b64_encode(nonce, 12, nb64);
            b64_encode(ct, ct_len, cb64);
            snprintf(env_v1, sizeof(env_v1),
                     "{\"id\":\"%s\",\"ver\":1,\"ep\":1,\"nonce\":\"%s\","
                     "\"ct\":\"%s\"}", id, nb64, cb64);
        }
        char mf[512];
        int m = snprintf(mf, sizeof(mf),
                         "{\"rows\":[{\"id\":\"%s\",\"ver\":3,\"ep\":1}]}",
                         s_rows[0].id);
        fake_http_clear();
        char p0[96];
        row_path(p0, sizeof(p0), s_rows[0].id);
        fake_http_serve(p0, 200, env_v1, strlen(env_v1));
        fake_http_serve("/rows", 200, mf, (size_t)m);
        size_t got = sync_rows();
        wire_drain(-1);
        check(got == 2,
              "T24 a stale envelope is fetched, dropped by the floor, "
              "re-fetched ONCE (§9a R1: two GETs dispatched)");
        check(todo_find_text("Fresh v2", &(clock_todo_t){0}) &&
              !todo_find_text("Stale v1", &(clock_todo_t){0}),
              "T24 the read-replay is rejected: the cache keeps the "
              "newer v2 row (§9a R1)");
        /* P4-side floor (defense in depth): the re-emitted v2 row set
         * this session's floor — a direct bus frame at a LOWER ver
         * never replaces the cache */
        {
            const char *id = s_rows[0].id;
            const char *pt = "{\"text\":\"Bus replay\",\"done\":false}";
            uint8_t body[2 + sizeof(bus_row_hdr_t) + 64 + 256];
            size_t o = 0;
            uint16_t one = 1;
            body[o++] = one & 0xFF; body[o++] = one >> 8;
            bus_row_hdr_t h = { .id_len = (uint16_t)strlen(id),
                                .blob_len = (uint16_t)strlen(pt), .ver = 1 };
            memcpy(body + o, &h, sizeof(h)); o += sizeof(h);
            memcpy(body + o, id, h.id_len); o += h.id_len;
            memcpy(body + o, pt, h.blob_len); o += h.blob_len;
            check(!rows_batch_apply(body, (uint16_t)o) &&
                  !todo_find_text("Bus replay", &(clock_todo_t){0}) &&
                  todo_find_text("Fresh v2", &(clock_todo_t){0}),
                  "T24 P4-side floor: a bus row at ver < applied is "
                  "dropped, cache kept (defense in depth)");
        }
    }

    /* ============ T25: §9a R2 alarm delete propagation (F3) ========== */
    {
        banner("T25 alarm deletion propagates via the live set (§9a R2)");
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        row_add("alm:88888888-0000-4000-8000-000000000001", 1, 1,
                "{\"kind\":\"weekly\",\"days\":127,\"hh\":7,\"mm\":0,"
                "\"label\":\"Evicted\",\"enabled\":true,"
                "\"require_exit\":false}");
        row_add("alm:88888888-0000-4000-8000-000000000002", 1, 1,
                "{\"kind\":\"weekly\",\"days\":127,\"hh\":8,\"mm\":30,"
                "\"label\":\"Kept\",\"enabled\":true,"
                "\"require_exit\":false}");
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        check(alarm_count() == 2, "T25 fixture: 2 alarms cached");
        clock_row_cache_set_last_fired(
            "alm:88888888-0000-4000-8000-000000000001", "2026-12-20");
        /* the phone EVICTS alarm 1 (cap-12 eviction, §11): absent from
         * the next manifest. Session 2 delivers only alarm 2 — alarm 1
         * stays cached (L4: never transiently missing), and the marker
         * of session 3 sweeps it. */
        rows_reset();
        row_add("alm:88888888-0000-4000-8000-000000000002", 1, 1,
                "{\"kind\":\"weekly\",\"days\":127,\"hh\":8,\"mm\":30,"
                "\"label\":\"Kept\",\"enabled\":true,"
                "\"require_exit\":false}");
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        check(alarm_count() == 2,
              "T25 the deleted alarm stays cached through the session "
              "that observed the deletion (L4: no transient gap)");
        rows_reset();
        row_add("alm:88888888-0000-4000-8000-000000000002", 1, 1,
                "{\"kind\":\"weekly\",\"days\":127,\"hh\":8,\"mm\":30,"
                "\"label\":\"Kept\",\"enabled\":true,"
                "\"require_exit\":false}");
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        check(alarm_count() == 2,
              "T25 one missed delivery KEEPS the alarm (S51 two-miss "
              "rule: absence of delivery != proven absent)");
        {
            clock_alarm_t a = {0};
            check(alarm_find_label("Evicted", &a) && a.last_fired_date[0],
                  "T25 last_fired bookkeeping survives the miss "
                  "(§9a R2 — pinned per the S51 audit test-gap list)");
        }
        rows_reset();
        row_add("alm:88888888-0000-4000-8000-000000000002", 1, 1,
                "{\"kind\":\"weekly\",\"days\":127,\"hh\":8,\"mm\":30,"
                "\"label\":\"Kept\",\"enabled\":true,"
                "\"require_exit\":false}");
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        check(alarm_count() == 1 &&
              !alarm_find_label("Evicted", &(clock_alarm_t){0}) &&
              alarm_find_label("Kept", &(clock_alarm_t){0}),
              "T25 the phone-evicted alarm is swept after TWO "
              "consecutive missed sessions (§9a R2 + two-miss rule) — "
              "it no longer rings forever");
    }

    /* ============ T26: §9a R1 manifest rollback = ===================== */
    {
        banner("T26 manifest ver < cached (server inconsistency)");
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        row_add("todo:99999999-0000-4000-8000-000000000001", 5, 1,
                "{\"text\":\"v5 live\",\"done\":false}");
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        check(todo_find_text("v5 live", &(clock_todo_t){0}),
              "T26 fixture: v5 cached");
        /* the manifest rolls BACK to ver 2 (restore drill / rollback):
         * log + fetch ONCE; the envelope (also v2) hits the floor and
         * the cache keeps v5 — a stale server never wins. */
        char mf[512];
        int m = snprintf(mf, sizeof(mf),
                         "{\"rows\":[{\"id\":\"%s\",\"ver\":2,\"ep\":1}]}",
                         s_rows[0].id);
        fake_http_clear();
        char p0[96];
        row_path(p0, sizeof(p0), s_rows[0].id);
        /* the served envelope is a genuine v2 seal (floor rejects it) */
        {
            row_rec_t *r = &s_rows[0];
            const char *pt = "{\"text\":\"v2 rollback\",\"done\":false}";
            uint8_t aad[1 + 64 + 8];
            size_t idn = strlen(r->id);
            aad[0] = (uint8_t)idn;
            memcpy(aad + 1, r->id, idn);
            aad[1 + idn] = 0; aad[2 + idn] = 0; aad[3 + idn] = 0; aad[4 + idn] = 2;
            aad[5 + idn] = 0; aad[6 + idn] = 0; aad[7 + idn] = 0; aad[8 + idn] = 1;
            uint8_t nonce[12] = { 7 };
            uint8_t ct[256];
            size_t ct_len = aead_seal(nonce, aad, 9 + idn,
                                      (const uint8_t *)pt, strlen(pt), ct);
            char nb64[32], cb64[512];
            b64_encode(nonce, 12, nb64);
            b64_encode(ct, ct_len, cb64);
            snprintf(r->env, sizeof(r->env),
                     "{\"id\":\"%s\",\"ver\":2,\"ep\":1,\"nonce\":\"%s\","
                     "\"ct\":\"%s\"}", r->id, nb64, cb64);
        }
        fake_http_serve(p0, 200, s_rows[0].env, strlen(s_rows[0].env));
        fake_http_serve("/rows", 200, mf, (size_t)m);
        size_t got = sync_rows();
        wire_drain(-1);
        check(got == 2,
              "T26 a manifest ver BELOW the delivered ver is fetched "
              "once, re-fetched once after the floor drop (§9a R1)");
        check(todo_find_text("v5 live", &(clock_todo_t){0}) &&
              !todo_find_text("v2 rollback", &(clock_todo_t){0}),
              "T26 the rollback never replaces the cache (§9a R1: the "
              "reader keeps its newer state)");
    }

    /* ============ T27: delivered-row cache churn (wave-7 P2) ========= */
    {
        banner("T27 growth churn compacts, never wraps (wave-7 P2)");
        rows_reset();
        uint32_t w0 = net_rows_cache_wrap_count();
        uint32_t c0 = net_rows_cache_compact_count();
        /* Drive the cache the way net_task does — direct envelope
         * ingests (net_rows_ingest is the only rc_remember caller
         * path). Static working set: 24 rows x 512 B = 12,288 B. */
        char sid[80];
        char senv[2048];
        for (int i = 0; i < 24; i++) {
            uint8_t pt[512];
            for (int j = 0; j < 512; j++) {
                pt[j] = (uint8_t)('a' + (i + j) % 26);
            }
            snprintf(sid, sizeof(sid), "todo:churn-static-%02d", i);
            seal_env(sid, 1, 1, pt, 512, senv, sizeof(senv));
            assert(net_rows_ingest(senv, strlen(senv)) == NET_INGEST_APPLIED);
        }
        /* One row grows 24 versions straight: sizes 100 + 40*v B
         * (<= 1024 cache cap), each version a fresh append (growth
         * never fits the old slot) leaving the old bytes dead. Total
         * appended 13,440 B + the 12,288 B static set = 25,728 B
         * against the 24,576 B pool: the pool MUST fill mid-sequence —
         * the wave-6 bug reset it wholesale (burning the static set
         * with it); the wave-7 compact must reclaim the dead bytes
         * instead (live set peaks at 12,288 + 1,020 = 13,308 B). */
        const char *gid = "todo:churn-grow";
        for (int v = 0; v < 24; v++) {
            size_t sz = 100 + 40 * (size_t)v;
            uint8_t pt[1024];
            for (size_t j = 0; j < sz; j++) {
                pt[j] = (uint8_t)('A' + (v + j) % 26);
            }
            seal_env(gid, 1 + (uint32_t)v, 1, pt, sz, senv, sizeof(senv));
            assert(net_rows_ingest(senv, strlen(senv)) == NET_INGEST_APPLIED);
        }
        uint32_t wraps = net_rows_cache_wrap_count() - w0;
        uint32_t compacts = net_rows_cache_compact_count() - c0;
        check(wraps == 0,
              "T27 24 consecutive growth versions trigger ZERO pool "
              "wraps (was: every ~24 versions before the wave-7 fix)");
        check(compacts >= 1,
              "T27 the pool pressure was absorbed by compaction "
              "(dead bytes reclaimed)");
        bool statics_live = true;
        for (int i = 0; i < 24; i++) {
            snprintf(sid, sizeof(sid), "todo:churn-static-%02d", i);
            if (!net_rows_reemit_cached(sid)) {
                statics_live = false;
            }
        }
        check(statics_live,
              "T27 the static working set SURVIVED the churn (a wrap "
              "would have burned it into a full-refetch session)");
        check(net_rows_reemit_cached(gid),
              "T27 the growing row's final version is still cached");
        /* ...and its ver floor holds: a replay of v1 is refused. */
        {
            uint8_t pt[100];
            memset(pt, 'z', 100);
            seal_env(gid, 1, 1, pt, 100, senv, sizeof(senv));
            check(net_rows_ingest(senv, strlen(senv)) == NET_INGEST_STALE,
                  "T27 the grown row's ver floor rejects a v1 replay");
        }
    }

    /* ============ T28: S52 F1.2 malformed manifest ver ============== */
    {
        banner("T28 malformed manifest ver degrades to FETCH, never a miss");
        rows_reset();
        caches_reset();
        row_add("alm:99999999-0000-4000-8000-00000000000a", 1, 1,
                "{\"kind\":\"weekly\",\"days\":127,\"hh\":7,\"mm\":15,"
                "\"label\":\"BadVer\",\"enabled\":true,"
                "\"require_exit\":false}");
        /* session 1: healthy manifest caches the alarm */
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        check(alarm_count() == 1, "T28 fixture: alarm cached");
        /* two sessions whose manifest ver is garbage (exponent
         * notation + u32 overflow): the row is FETCHED (envelope ver
         * is strict) and delivered — the alarm must never be swept
         * (pre-fix: the skip path counted misses and swept it). */
        for (int round = 0; round < 2; round++) {
            s_manifest_len = (size_t)snprintf(s_manifest, sizeof(s_manifest),
                "{\"rows\":[{\"id\":\"alm:99999999-0000-4000-8000-00000000000a\","
                "\"ver\":%s}]}", round ? "99999999999" : "1e5");
            fake_http_serve("/rows/alm:99999999-0000-4000-8000-00000000000a",
                            200, s_rows[0].env, strlen(s_rows[0].env));
            (void)run_sync_working_set();
            wire_drain(-1);
        }
        check(alarm_count() == 1 &&
              alarm_find_label("BadVer", &(clock_alarm_t){0}),
              "T28 a malformed manifest ver NEVER sweeps the live "
              "alarm (S52 F1.2: fetch-instead-of-skip)");
    }

    /* ============ T29: S52 F1.1 multi-writer manifest > 12 ========== */
    {
        banner("T29 13-alarm manifest (two writers at cap) keeps the sweep alive");
        rows_reset();
        caches_reset();
        for (int i = 0; i < 13; i++) {
            char id[64], pt[160];
            snprintf(id, sizeof(id),
                     "alm:77777777-0000-4000-8000-%012d", i);
            snprintf(pt, sizeof(pt),
                     "{\"kind\":\"weekly\",\"days\":127,\"hh\":6,\"mm\":%d,"
                     "\"label\":\"W13-%d\",\"enabled\":true,"
                     "\"require_exit\":false}", i, i);
            row_add(id, 1, 1, pt);
        }
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        check(alarm_count() == CLOCK_ALARM_MAX,
              "T29 fixture: 13 delivered, 12 cached (display cap)");
        /* three sessions WITHOUT row 0 (a writer deleted it): the
         * marker of each sync sweeps against the PREVIOUS session's
         * seen set, so round 0 keeps (seen from the fixture session),
         * round 1 records the first miss, round 2 sweeps. The sweep
         * must still fire (pre-fix: 13 seen > 12-slot set = overflow
         * -> sweep permanently disabled). */
        for (int round = 0; round < 3; round++) {
            s_manifest_len = (size_t)snprintf(s_manifest, sizeof(s_manifest),
                "{\"rows\":[");
            for (int i = 1; i < 13; i++) {
                s_manifest_len += (size_t)snprintf(
                    s_manifest + s_manifest_len,
                    sizeof(s_manifest) - s_manifest_len, "%s%s",
                    i > 1 ? "," : "", s_rows[i].mrow);
            }
            s_manifest_len += (size_t)snprintf(
                s_manifest + s_manifest_len,
                sizeof(s_manifest) - s_manifest_len, "]}");
            (void)run_sync_working_set();
            wire_drain(-1);
        }
        check(alarm_count() == CLOCK_ALARM_MAX &&
              !alarm_find_label("W13-0", &(clock_alarm_t){0}) &&
              alarm_find_label("W13-12", &(clock_alarm_t){0}),
              "T29 a deleted alarm still sweeps under a 13-alarm "
              "manifest (S52 F1.1) — and the freed slot admits the "
              "previously over-cap 13th alarm");
    }

    /* ============ T30: S52 compaction (miss->deliver->miss) ======== */
    {
        banner("T30 a delivered id restarts its miss count");
        rows_reset();
        caches_reset();
        row_add("alm:66666666-0000-4000-8000-00000000000b", 1, 1,
                "{\"kind\":\"weekly\",\"days\":127,\"hh\":6,\"mm\":45,"
                "\"label\":\"Flap\",\"enabled\":true,"
                "\"require_exit\":false}");
        row_add("alm:66666666-0000-4000-8000-00000000000c", 1, 1,
                "{\"kind\":\"weekly\",\"days\":127,\"hh\":9,\"mm\":0,"
                "\"label\":\"Anchor\",\"enabled\":true,"
                "\"require_exit\":false}");
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        /* S1: both delivered (marker sees nothing cached yet). S2:
         * Flap absent (first miss recorded). S3: Flap DELIVERED again
         * — compaction must drop its missed entry. S4+S5: Flap absent
         * twice — the count must have RESTARTED: swept only at S5. */
        s_manifest_len = (size_t)snprintf(s_manifest, sizeof(s_manifest),
            "{\"rows\":[{\"id\":\"alm:66666666-0000-4000-8000-00000000000c\",\"ver\":1}]}");
        (void)run_sync_working_set();
        wire_drain(-1);   /* S2: Flap first miss */
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);   /* S3: Flap re-delivered -> compaction drops the miss */
        s_manifest_len = (size_t)snprintf(s_manifest, sizeof(s_manifest),
            "{\"rows\":[{\"id\":\"alm:66666666-0000-4000-8000-00000000000c\",\"ver\":1}]}");
        (void)run_sync_working_set();
        wire_drain(-1);   /* S4: Flap miss #1 (restarted) */
        check(alarm_count() == 2,
              "T30 after miss->deliver->ONE miss the alarm is KEPT "
              "(compaction restarted the count — a stale missed entry "
              "would have swept it here)");
        (void)run_sync_working_set();
        wire_drain(-1);   /* S5: marker sees S4's set -> miss #1 kept */
        check(alarm_count() == 2,
              "T30 one post-delivery miss KEEPS (count restarted at S5)");
        (void)run_sync_working_set();
        wire_drain(-1);   /* S6: marker sees S5's set -> miss #2 swept */
        check(alarm_count() == 1 &&
              !alarm_find_label("Flap", &(clock_alarm_t){0}) &&
              alarm_find_label("Anchor", &(clock_alarm_t){0}),
              "T30 the alarm sweeps only after TWO misses POST-delivery");
    }

    /* ============ T31: boot pre-seed of the alarm live set ========= */
    {
        banner("T31 boot pre-seed: first post-boot marker keeps the cache");
        /* fixture: a session delivering 2 alarms (NVS "cache" blob now
         * holds them — clock_row_cache_replace saves on every ingest) */
        rows_reset();
        caches_reset();
        s_applied_rows = 0;
        row_add("alm:bbbbbbbb-0000-4000-8000-000000000001", 1, 1,
                "{\"kind\":\"weekly\",\"days\":127,\"hh\":6,\"mm\":0,"
                "\"label\":\"BootA\",\"enabled\":true,"
                "\"require_exit\":false}");
        row_add("alm:bbbbbbbb-0000-4000-8000-000000000002", 1, 1,
                "{\"kind\":\"weekly\",\"days\":127,\"hh\":9,\"mm\":15,"
                "\"label\":\"BootB\",\"enabled\":true,"
                "\"require_exit\":false}");
        manifest_build(0);
        (void)run_sync_working_set();
        wire_drain(-1);
        check(alarm_count() == 2, "T31 fixture: 2 alarms cached");

        /* model the P4 REBOOT: the §9a bookkeeping statics die with
         * the process (clock_row_cache_seen_reset), NVS survives, and
         * boot runs the SAME restore path app_main calls — which
         * re-populates the cache AND pre-seeds the seen-set from the
         * restored rows, so the first post-boot marker cannot sweep
         * the whole cache before the walk re-establishes the live
         * set. caches_reset() is deliberately NOT used here: it would
         * save the emptied cache back to NVS, which a real reboot
         * (RAM lost, NVS intact) never does. */
        clock_row_cache_seen_reset();
        check(clock_row_cache_restore_nvs() == ESP_OK &&
              alarm_count() == 2,
              "T31 reboot: the NVS mirror restores the alarm cache");

        /* session 1 delivers NOTHING (empty manifest): with the
         * pre-seed every restored row counts as seen, so the marker
         * sweeps NOTHING (without the pre-seed this session would be
         * the first miss and the NEXT would already sweep). */
        rows_reset();
        manifest_build(0);   /* {"rows":[]} */
        (void)run_sync_working_set();
        wire_drain(-1);
        check(alarm_count() == 2,
              "T31 first post-boot marker sweeps NOTHING (pre-seed: "
              "restored rows were seen at boot)");

        /* session 2 still delivers nothing: FIRST miss — keep (S51
         * two-miss rule; this is the check the pre-seed deletion
         * fails, because session 1 would already have been the first
         * miss and this marker the sweeping second). */
        (void)run_sync_working_set();
        wire_drain(-1);
        check(alarm_count() == 2,
              "T31 second empty session: first miss KEEPS both (the "
              "pre-seed made session 1 a seen-session, not a miss)");

        /* session 3: SECOND miss — sweep (the honest S51 semantics;
         * the pre-seed defers, never prevents, a proven deletion). */
        (void)run_sync_working_set();
        wire_drain(-1);
        check(alarm_count() == 0,
              "T31 third empty session: second miss sweeps both");

        /* the sweep was persisted: a second reboot must not resurrect
         * them (session_begin saves the cache when it sweeps) */
        clock_row_cache_seen_reset();
        check(clock_row_cache_restore_nvs() == ESP_OK &&
              alarm_count() == 0,
              "T31 swept alarms stay swept across a second reboot "
              "(sweep persisted to NVS)");
    }

    /* ================= T32: seqlock two-writer hammer (P1) ========= */
    banner("T32 sensor snapshot: two concurrent writers, no torn reads");
    check(seqlock_hammer() == 0,
          "T32 no torn snapshot in the two-writer hammer "
          "(store + write_begin/commit from 2 pthreads, reader validates)");

    printf("\n%d checks, %d failures\n", s_checks, s_fails);
    if (s_fails == 0) {
        printf("NET INGEST SELFTEST PASSED\n");
    } else {
        printf("NET INGEST SELFTEST FAILED\n");
    }
    return s_fails == 0 ? 0 : 1;
}
