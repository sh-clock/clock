/*
 * net_client.c — C61 network client (protocol v5.0, §18.2 duties):
 *   - WiFi station + TLS to the Cloudflare Worker
 *   - GET /config (every sync session), GET /rows, GET /rows/{id}
 *   - WS client + keepalive (ping 300s +-60s jitter)
 *   - SNTP weekly duty
 *   - backoff/reconnect 30s -> 600s jittered
 *   - bearer: AUTH_CLOCK (GET+WS class only — no write verbs)
 * The clock never writes rows (§0: "the clock's write surface is
 * EMPTY"). Rows are decrypted here and pushed to the P4 over the bus
 * as plaintext ROWS_BATCH (§18.3-18.4).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <string.h>
#include <stdlib.h>
#include <esp_log.h>
#include <esp_check.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <nvs.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <esp_crt_bundle.h>
#include <esp_random.h>
#include <esp_http_client.h>
#include <lwip/apps/sntp.h>

#include "net_client.h"
#include "crypto_engine.h"
#include "bus_server.h"
#include "engine.h"

#ifndef CLOCK_SERVER_URL_DEFAULT
#define CLOCK_SERVER_URL_DEFAULT "https://clock.example.workers.dev"
#endif

static const char *TAG = "net";

#define WIFI_CONNECTED_BIT BIT0
static EventGroupHandle_t s_events;

/* ---------------------------------------------------------------------- */

static void wifi_event(void *arg, esp_event_base_t base, int32_t id,
                       void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();   /* IDF does not auto-connect the station */
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        /* The bit mirrors the ASSOCIATION state (got-IP sets it,
         * disconnect clears it) — net_task's wait never clears it
         * itself, so the 300 s sync cadence holds for the whole
         * association lifetime instead of collapsing to one sync per
         * got-IP event (session-27 audit P1-2). */
        xEventGroupClearBits(s_events, WIFI_CONNECTED_BIT);
        bus_server_net_state(false, INT8_MIN);
        esp_wifi_connect();   // auto-reconnect, net loop applies backoff
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "got ip " IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(s_events, WIFI_CONNECTED_BIT);
    }
}

static esp_err_t wifi_start(void)
{
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "loop");
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t w = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&w), TAG, "wifi init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "sta");

    /* Credentials: NVS "clock/wifi_ssid" + "clock/wifi_pass". The
     * v5.2 X25519 pairing delivers the sync keys, NOT the WiFi
     * credentials — those arrive at pairing via the v5.3 SETUP_REQUEST
     * TLVs (see setup_channel.c). */
    nvs_handle_t h;
    if (nvs_open("clock", NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGW(TAG, "no wifi creds in NVS — engine offline until provisioned");
        return ESP_OK;   /* nothing was opened: nothing to close */
    }
    char ssid[33] = { 0 }, pass[65] = { 0 };
    /* nvs_get_str needs the FULL buffer size (incl. NUL): an
     * exactly-32-char SSID / 64-char pass otherwise fails with
     * INVALID_LENGTH and the engine stays silently offline. */
    size_t l = sizeof(ssid);
    nvs_get_str(h, "wifi_ssid", ssid, &l);
    l = sizeof(pass);
    nvs_get_str(h, "wifi_pass", pass, &l);
    nvs_close(h);
    if (!ssid[0]) {
        return ESP_OK;
    }
    wifi_config_t cfg = { 0 };
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password));
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &cfg), TAG, "cfg");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start");
    return ESP_OK;
}

/* ---- HTTP GETs (AUTH_CLOCK bearer; silent-drop aware) ----------------- */

esp_err_t net_get(const char *path, char *buf, size_t cap, size_t *out_len)
{
    char url[256];
    snprintf(url, sizeof(url), "%s%s", CLOCK_SERVER_URL_DEFAULT, path);

    char auth[128];
    extern void crypto_engine_auth_header(char *out, size_t cap);   // net_auth.c
    crypto_engine_auth_header(auth, sizeof(auth));

    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
        .buffer_size = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        return ESP_FAIL;
    }
    esp_http_client_set_header(c, "Authorization", auth);
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(c);
        return err;
    }
    int64_t len = esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        /* 404 empty = silent drop (unauth'd/bad token). Client logic
         * treats non-200 as retryable with backoff. */
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        ESP_LOGW(TAG, "GET %s -> %d", path, status);
        return ESP_ERR_INVALID_STATE;
    }
    /* Read the whole body in a loop: single reads truncate on any
     * body larger than one TCP segment / internal buffer (audit #6). */
    size_t got = 0;
    while (got < cap - 1) {
        int r = esp_http_client_read(c, buf + got, (int)(cap - 1 - got));
        if (r <= 0) {
            break;
        }
        got += (size_t)r;
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    buf[got] = 0;
    *out_len = got;
    return got > 0 ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

/* ---- /rows manifest walk (pure; host-tested by scripts/net_selftest) ----
 *
 * Manifest shape (§9): {"rows":[{"id":"...","ver":N,"ep":N},...]}.
 * The walk below is deliberately field-order-robust: each row is
 * parsed as a bounded {} object (its id extracted from within its own
 * braces), so "ver"/"ep" tokens of neighbouring rows can never bleed
 * into a row's parse. ver/ep are NOT taken from the manifest at all —
 * the fetched envelope carries its own (§9) and net_rows.c uses those
 * (the envelope is the AAD authority, §6).
 *
 * Two passes: the array is validated COMPLETE before any row is
 * fetched (a manifest whose "rows" array has no closing ']' is a
 * truncated read — §7's full working set is ~5.9 KB, so a read that
 * stops mid-array means the buffer is smaller than the server's
 * manifest). A truncated manifest is logged and retried on the next
 * sync cycle; a prefix of it is never silently ingested. */

/* Largest manifest we buffer: §7's working set is ~100 rows. A
 * worst-case row entry (64-char id + 10-digit ver + 10-digit ep +
 * JSON punctuation) is ~107 B, so 100 rows measure ~10.7 KB; 16 KB
 * covers that with ~50% margin. A server exceeding it fails the
 * completeness check below (honest log + retry), never a prefix. */
#define MANIFEST_MAX 16384

static bool is_ws(char c)
{
    return c == ' ' || c == '\n' || c == '\r' || c == '\t';
}

/* Given s[open] == '[' or '{': return the offset of the MATCHING
 * closer, honouring JSON strings (with escapes) and nested
 * containers; (size_t)-1 if the container is unterminated before
 * end (truncated). */
static size_t json_container_end(const char *s, size_t end, size_t open)
{
    char want;
    char open_c = s[open];
    int depth = 1;
    bool in_str = false;
    size_t i = open + 1;
    want = (open_c == '[') ? ']' : '}';
    if (open_c != '[' && open_c != '{') {
        return (size_t)-1;
    }
    while (i < end) {
        char c = s[i];
        if (in_str) {
            if (c == '\\' && i + 1 < end) {
                i += 2;   /* escaped char: skip both */
                continue;
            }
            if (c == '"') {
                in_str = false;
            }
        } else {
            if (c == '"') {
                in_str = true;
            } else if (c == '[' || c == '{') {
                depth++;
            } else if (c == ']' || c == '}') {
                depth--;
                if (depth == 0) {
                    return (c == want) ? i : (size_t)-1;
                }
            }
        }
        i++;
    }
    return (size_t)-1;   /* ran off the end: unterminated */
}

/* Extract the "id" (required) and "ver" (optional, §9 manifest) values
 * from ONE bounded row object s[open..close) (open at '{', close at
 * its '}'): a proper key/value walk, immune to field order and to
 * "id"-shaped text inside other values (the value of a string field
 * cannot contain an unescaped quote, so a key token can only be a
 * key). MANIFEST_NO_ID: no well-formed id (skip the row).
 * MANIFEST_BAD_VER: the id is usable but the ver is malformed — the
 * caller MUST fetch the row and let the strict envelope ver decide
 * (never a miss, S52 F1.2). MANIFEST_OK: *ver_out and *have_ver report
 * the manifest ver when present (F1/§9a R1: it feeds the
 * skip-if-unchanged check; a row without a ver is simply fetched). */
typedef enum {
    MANIFEST_NO_ID = 0,
    MANIFEST_OK = 1,
    MANIFEST_BAD_VER = 2,
} manifest_parse_t;

static manifest_parse_t manifest_row_parse(const char *s, size_t open, size_t close,
                               char *id_out /* 65 bytes */,
                               uint32_t *ver_out, bool *have_ver)
{
    size_t i = open + 1;
    bool have_id = false;
    while (i < close) {
        /* key */
        while (i < close && is_ws(s[i])) {
            i++;
        }
        if (i >= close || s[i] != '"') {
            return MANIFEST_NO_ID;
        }
        i++;
        size_t ks = i;
        while (i < close && s[i] != '"') {
            i++;
        }
        if (i >= close) {
            return MANIFEST_NO_ID;
        }
        char key[16] = { 0 };
        size_t kn = i - ks;
        if (kn >= sizeof(key)) {
            kn = sizeof(key) - 1;   /* keys are short: "id"/"ver"/"ep" */
        }
        memcpy(key, s + ks, kn);
        i++;   /* closing quote */
        while (i < close && is_ws(s[i])) {
            i++;
        }
        if (i >= close || s[i] != ':') {
            return MANIFEST_NO_ID;
        }
        i++;
        while (i < close && is_ws(s[i])) {
            i++;
        }
        if (i >= close) {
            return MANIFEST_NO_ID;
        }
        if (strcmp(key, "id") == 0 && s[i] == '"') {
            i++;
            size_t vs = i;
            while (i < close && s[i] != '"') {
                i++;
            }
            if (i >= close) {
                return MANIFEST_NO_ID;
            }
            size_t vn = i - vs;
            if (vn < 1 || vn > 64) {   /* §6: 1..64 (F6) */
                return MANIFEST_NO_ID;
            }
            memcpy(id_out, s + vs, vn);
            id_out[vn] = 0;
            have_id = true;
            i++;   /* past the closing quote: the value-skip below must
                    * not mistake it for an opening one */
        } else if (strcmp(key, "ver") == 0 && s[i] >= '0' && s[i] <= '9') {
            /* strict u32 (S51 audit P2 + S52 F1.3): a manifest ver that
             * overflows u32, is fractional, or carries exponent
             * notation ("1e5" — the digits stop at 'e' and the old
             * code pinned ver=1) is malformed. Return PARSE_BAD_VER so
             * the caller FETCHES the row: the envelope's own ver parse
             * (extract_u32_field) is strict and applies the floor — a
             * garbage manifest ver must degrade to a fetch, never to a
             * skip (S52 F1.2: the skip path counted a miss and could
             * sweep a LIVE alarm after two sessions). */
            uint64_t v = 0;
            while (i < close && s[i] >= '0' && s[i] <= '9') {
                v = v * 10u + (uint64_t)(s[i] - '0');
                if (v > 0xFFFFFFFFull) {
                    return MANIFEST_BAD_VER;
                }
                i++;
            }
            if (i >= close || (s[i] != ',' && s[i] != '}' && !is_ws(s[i]))) {
                return MANIFEST_BAD_VER;  /* ".5" / "e5" / garbage tail */
            }
            *ver_out = (uint32_t)v;
            *have_ver = true;
        }
        /* skip this key's value: string / container / number-literal */
        if (s[i] == '"') {
            i++;
            while (i < close && s[i] != '"') {
                if (s[i] == '\\' && i + 1 < close) {
                    i++;
                }
                i++;
            }
            if (i >= close) {
                return MANIFEST_NO_ID;
            }
            i++;
        } else if (s[i] == '[' || s[i] == '{') {
            size_t e = json_container_end(s, close, i);
            if (e == (size_t)-1) {
                return MANIFEST_NO_ID;
            }
            i = e + 1;
        } else {
            while (i < close && s[i] != ',' && s[i] != '}') {
                i++;
            }
        }
        /* comma or object end */
        while (i < close && is_ws(s[i])) {
            i++;
        }
        if (i < close && s[i] == ',') {
            i++;
            continue;
        }
        break;
    }
    return have_id ? MANIFEST_OK : MANIFEST_NO_ID;
}

/* §6 id charset: [a-z0-9:-], 1..64 chars — the id is spliced into a
 * URL; anything else is refused (audit P2 #14; F6: 64, not 63). */
static bool manifest_id_ok(const char *id)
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

/* Parse /rows manifest: {"rows":[{"id":"...","ver":N,"ep":N},...]} and
 * fetch each envelope; decrypt; batch to the P4. Returns the number of
 * envelope GETs dispatched. */
static size_t sync_rows(void)
{
    static char manifest[MANIFEST_MAX];
    size_t len = 0;
    if (net_get("/rows", manifest, sizeof(manifest) - 1, &len) != ESP_OK) {
        return 0;
    }
    char *rows_k = strstr(manifest, "\"rows\"");
    if (!rows_k) {
        ESP_LOGW(TAG, "rows manifest has no \"rows\" array");
        return 0;
    }
    char *lb = strchr(rows_k, '[');
    if (!lb) {
        ESP_LOGW(TAG, "rows manifest: \"rows\" is not an array");
        return 0;
    }
    /* PASS 1 — completeness: the rows array must close inside the
     * buffer. A missing ']' means the read was truncated mid-array
     * (buffer < manifest): log + retry next sync cycle; ingesting
     * the parsed prefix would silently hide every row beyond the cut. */
    size_t lb_i = (size_t)(lb - manifest);
    size_t arr_end = json_container_end(manifest, len, lb_i);
    if (arr_end == (size_t)-1) {
        ESP_LOGW(TAG, "rows manifest truncated at %u bytes (no closing ']') "
                 "- not ingested, retry next sync", (unsigned)len);
        return 0;
    }

    /* PASS 1.5 — §7 live-set marker: the completeness gate above just
     * proved this manifest IS the full live set, so tell the P4 a
     * fresh reader session begins NOW. The marker is a plain
     * ROWS_BATCH with count == 0 (body exactly 2 bytes): the P4
     * clears its §12/§13 caches (rows_batch_apply ->
     * clock_row_cache_session_begin) and the rows fetched below
     * re-populate them — a row the server DELETEd (§9 rotation /
     * roll-off) is absent here and therefore stops rendering.
     * Wire-compatible with older P4s (a count of 0 applies no rows).
     * NOT sent when the gate fails: a truncated/oversized manifest
     * must leave the previous session's cache untouched. */
    {
        uint8_t marker[2] = { 0, 0 };
        bus_server_rows_batch(marker, sizeof(marker));
    }

    /* PASS 2 — walk the row objects and fetch each one's envelope.
     * §9a R1 (F1): the manifest's ver is consulted BEFORE the GET —
     * a row whose ver equals the ver already delivered is re-EMITTED
     * from the engine's delivered-row cache (net_rows_row_live) with
     * no network round trip; a manifest ver BELOW the delivered one is
     * a server inconsistency (log + fetch once — the envelope floor in
     * net_rows_ingest then keeps the cache if the envelope is stale
     * too); above it (or unknown) the envelope is fetched. A fetched
     * envelope that arrives STALE (ver <= delivered) is re-fetched
     * ONCE (R1: "drop + re-fetch once"), and a second stale serving is
     * logged as the detectable inconsistency it is — cache kept. */
    size_t p = lb_i + 1;
    size_t fetched = 0, skipped = 0, reemitted = 0;
    while (1) {
        while (p < arr_end && is_ws(manifest[p])) {
            p++;
        }
        if (p >= arr_end) {
            break;   /* end of array (']' at arr_end) */
        }
        if (manifest[p] != '{') {
            ESP_LOGW(TAG, "manifest: garbage at row %u - stopping", (unsigned)fetched);
            break;
        }
        size_t row_end = json_container_end(manifest, arr_end, p);
        if (row_end == (size_t)-1) {
            /* cannot happen after PASS 1 (array validated); defensive */
            break;
        }
        char id[65];
        uint32_t mver = 0;
        bool have_ver = false;
        manifest_parse_t mp = manifest_row_parse(manifest, p, row_end, id,
                                                 &mver, &have_ver);
        if (mp == MANIFEST_BAD_VER) {
            /* S52 F1.2: a malformed manifest ver is NOT a miss — the
             * row is fetched and the strict ENVELOPE ver decides. (The
             * old skip path counted a miss and, after two sessions,
             * swept a LIVE alarm — the exact P1 the two-miss rule
             * exists to prevent.) */
            ESP_LOGW(TAG, "manifest: malformed ver for %s - fetching", id);
        }
        if ((mp == MANIFEST_NO_ID) || !manifest_id_ok(id)) {
            ESP_LOGW(TAG, "manifest: bad row id (row %u) - skipped",
                     (unsigned)fetched);
            skipped++;
        } else {
            bool need_get = true;
            if (have_ver && mp == MANIFEST_OK &&
                net_rows_row_live(id, mver) == NET_ROW_EMIT) {
                need_get = false;   /* unchanged: re-emitted from cache */
                reemitted++;
            }
            if (need_get) {
                static char env[8192];
                char path[80];
                snprintf(path, sizeof(path), "/rows/%s", id);
                int tries = 2;   /* R1: one re-fetch after a stale drop */
                while (tries-- > 0) {
                    size_t elen = 0;
                    if (net_get(path, env, sizeof(env) - 1, &elen) != ESP_OK) {
                        ESP_LOGW(TAG, "row %s fetch failed - will retry next sync", id);
                        skipped++;
                        /* the P4's session-cleared caches still get our
                         * best known content (§9a R1/R3), never nothing */
                        (void)net_rows_reemit_cached(id);
                        break;
                    }
                    fetched++;   /* a GET was dispatched and served */
                    int st = net_rows_ingest(env, elen);
                    if (st == NET_INGEST_STALE && tries > 0) {
                        ESP_LOGW(TAG, "row %s served stale (§9a R1) - one re-fetch",
                                 id);
                        continue;
                    }
                    if (st == NET_INGEST_STALE) {
                        ESP_LOGW(TAG, "row %s still stale - server inconsistent, "
                                 "cache kept (§9a R1)", id);
                        /* same: keep the P4's copy alive across the
                         * session marker that already cleared it */
                        (void)net_rows_reemit_cached(id);
                    }
                    break;
                }
            }
        }
        p = row_end + 1;
        while (p < arr_end && is_ws(manifest[p])) {
            p++;
        }
        if (p < arr_end && manifest[p] == ',') {
            p++;
            continue;
        }
        break;   /* ']' or garbage — either way the loop top decides */
    }
    ESP_LOGI(TAG, "rows sync: %u fetched, %u re-emitted unchanged, %u skipped",
             (unsigned)fetched, (unsigned)reemitted, (unsigned)skipped);
    return fetched;
}

/* Radios suspend (night modes): the bus server relays the app mode. */
void net_client_set_radios(bool on)
{
    static bool s_on = true;
    if (on != s_on) {
        s_on = on;
        if (on) {
            esp_wifi_start();
        } else {
            esp_wifi_stop();
        }
        ESP_LOGI(TAG, "engine radios %s", on ? "resumed" : "suspended");
    }
}

/* Radios suspend (night modes): the bus server relays the app mode. */

#define NET_SYNC_PERIOD_S 300   /* 5 min cadence: no 30s request storm */

/* One pass of the net loop. Factored out of net_task (and out of the
 * `while (1)` shell) so the host selftest — which links this file as a
 * single TU and cannot run a FreeRTOS task — can step the loop with a
 * VIRTUAL clock (scripts/net_selftest: association -> sync -> 300 s ->
 * sync again, the P1-2 cadence regression).
 *
 * WIFI_CONNECTED_BIT is a LEVEL, not a one-shot: the wait does NOT
 * clear it on exit (pdFALSE), got-IP sets it and STA_DISCONNECTED
 * clears it. The old pdTRUE clear-on-exit consumed the bit on the
 * first pass, so every later wait timed out after 60 s, reported
 * NET_STATE(down) to the P4 while actually associated, and /config +
 * sync_rows + the weekly SNTP duty only ever ran again on a NEW
 * got-IP — once per association instead of the 300 s cadence
 * (session-27 audit P1-2). With the bit held, the wait returns
 * immediately while associated (the 300 s vTaskDelay below paces the
 * cadence) and the 60 s timeout is the true-down heartbeat. */
static void net_task_step(void)
{
    static int backoff_s = 30;
    EventBits_t bits = xEventGroupWaitBits(s_events, WIFI_CONNECTED_BIT,
                                           pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(60000));
    if (!(bits & WIFI_CONNECTED_BIT)) {
        bus_server_net_state(false, INT8_MIN);   /* still down: 60 s heartbeat */
        return;
    }
    /* Connected: refresh /config (every sync session, §3). */
    static char cfg[2048];
    size_t clen = 0;
    if (net_get("/config", cfg, sizeof(cfg) - 1, &clen) == ESP_OK) {
        extern void net_config_ingest(const char *cfg, size_t len);
        net_config_ingest(cfg, clen);
        /* v5.4: the same /config body may carry OTA material
         * ("otapub" hex key from the phone app, "ota_ver" offer);
         * ota_engine.c relays it to the P4 over the bus. */
        extern void ota_engine_config_relay(const char *cfg, size_t len);
        ota_engine_config_relay(cfg, clen);
    } else {
        /* backoff with jitter (30 -> 600s) */
        int jitter = esp_random() % 30;
        int wait = backoff_s + jitter;
        vTaskDelay(pdMS_TO_TICKS(wait * 1000));
        backoff_s = backoff_s * 2 > 600 ? 600 : backoff_s * 2;
        return;
    }
    backoff_s = 30;   // reset on success

    sync_rows();

    /* SNTP weekly duty (engine clock hygiene for TLS + WS ts). -1
     * means "never synced": a fresh boot syncs on its FIRST online
     * pass (TLS cert validation needs sane time immediately), then
     * the duty re-runs only when the last sync is over 7 days old —
     * checked on every 300 s pass, not once per association. */
    static int64_t s_last_sntp_us = -1;
    int64_t now_us = esp_timer_get_time();
    if (s_last_sntp_us < 0 ||
        now_us - s_last_sntp_us > 7LL * 24 * 3600 * 1000000LL) {
        s_last_sntp_us = now_us;
        sntp_stop();
        sntp_setservername(0, "pool.ntp.org");
        sntp_init();
    }

    vTaskDelay(pdMS_TO_TICKS(NET_SYNC_PERIOD_S * 1000));
}

static void net_task(void *arg)
{
    (void)arg;
    while (1) {
        net_task_step();
    }
}

esp_err_t net_client_start(void)
{
    static bool s_started;
    if (s_started) {
        return ESP_OK;
    }
    s_started = true;
    s_events = xEventGroupCreate();
    if (!s_events) {
        return ESP_ERR_NO_MEM;
    }
    ESP_RETURN_ON_ERROR(wifi_start(), TAG, "wifi");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                   wifi_event, NULL), TAG, "evt");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                    wifi_event, NULL), TAG, "evt2");
    if (xTaskCreate(net_task, "net", 8192, NULL, 6, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void crypto_engine_auth_header(char *out, size_t cap);   // fwd decl
