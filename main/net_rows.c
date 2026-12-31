/*
 * net_rows.c — envelope ingest + ROWS_BATCH assembly (§6, §9, §18.2-18.4):
 * base64-decode + AES-GCM decrypt, then batch plaintext rows onto the
 * bus for the P4. Also: /config ep ingest (the write authority), and the
 * cached AUTH_CLOCK bearer.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>
#include <mbedtls/base64.h>

#include "net_client.h"
#include "crypto_engine.h"
#include "bus_proto.h"
#include "bus_server.h"

static const char *TAG = "netrows";

/* ct b64 cap after decode. Deliberate 8 KiB bound (T2-honest
 * deviation from §6's ROW_CT_MAX 64 KiB): the biggest legal §12/§13
 * row is a 16-event calendar bucket at ~2 KiB, 8 KiB covers it 4x,
 * and the P4-side reassembly buffer (BUS_ROW_REASM_MAX, bus_proto.h)
 * matches this bound so a chunked row can never exceed what the P4
 * accepts. Rows above it are dropped with a log, never truncated. */
#define CT_MAX 8192

/* Row id charset (§6: "ASCII, 1..64 chars, charset [a-z0-9:-]") — an
 * id from the manifest/envelope is spliced into a URL and onto the
 * bus; anything outside the spec charset is refused, not forwarded.
 * (F6: was 63 — an off-by-one vs §6's 64-char ceiling; the plain
 * ROWS_BATCH budget math in send_row_to_p4 proves 64 fits.) */
static bool row_id_ok(const char *id)
{
    size_t n = strlen(id);
    if (n < 1 || n > 64) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == ':' || c == '-')) {
            return false;
        }
    }
    return true;
}

static uint8_t s_auth[32];
static bool s_auth_cached;

static void send_row_to_p4(const char *id, uint32_t ver, const uint8_t *pt,
                           size_t pt_len);   /* below, ROWS_BATCH assembly */

/* ---- bearer ------------------------------------------------------------ */

const uint8_t *net_rows_auth_clock(void)
{
    if (!s_auth_cached) {
        nvs_handle_t h = 0;
        if (nvs_open("clock", NVS_READONLY, &h) == ESP_OK) {
            size_t l = sizeof(s_auth);
            if (nvs_get_blob(h, "auth_clock", s_auth, &l) != ESP_OK || l != 32) {
                memset(s_auth, 0, sizeof(s_auth));
            }
            nvs_close(h);
        }
        s_auth_cached = true;
    }
    return s_auth;
}

bool net_rows_provisioned_auth(void);

void crypto_engine_auth_header(char *out, size_t cap)
{
    /* "Bearer <hex64>" of AUTH_CLOCK (spec §2/§4). */
    const uint8_t *tok = net_rows_auth_clock();
    const bool valid = net_rows_provisioned_auth();
    snprintf(out, cap, "Bearer ");
    if (!valid) {
        snprintf(out, cap, "Bearer none");
        return;
    }
    for (int i = 0; i < 32; i++) {
        snprintf(out + 7 + i * 2, 3, "%02x", tok[i]);
    }
}

bool net_rows_provisioned_auth(void)
{
    (void)net_rows_auth_clock();
    for (int i = 0; i < 32; i++) {
        if (s_auth[i] != 0) {
            return true;
        }
    }
    return false;
}

/* ---- b64 helpers (NULL-safe extraction) -------------------------------- */

static bool extract_b64_field(const char *env, const char *key, uint8_t *out,
                              size_t out_cap, size_t *out_len)
{
    char needle[8];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *k = strstr(env, needle);
    if (!k) {
        return false;
    }
    const char *q1 = strchr(k + strlen(needle), '"');
    if (!q1) {
        return false;
    }
    q1++;
    const char *q2 = strchr(q1, '"');
    if (!q2 || (size_t)(q2 - q1) >= CT_MAX) {
        return false;
    }
    size_t b64n = (size_t)(q2 - q1);
    size_t olen = 0;
    int rc = mbedtls_base64_decode(out, out_cap, &olen,
                                   (const uint8_t *)q1, b64n);
    if (rc != 0 || olen > out_cap) {
        return false;
    }
    *out_len = olen;
    return true;
}

/* Extract a JSON string field's value (envelope "id"). The first
 * occurrence wins: in a §6/§9 envelope the id field precedes the b64
 * blobs, so a "\"id\"" inside a later value cannot shadow it (and a
 * hostile server that tries only misdirects its own row — wrong AAD
 * -> tag fail -> drop, T2). */
static bool extract_str_field(const char *env, const char *key,
                              char *out, size_t cap)
{
    char needle[8];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *k = strstr(env, needle);
    if (!k) {
        return false;
    }
    const char *p = strchr(k + strlen(needle), ':');
    if (!p) {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    if (*p != '"') {
        return false;
    }
    const char *q1 = p + 1;
    const char *q2 = strchr(q1, '"');
    if (!q2 || (size_t)(q2 - q1) >= cap) {
        return false;
    }
    memcpy(out, q1, (size_t)(q2 - q1));
    out[q2 - q1] = 0;
    return true;
}

/* Extract a JSON unsigned numeric field (envelope "ver"/"ep", config
 * "ep"). Strict u32 SHAPE (§9a R4): every char from the value start to
 * its end must be a plain decimal digit — a leading '+', '-', space or
 * hex token is refused, not coerced (strtoul would happily accept all
 * of those, and on a 32-bit-ulong target "-1" wraps to a legal-looking
 * 0xFFFFFFFF). */
static bool extract_u32_field(const char *env, const char *key, uint32_t *out)
{
    char needle[8];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *k = strstr(env, needle);
    if (!k) {
        return false;
    }
    const char *p = strchr(k + strlen(needle), ':');
    if (!p) {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    const char *d = p;
    while (*d >= '0' && *d <= '9') {
        d++;
    }
    if (d == p) {
        return false;   /* no digits at all */
    }
    /* the number must END at a JSON boundary: more digits past a
     * non-digit would be malformed JSON, but a float ("1.5") or an
     * exponent would otherwise half-parse */
    if (*d != ',' && *d != '}' && *d != ' ' && *d != '\t' &&
        *d != '\n' && *d != '\r' && *d != 0) {
        return false;
    }
    /* manual u32 accumulate: rejects > 0xFFFFFFFF without ulong-width
     * games (strtoul's overflow clamp differs by platform) */
    uint32_t v = 0;
    for (const char *q = p; q < d; q++) {
        unsigned dv = (unsigned)(*q - '0');
        if (v > (0xFFFFFFFFu - dv) / 10u) {
            return false;   /* overflow */
        }
        v = v * 10u + dv;
    }
    *out = v;
    return true;
}

/* ---- engine delivered-row cache (§9a R1 ver floor + bandwidth skip) ----
 *
 * What the engine has already decrypted and delivered to the P4, keyed
 * by row id: the ver is the FLOOR (a later envelope at ver <= floor is
 * a replay/rollback and must never replace the cache), and the cached
 * plaintext lets a sync re-emit an UNCHANGED row (manifest ver equal)
 * onto the bus without a network GET — the bandwidth win the task's F1
 * asks for, implemented so the P4 (which clears its §12/§13 caches at
 * every session marker and re-populates from what follows) is never
 * starved: unchanged rows are re-DELIVERED every session, just not
 * re-FETCHED. A lost bus frame therefore still heals on the next sync
 * (the row re-emits from this cache), same as before.
 *
 * Bound: a pool of NET_ROW_POOL_SZ bytes + a fixed index. Rows whose
 * plaintext exceeds NET_ROW_PT_MAX (big §12 buckets) are simply not
 * cached (always fetched — honest degradation, logged once).
 *
 * Fragmentation (wave-7 P2 fix): an in-place refresh only happens when
 * the new plaintext FITS the old slot; a GROWING row is appended fresh
 * and the old slot's bytes go dead. Left alone, a row that grows every
 * version burns the whole pool in ~POOL/row-size versions and forced a
 * wholesale reset (one full-refetch session — the wave-6 audit's
 * churn finding). Since the wave-7 fix the dead bytes are reclaimed by
 * rc_compact() at the moment the pool would otherwise wrap: live
 * entries are rewritten to the pool start (indices fixed up), which
 * runs at most once per ~POOL/row-size growth-versions and costs one
 * bounded memmove pass inside net_task (rc_remember's only caller is
 * the net_task ingest path — never the bus rx task, and nothing else
 * touches the pool, so no locking is needed). Only when the LIVE
 * working set itself no longer fits does the cache still reset
 * wholesale (a genuinely over-cap working set: ~100 rows x ~1 KB —
 * one full-refetch session, logged once). RAM-only: an engine reboot
 * starts cold and re-fetches everything. */
#define NET_ROW_CACHE_ROWS 112   /* §7 working set ~100 + margin */
#define NET_ROW_PT_MAX     1024  /* rows above this: not cacheable */
#define NET_ROW_POOL_SZ    (24u * 1024u)

static struct {
    char     id[65];      /* §6 id, NUL-terminated */
    uint32_t ver;         /* delivered ver = the floor */
    uint16_t off, len;    /* plaintext slice in the pool */
} s_rc[NET_ROW_CACHE_ROWS];
static uint8_t s_rc_pool[NET_ROW_POOL_SZ];
static size_t s_rc_used;
/* Two INDEPENDENT once-latches (wave-7): the over-cap notice (a row
 * too big to cache — per-row degradation, DEBUG) and the pool-wrap
 * reset notice (a full-refetch session — INFO). The old shared latch
 * let whichever fired first silence the other. */
static bool s_rc_oversize_logged;
static bool s_rc_wrap_logged;
/* Diagnostics/test counters (monotonic, NOT cleared by
 * net_rows_cache_reset — tests read them as deltas): wholesale resets
 * and compaction passes since boot. */
static uint32_t s_rc_wraps;
static uint32_t s_rc_compacts;

uint32_t net_rows_cache_wrap_count(void)
{
    return s_rc_wraps;
}

uint32_t net_rows_cache_compact_count(void)
{
    return s_rc_compacts;
}

static int rc_find(const char *id)
{
    for (int i = 0; i < NET_ROW_CACHE_ROWS; i++) {
        if (s_rc[i].id[0] && strcmp(s_rc[i].id, id) == 0) {
            return i;
        }
    }
    return -1;
}

/* Rewrite every live entry to the pool start, fixing indices; returns
 * the live byte count (dead bytes — replaced-in-place tails and slots
 * orphaned by growth-appends — are reclaimed). Runs in the net_task
 * ingest path only, at most once per pool-wrap. */
static size_t rc_compact(void)
{
    size_t w = 0;
    for (int i = 0; i < NET_ROW_CACHE_ROWS; i++) {
        if (!s_rc[i].id[0]) {
            continue;
        }
        if (s_rc[i].off != w) {
            memmove(s_rc_pool + w, s_rc_pool + s_rc[i].off, s_rc[i].len);
            s_rc[i].off = (uint16_t)w;
        }
        w += s_rc[i].len;
    }
    s_rc_compacts++;
    ESP_LOGD(TAG, "delivered-row cache compacted: %u live bytes",
             (unsigned)w);
    return w;
}

/* Remember/refresh id -> {ver, plaintext}. Idempotent per id; an
 * in-place refresh happens only when the new plaintext FITS the old
 * slot (a larger one is appended fresh — growing in place would
 * overwrite a neighbour's pool bytes). */
static void rc_remember(const char *id, uint32_t ver, const uint8_t *pt,
                        size_t len)
{
    if (len > NET_ROW_PT_MAX) {
        if (!s_rc_oversize_logged) {
            s_rc_oversize_logged = true;
            ESP_LOGD(TAG, "row %s (%u B) over cache cap — always fetched",
                     id, (unsigned)len);
        }
        return;
    }
    int old = rc_find(id);
    if (old >= 0 && len <= s_rc[old].len) {
        s_rc[old].ver = ver;
        s_rc[old].len = (uint16_t)len;
        memcpy(s_rc_pool + s_rc[old].off, pt, len);
        return;
    }
    if (s_rc_used + len > NET_ROW_POOL_SZ) {
        /* pool exhausted: FIRST compact the dead bytes away (growth
         * churn is the normal cause); only a LIVE set that genuinely
         * no longer fits forces the wholesale reset below. */
        s_rc_used = rc_compact();
        if (s_rc_used + len > NET_ROW_POOL_SZ) {
            if (!s_rc_wrap_logged) {
                ESP_LOGI(TAG, "delivered-row cache pool wrapped (live set "
                         "over capacity) — next session re-fetches "
                         "everything");
            }
            s_rc_wrap_logged = true;
            s_rc_wraps++;
            memset(s_rc, 0, sizeof(s_rc));
            s_rc_used = 0;
            old = -1;
        }
    }
    int slot = -1;
    for (int k = 0; k < NET_ROW_CACHE_ROWS; k++) {
        if (!s_rc[k].id[0]) {
            slot = k;
            break;
        }
    }
    if (slot < 0) {
        return;   /* index full: row stays uncached (always fetched) */
    }
    strlcpy(s_rc[slot].id, id, sizeof(s_rc[slot].id));
    s_rc[slot].ver = ver;
    s_rc[slot].off = (uint16_t)s_rc_used;
    s_rc[slot].len = (uint16_t)len;
    memcpy(s_rc_pool + s_rc_used, pt, len);
    s_rc_used += len;
    if (old >= 0 && old != slot) {
        memset(&s_rc[old], 0, sizeof(s_rc[old]));   /* dead copy */
    }
}

/* §9a R1 manifest check + bandwidth skip, ONE row. Given the MANIFEST
 * ver for id:
 *   unknown here or mver > cached  -> NET_ROW_FETCH   (caller GETs)
 *   mver == cached                 -> NET_ROW_EMIT: the row is
 *                                     unchanged — re-emit the cached
 *                                     plaintext to the P4 here (no
 *                                     GET), floor unchanged
 *   mver < cached                  -> NET_ROW_FETCH: server is serving
 *                                     a manifest older than what it
 *                                     already gave us — inconsistent;
 *                                     the caller logs, fetches ONCE,
 *                                     and the envelope floor in
 *                                     net_rows_ingest keeps the cache
 *                                     if the envelope is stale too. */
net_row_live_t net_rows_row_live(const char *id, uint32_t mver)
{
    int i = rc_find(id);
    if (i < 0 || mver > s_rc[i].ver) {
        return NET_ROW_FETCH;
    }
    if (mver < s_rc[i].ver) {
        /* §9a R1: a manifest BELOW the ver this server already served
         * us is detectably inconsistent (rollback / restore drill). We
         * keep the cache (the envelope floor below enforces it) and
         * let the caller fetch ONCE so the inconsistency is observed,
         * not guessed at. */
        ESP_LOGW(TAG, "row %s: manifest ver %u < delivered %u "
                 "(server inconsistent, §9a R1) - one re-fetch",
                 id, (unsigned)mver, (unsigned)s_rc[i].ver);
        return NET_ROW_FETCH;
    }
    /* unchanged: re-deliver from the cache, no network round trip */
    send_row_to_p4(s_rc[i].id, s_rc[i].ver, s_rc_pool + s_rc[i].off,
                   s_rc[i].len);
    return NET_ROW_EMIT;
}

/* Test/hygiene hook: drop the delivered-row cache (cold engine). The
 * wrap/compact counters are deliberately NOT cleared: they are
 * monotonic diagnostics, and the selftest reads them as deltas around
 * a scenario. */
void net_rows_cache_reset(void)
{
    memset(s_rc, 0, sizeof(s_rc));
    s_rc_used = 0;
    s_rc_oversize_logged = false;
    s_rc_wrap_logged = false;
}

/* Re-emit the engine's cached copy of a row (§9a R1 keep-the-cache
 * paths): the row is LIVE in the manifest but this session could not
 * deliver fresh content (stale envelope served, or the GET failed) —
 * the P4's session-cleared §12/§13 caches must still receive our best
 * known plaintext (the last delivered one), never nothing. */
bool net_rows_reemit_cached(const char *id)
{
    int i = rc_find(id);
    if (i < 0) {
        return false;
    }
    send_row_to_p4(s_rc[i].id, s_rc[i].ver, s_rc_pool + s_rc[i].off,
                   s_rc[i].len);
    return true;
}

/* ---- ROWS_BATCH assembly ---------------------------------------------- */

/* Batch buffer: count(2) + up to 32 rows of {hdr(8) + id + blob}. Rows
 * are emitted per envelope immediately (small frames, no batching
 * complexity); the P4 applies them one by one. */
static void send_row_to_p4(const char *id, uint32_t ver, const uint8_t *pt, size_t pt_len)
{
    if (strlen(id) > BUS_ROW_ID_MAX) {
        ESP_LOGW(TAG, "row id too long (%u bytes) - dropped", (unsigned)strlen(id));
        return;
    }
    if (pt_len <= BUS_ROW_CHUNK_DATA_MAX) {
        /* Plain-frame budget (F6 recheck): body = count(2) + hdr(8) +
         * id(<=64) + blob(<=1018 — the branch condition), worst case
         * 1092 <= 1094 (the 1104-byte RX buffers minus the 10-byte
         * frame overhead); the frame total 1102 <= 1104. The old
         * "id > 62" cap came from budgeting a 1024-byte blob this
         * branch can never take (audit B4's arithmetic), not from the
         * §6 id law. */
        uint8_t frame[6 + 8 + 64 + 1024];
        size_t off = 0;
        uint16_t count = 1;
        frame[off++] = count & 0xFF;
        frame[off++] = count >> 8;
        bus_row_hdr_t h = {
            .id_len = (uint16_t)strlen(id),
            .blob_len = (uint16_t)pt_len,
            .ver = ver,
        };
        memcpy(frame + off, &h, sizeof(h));
        off += sizeof(h);
        memcpy(frame + off, id, h.id_len);
        off += h.id_len;
        memcpy(frame + off, pt, pt_len);
        off += pt_len;
        bus_server_rows_batch(frame, (uint16_t)off);
        return;
    }
    /* v5.7 chunked ROWS_BATCH (bus_proto.h): a legal 16-event §12
     * bucket is ~2028 B of plaintext — more than one frame carries.
     * The row rides as a sequence of ROWS_BATCH chunk frames; the P4
     * reassembles (rows_batch_apply). Only oversized rows pay this
     * path (efficiency law: every smaller row still uses the plain
     * single frame above). */
    uint16_t id_len = (uint16_t)strlen(id);
    uint16_t off = 0;
    while (off < pt_len) {
        uint16_t n = (pt_len - off > BUS_ROW_CHUNK_DATA_MAX)
                   ? BUS_ROW_CHUNK_DATA_MAX
                   : (uint16_t)(pt_len - off);
        uint8_t frame[2 + sizeof(bus_row_chunk_t) + 64 + BUS_ROW_CHUNK_DATA_MAX];
        size_t o = 0;
        frame[o++] = BUS_ROWS_CHUNK_FLAG & 0xFF;
        frame[o++] = BUS_ROWS_CHUNK_FLAG >> 8;
        bus_row_chunk_t h = {
            .id_len = id_len,
            .chunk_off = off,
            .blob_len = (uint16_t)pt_len,
            .ver = ver,
        };
        memcpy(frame + o, &h, sizeof(h));
        o += sizeof(h);
        memcpy(frame + o, id, id_len);
        o += id_len;
        memcpy(frame + o, pt + off, n);
        o += n;
        bus_server_rows_batch(frame, (uint16_t)o);
        off += n;
    }
    ESP_LOGI(TAG, "row %s chunked to P4 (%u bytes in %u frames)", id,
             (unsigned)pt_len,
             (unsigned)((pt_len + BUS_ROW_CHUNK_DATA_MAX - 1) / BUS_ROW_CHUNK_DATA_MAX));
}

int net_rows_ingest(const char *env, size_t len)
{
    (void)len;
    /* Envelope (§9): {"id","ver","ep","nonce"<b64>,"ct"<b64>}. ver/ep
     * are taken from the ENVELOPE, not the manifest walk — the fetched
     * envelope is the authority for its own AAD (u8(len(id))||id||
     * u32be(ver)||u32be(ep), §6); a manifest that disagrees with its
     * envelope only misdirects itself (tag fail -> drop, T2). */
    char id[65] = { 0 };
    uint32_t ver = 0, ep = 0;
    if (!extract_str_field(env, "id", id, sizeof(id)) || !row_id_ok(id)) {
        ESP_LOGW(TAG, "envelope: bad id field");
        return NET_INGEST_BAD;
    }
    if (!extract_u32_field(env, "ver", &ver) ||
        !extract_u32_field(env, "ep", &ep)) {
        ESP_LOGW(TAG, "row %s: bad ver/ep field", id);
        return NET_INGEST_BAD;
    }
    /* §9a R1 ver floor on arrival: an envelope at ver <= the ver we
     * already delivered for this id is a replay/rollback — it must not
     * replace the cache. Checked BEFORE the decrypt (the content is
     * irrelevant: it can never land). */
    int rc = rc_find(id);
    if (rc >= 0 && ver <= s_rc[rc].ver) {
        ESP_LOGW(TAG, "row %s v%u dropped (§9a R1: ver <= cached %u)",
                 id, (unsigned)ver, (unsigned)s_rc[rc].ver);
        return NET_INGEST_STALE;
    }
    uint8_t nonce[12], ct[CT_MAX];
    size_t nl = 0, cl = 0;
    if (!extract_b64_field(env, "nonce", nonce, sizeof(nonce), &nl) || nl != 12) {
        ESP_LOGW(TAG, "row %s: bad nonce field", id);
        return NET_INGEST_BAD;
    }
    if (!extract_b64_field(env, "ct", ct, sizeof(ct), &cl)) {
        ESP_LOGW(TAG, "row %s: bad/oversized ct field", id);
        return NET_INGEST_BAD;
    }
    static uint8_t pt[CT_MAX];
    size_t pl = 0;
    if (crypto_engine_row_decrypt(id, ver, ep, nonce, nl, ct, cl,
                                  pt, sizeof(pt), &pl) == ESP_OK) {
        ESP_LOGI(TAG, "row %s v%u ep%u decrypted (%u bytes)", id,
                 (unsigned)ver, (unsigned)ep, (unsigned)pl);
        send_row_to_p4(id, ver, pt, pl);
        rc_remember(id, ver, pt, pl);
        return NET_INGEST_APPLIED;
    }
    ESP_LOGW(TAG, "row %s dropped (tag fail or stale)", id);
    return NET_INGEST_BAD;
}

void net_config_ingest(const char *cfg, size_t len)
{
    (void)len;
    /* {"kdf":...,"salt":...,"wrapped":...,"ep":N,"ver":N} — take ep.
     *
     * §9a R4 (F8): the config body is unauthenticated clear text the
     * engine acts on, so the ep field is strictly shape-validated
     * (decimal u32, no strtoul coercion) and ep == 0 is REFUSED (spec
     * §2: "first value 1" — 0 is not a legal epoch; the engine keeps
     * its last-known-good epoch instead of acting on it). The other
     * clear fields are NOT consumed here at all: "salt"/"wrapped"
     * exist for the PHONE's unwrap path (§3/§8.2) — the engine holds
     * AES1 directly from §8.5 provisioning and never unwraps anything,
     * so no clear field other than ep is ever acted on by this chip
     * (the GCM-authenticated "otapub"/"ota_ver" extras are parsed in
     * ota_engine.c with their own strict-hex validation). */
    uint32_t ep = 0;
    if (!extract_u32_field(cfg, "ep", &ep)) {
        ESP_LOGW(TAG, "config: no well-formed \"ep\" field — ignored");
        return;
    }
    if (ep == 0) {
        ESP_LOGW(TAG, "config: ep=0 refused (§9a R4) — keeping ep");
        return;
    }
    extern void crypto_engine_set_epoch(uint32_t);
    crypto_engine_set_epoch(ep);
    /* Tell the P4 the epoch moved (CONFIG_VER). */
    bus_server_config_ver(ep);
    ESP_LOGI(TAG, "config: ep=%u", ep);
}
