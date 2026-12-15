/*
 * ota_update.c — P4-side v5.4/v5.5 OTA update: HMAC-authenticated
 * Ed25519 verify-key provisioning + Ed25519-verified A/B slot update
 * (bus_proto.h "OTA updates (protocol v5.4, extended in v5.5)";
 * §18.4: the APP owns the key, verifies the signature and writes the
 * image — the engine only relays).
 *
 * v5.5 (D2/D4 audit fixes): key frames are epoch-monotonic — the P4
 * keeps NVS "otakey"/"epoch" and refuses any frame whose epoch is not
 * STRICTLY greater (fresh device: installed 0, so the first install
 * needs epoch >= 1), both for install and rotation, BEFORE any MAC
 * check; the epoch is MAC-bound in both domain proofs, so a replayed
 * frame can never roll the key back. Update offers (BUS_T_OTA_AVAIL)
 * arrive as bus_ota_avail_t and the offer version is verified under
 * K_ota_bus ("otaavail"||ver_le(4)) before it is acted on.
 *
 * Crypto policy (no custom math):
 *   - HMAC-SHA256 under K_ota_bus via PSA (psa_import_key +
 *     psa_mac_verify — setup_channel.c style). K_ota_bus is enrolled
 *     at pairing (setup_channel_on_announce -> ota_update_enroll_bus_mac,
 *     NVS "otakey"/"busmac") and is the ONE secret the P4 keeps.
 *   - Ed25519 verify via the vendored orlp/ed25519 ref10 subset
 *     (third_party/ed25519, zlib license). mbedTLS 4.1.1 PSA has no
 *     EdDSA driver, so this is the native path for verification.
 *
 * Update flow (verified against IDF v6.1.1 sources):
 *   esp_https_ota_begin -> perform loop -> esp_partition_mmap the
 *   written slot (the same one begin() chose: both call
 *   esp_ota_get_next_update_partition(NULL), which walks ota_0..ota_1
 *   after the running slot — esp_ota_ops.c) -> ed25519_verify the RAW
 *   image with the NVS key -> esp_https_ota_finish. Only finish()
 *   switches the boot partition (esp_https_ota.c); every failure path
 *   below calls esp_https_ota_abort, which does NOT touch the boot
 *   flags — the running partition keeps booting. The new slot is
 *   marked valid by ota_update_boot_ok() on the next successful boot
 *   (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE); a boot that never gets
 *   there rolls back automatically.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <esp_log.h>
#include <esp_err.h>
#include <nvs.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <psa/crypto.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_https_ota.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>

#include "ota_update.h"
#include <ed25519.h>

static const char *TAG = "ota";

/* One update at a time (bus rx task offers, ota_task runs). */
static volatile bool s_ota_busy;

#define NVS_NS     "otakey"
#define NVS_PUB    "pub"      /* 32B blob: installed Ed25519 verify key */
#define NVS_BUSMAC "busmac"   /* 32B blob: K_ota_bus (v5.4 pairing) */
#define NVS_VER    "ver"      /* u32: installed image version */
#define NVS_EPOCH  "epoch"    /* u32: installed key epoch (v5.5, D2) */

#ifndef CONFIG_CLOCK_OTA_URL_BASE
#define CONFIG_CLOCK_OTA_URL_BASE "https://clock.example.workers.dev/ota"
#endif
#ifndef CONFIG_CLOCK_OTA_PUBKEY_HEX
#define CONFIG_CLOCK_OTA_PUBKEY_HEX ""
#endif

/* ---- small shared helpers --------------------------------------------- */

static int hexval(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* Exact-length hex -> nbytes; a stray trailing char rejects it. */
static bool hex_decode(const char *hex, uint8_t *out, size_t nbytes)
{
    if (strlen(hex) != 2 * nbytes) {
        return false;
    }
    for (size_t i = 0; i < nbytes; i++) {
        int hi = hexval(hex[2 * i]), lo = hexval(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static bool nvs_read_blob32(const char *key, uint8_t out[32])
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = 32;
    esp_err_t e = nvs_get_blob(h, key, out, &len);
    nvs_close(h);
    return e == ESP_OK && len == 32;
}

static bool nvs_read_u32(const char *key, uint32_t *out)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    esp_err_t e = nvs_get_u32(h, key, out);
    nvs_close(h);
    return e == ESP_OK;
}

/* HMAC-SHA256(key, msg) == mac — one-shot PSA, setup_channel.c style
 * (import key from RAM, verify, destroy; no custom crypto). */
static psa_status_t hmac_verify(const uint8_t key[32], const uint8_t *msg,
                                size_t msg_len, const uint8_t mac[32])
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_VERIFY_MESSAGE);
    psa_set_key_algorithm(&a, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_key_id_t id = 0;
    psa_status_t st = psa_import_key(&a, key, 32, &id);
    if (st == PSA_SUCCESS) {
        st = psa_mac_verify(id, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                           msg, msg_len, mac, 32);
        psa_destroy_key(id);
    }
    return st;
}

/* ---- one-time init ------------------------------------------------------ */

/* Seed NVS "otakey"/"pub" from the build-time Kconfig value, ONCE and
 * only while no key is installed (Kconfig help: later changes must
 * come as a validly MAC-proofed BUS_T_OTA_KEY frame — the build value
 * never overwrites a provisioned key). */
static void pub_seed_from_config(void)
{
    const char *hex = CONFIG_CLOCK_OTA_PUBKEY_HEX;
    if (!hex || !hex[0]) {
        return;   /* runtime provisioning only (the default) */
    }
    uint8_t pub[32];
    if (!hex_decode(hex, pub, sizeof(pub))) {
        ESP_LOGW(TAG, "CONFIG_CLOCK_OTA_PUBKEY_HEX is not 64 hex chars — "
                 "ignored; OTA awaits runtime provisioning");
        return;
    }
    uint8_t cur[32];
    if (nvs_read_blob32(NVS_PUB, cur)) {
        return;   /* already provisioned */
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "otakey NVS open failed — Kconfig seed not stored");
        return;
    }
    esp_err_t e = nvs_set_blob(h, NVS_PUB, pub, sizeof(pub));
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    if (e == ESP_OK) {
        ESP_LOGI(TAG, "OTA verify key seeded from Kconfig (first boot)");
    } else {
        ESP_LOGE(TAG, "OTA key NVS seed failed: %d", e);
    }
}

/* Idempotent module init. Every public entry point runs it, so no
 * boot-order hook is required (ota_update_init() below exposes the
 * same once for an explicit call site). */
static void ota_ensure_init(void)
{
    static bool s_done;
    if (s_done) {
        return;
    }
    s_done = true;
    psa_crypto_init();
    pub_seed_from_config();
}

void ota_update_init(void)
{
    ota_ensure_init();
}

void ota_update_boot_ok(void)
{
    /* boot_ok runs from app_main on every boot (sim always, hw after
     * display+bus up) — it doubles as the module's boot-time init hook
     * so the Kconfig key seeding happens "on first boot" as documented,
     * with no app_main wiring of its own. */
    ota_ensure_init();
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mark-app-valid: %s", esp_err_to_name(err));
    }
}

/* ---- v5.4/v5.5 verify-key provisioning (BUS_T_OTA_KEY) ----------------- */

void ota_update_on_key_frame(const bus_ota_key_t *f)
{
    ota_ensure_init();

    uint8_t k_bus[32];
    if (!nvs_read_blob32(NVS_BUSMAC, k_bus)) {
        ESP_LOGW(TAG, "OTA_KEY dropped: K_ota_bus not enrolled "
                 "(pairing not complete)");
        return;
    }

    /* v5.5 (D2): monotonic epoch gate FIRST, before any crypto — a
     * frame that is not strictly newer than the installed epoch is a
     * replay/reorder and is refused no matter which valid MAC it
     * carries (the pre-v5.5 engine sealed BOTH domains on every
     * frame, so a replayed first-install frame used to pass the
     * rotation check and roll the key back). Fresh device: installed
     * epoch reads 0, so the first install needs epoch >= 1. */
    uint32_t installed_epoch = 0;
    (void)nvs_read_u32(NVS_EPOCH, &installed_epoch);
    if (!bus_ota_epoch_ok(installed_epoch, f->epoch)) {
        ESP_LOGW(TAG, "OTA_KEY epoch %u <= installed %u — replay/stale, "
                 "dropped, no ack", (unsigned)f->epoch,
                 (unsigned)installed_epoch);
        return;
    }

    /* The P4 alone enforces the sticky rule: it checks the domain
     * proof matching ITS install state (bus_proto.h v5.5); both
     * proofs MAC-bind the epoch. */
    uint8_t cur[32];
    bool have = nvs_read_blob32(NVS_PUB, cur);
    uint8_t msg[10 + 4 + 32];
    if (!have) {
        size_t mlen = bus_ota_key_mac_msg(msg, "otakey", 6, f->epoch, f->pub);
        if (hmac_verify(k_bus, msg, mlen, f->hmac_set) != PSA_SUCCESS) {
            ESP_LOGW(TAG, "OTA_KEY MAC mismatch (install) — dropped, no ack");
            return;
        }
    } else {
        size_t mlen = bus_ota_key_mac_msg(msg, "otakey-rot", 10,
                                          f->epoch, f->pub);
        if (hmac_verify(k_bus, msg, mlen, f->hmac_rot) != PSA_SUCCESS) {
            ESP_LOGW(TAG, "OTA_KEY MAC mismatch (rotation) — dropped, no ack");
            return;
        }
    }

    /* Install the key AND its epoch under ONE commit (NVS buffers the
     * sets; a crash before commit persists neither), so the gate and
     * the key it guards can never disagree. */
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "otakey NVS open failed — key not stored");
        return;
    }
    esp_err_t e = nvs_set_blob(h, NVS_PUB, f->pub, 32);
    if (e == ESP_OK) {
        e = nvs_set_u32(h, NVS_EPOCH, f->epoch);
    }
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "OTA key NVS write failed: %d", e);
        return;
    }
    ESP_LOGI(TAG, "OTA verify key %s (v5.5, epoch %u > %u, HMAC proof "
             "valid)", have ? "rotated" : "installed", (unsigned)f->epoch,
             (unsigned)installed_epoch);
}

void ota_update_enroll_bus_mac(const uint8_t k_ota_bus[32])
{
    if (!k_ota_bus) {
        return;
    }
    ota_ensure_init();
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "otakey NVS open failed — busmac not enrolled");
        return;
    }
    esp_err_t e = nvs_set_blob(h, NVS_BUSMAC, k_ota_bus, 32);
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    if (e == ESP_OK) {
        ESP_LOGI(TAG, "K_ota_bus enrolled — OTA control frames authenticated");
    } else {
        ESP_LOGE(TAG, "busmac NVS write failed: %d", e);
    }
}

/* ---- manifest + HTTP ---------------------------------------------------- */

/* Minimal manual JSON value scan (same posture as ota_engine.c's
 * /config relay — no JSON dependency in the app). Returns the char
 * after "\"key\":", NULL when absent. */
static const char *json_value(const char *js, const char *key)
{
    char pat[24];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(js, pat);
    if (!p) {
        return NULL;
    }
    p = strchr(p + strlen(pat), ':');
    if (!p) {
        return NULL;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

static bool json_u32(const char *js, const char *key, uint32_t *out)
{
    const char *p = json_value(js, key);
    if (!p) {
        return false;
    }
    char *end = NULL;
    unsigned long v = strtoul(p, &end, 10);
    if (end == p) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

/* Bare string value; backslash escapes are rejected (our manifest
 * carries plain-ASCII URLs and hex signatures, nothing that needs
 * escaping — an escaped one is a malformed manifest). */
static bool json_str(const char *js, const char *key, char *out, size_t cap)
{
    const char *p = json_value(js, key);
    if (!p || *p != '"') {
        return false;
    }
    p++;
    size_t n = 0;
    while (p[n] && p[n] != '"') {
        if (p[n] == '\\' || n + 1 >= cap) {
            return false;
        }
        out[n] = p[n];
        n++;
    }
    if (p[n] != '"') {
        return false;
    }
    out[n] = 0;
    return true;
}

/* GET one small JSON body (net_client.c net_get style, no auth header).
 * Reads the whole body in a loop — single reads truncate on any body
 * larger than one TCP segment. */
static esp_err_t http_get(const char *url, char *buf, size_t cap,
                          size_t *out_len)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
        .buffer_size = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        return ESP_FAIL;
    }
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(c);
        return err;
    }
    (void)esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        ESP_LOGW(TAG, "GET %s -> HTTP %d", url, status);
        return ESP_ERR_INVALID_STATE;
    }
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

/* ---- download + verify + commit ------------------------------------------ */

static esp_err_t ota_update_start(const char *url, const uint8_t sig[64],
                                  size_t size, uint32_t ver)
{
    uint8_t pub[32];
    if (!nvs_read_blob32(NVS_PUB, pub)) {
        ESP_LOGW(TAG, "no OTA verify key installed — update refused "
                 "(provision first)");
        return ESP_ERR_INVALID_STATE;
    }

    esp_http_client_config_t hc = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
        .keep_alive_enable = true,
    };
    esp_https_ota_config_t cfg = {
        .http_config = &hc,
        .bulk_flash_erase = true,
    };

    esp_https_ota_handle_t ota = NULL;
    esp_err_t err = esp_https_ota_begin(&cfg, &ota);
    if (err != ESP_OK || !ota) {
        ESP_LOGE(TAG, "ota begin failed: %s", esp_err_to_name(err));
        return err != ESP_OK ? err : ESP_FAIL;
    }

    while (1) {
        err = esp_https_ota_perform(ota);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ota download failed: %s — aborted, running "
                     "partition kept", esp_err_to_name(err));
            esp_https_ota_abort(ota);
            return err;
        }
        if (esp_https_ota_is_complete_data_received(ota)) {
            break;
        }
    }
    if (esp_https_ota_get_status_code(ota) != 200) {
        ESP_LOGE(TAG, "image url -> HTTP %d — aborted",
                 esp_https_ota_get_status_code(ota));
        esp_https_ota_abort(ota);
        return ESP_ERR_INVALID_STATE;
    }
    int got = esp_https_ota_get_image_len_read(ota);
    if ((size_t)got != size) {
        ESP_LOGE(TAG, "downloaded %d of %u bytes — aborted", got,
                 (unsigned)size);
        esp_https_ota_abort(ota);
        return ESP_ERR_INVALID_SIZE;
    }

    /* Verify the RAW written image by mapping the SAME slot begin()
     * wrote (both sides use esp_ota_get_next_update_partition(NULL):
     * running slot -> next of ota_0/ota_1 — deterministic). mmap maps
     * the enclosing 64K pages and hands back an offset pointer. */
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part || size > part->size) {
        ESP_LOGE(TAG, "update slot missing/too small for %u bytes — aborted",
                 (unsigned)size);
        esp_https_ota_abort(ota);
        return ESP_FAIL;
    }
    const void *map = NULL;
    esp_partition_mmap_handle_t mh;
    err = esp_partition_mmap(part, 0, size, ESP_PARTITION_MMAP_DATA,
                            &map, &mh);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "slot mmap failed: %s — aborted",
                 esp_err_to_name(err));
        esp_https_ota_abort(ota);
        return err;
    }
    bool ok = ed25519_verify(sig, (const unsigned char *)map, size, pub) == 1;
    esp_partition_munmap(mh);
    if (!ok) {
        ESP_LOGE(TAG, "Ed25519 signature INVALID — aborted, running "
                 "partition kept");
        esp_https_ota_abort(ota);
        return ESP_ERR_INVALID_CRC;
    }

    /* Commit. finish() is the ONLY call that switches the boot
     * partition (esp_https_ota.c); every earlier exit keeps the
     * running slot booting. */
    err = esp_https_ota_finish(ota);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ota finish failed: %s — running partition kept",
                 esp_err_to_name(err));
        return err;
    }

    /* Record the installed version so the downgrade guard can see it
     * (best effort — a failed write only loses the guard, not the slot). */
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        esp_err_t e = nvs_set_u32(h, NVS_VER, ver);
        if (e == ESP_OK) {
            nvs_commit(h);
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG, "update ver %u downloaded, Ed25519-verified and "
             "committed — the new slot boots on the next reboot", ver);
    return ESP_OK;
}

static void ota_task(void *arg)
{
    uint32_t offer_ver = (uint32_t)(uintptr_t)arg;

    /* Downgrade guard against the installed record: refuse ver <= it. */
    uint32_t installed = 0;
    (void)nvs_read_u32(NVS_VER, &installed);
    if (offer_ver <= installed) {
        ESP_LOGI(TAG, "update offer ver %u <= installed %u — refused",
                 offer_ver, installed);
        goto done;
    }

    /* Fetch the manifest: {"ver","size","url","sig"} with sig = hex
     * of the 64-byte detached Ed25519 signature over the raw image. */
    char murl[288];
    snprintf(murl, sizeof(murl), "%s/manifest.json",
             CONFIG_CLOCK_OTA_URL_BASE);
    char mf[1024];
    size_t mlen = 0;
    if (http_get(murl, mf, sizeof(mf), &mlen) != ESP_OK) {
        ESP_LOGW(TAG, "manifest fetch failed — update not started");
        goto done;
    }

    uint32_t mver = 0, msize = 0;
    char url[256];
    char sighex[129];
    uint8_t sig[64];
    if (!json_u32(mf, "ver", &mver) || !json_u32(mf, "size", &msize) ||
        !json_str(mf, "url", url, sizeof(url)) ||
        !json_str(mf, "sig", sighex, sizeof(sighex)) ||
        !hex_decode(sighex, sig, sizeof(sig))) {
        ESP_LOGW(TAG, "manifest malformed — update refused");
        goto done;
    }
    if (mver <= installed) {
        ESP_LOGI(TAG, "manifest ver %u <= installed %u — refused "
                 "(downgrade guard)", mver, installed);
        goto done;
    }
    if (mver != offer_ver) {
        ESP_LOGW(TAG, "manifest ver %u != offered %u (stale offer?) — "
                 "manifest wins", mver, offer_ver);
    }
    if (msize == 0) {
        ESP_LOGW(TAG, "manifest size is 0 — update refused");
        goto done;
    }

    (void)ota_update_start(url, sig, msize, mver);
done:
    s_ota_busy = false;
    vTaskDelete(NULL);
}

void ota_update_on_avail(const bus_ota_avail_t *a)
{
    ota_ensure_init();

    /* v5.5 (D4): the offer version is now MAC-covered — verify under
     * K_ota_bus ("otaavail"||ver_le(4), bus_proto.h) BEFORE acting on
     * it. Until v5.5 the ver u32 crossed the bus unauthenticated while
     * the docs claimed MAC coverage; any unauthenticated offer (and
     * any v5.4-era 4-byte body, which fails the bus_client size check)
     * is dropped without acknowledgement. */
    uint8_t k_bus[32];
    if (!nvs_read_blob32(NVS_BUSMAC, k_bus)) {
        ESP_LOGW(TAG, "OTA_AVAIL dropped: K_ota_bus not enrolled "
                 "(pairing not complete)");
        return;
    }
    uint8_t msg[12];
    size_t mlen = bus_ota_avail_mac_msg(msg, a->ver);
    if (hmac_verify(k_bus, msg, mlen, a->hmac) != PSA_SUCCESS) {
        ESP_LOGW(TAG, "OTA_AVAIL MAC mismatch — dropped, no ack");
        return;
    }
    uint32_t ver = a->ver;

    uint32_t installed = 0;
    (void)nvs_read_u32(NVS_VER, &installed);
    if (ver <= installed) {
        ESP_LOGI(TAG, "update offer ver %u <= installed %u — refused "
                 "(downgrade guard)", ver, installed);
        return;
    }

    /* Never block the bus rx task on TLS — the whole download runs in
     * its own task; a second offer while one runs is just logged. */
    if (s_ota_busy) {
        ESP_LOGW(TAG, "update offer ver %u skipped — update already running",
                 ver);
        return;
    }
    s_ota_busy = true;
    if (xTaskCreate(ota_task, "ota", 8192, (void *)(uintptr_t)ver, 4,
                    NULL) != pdPASS) {
        s_ota_busy = false;
        ESP_LOGE(TAG, "ota task alloc failed — offer dropped");
        return;
    }
    ESP_LOGI(TAG, "update offer ver %u accepted — fetching manifest", ver);
}
