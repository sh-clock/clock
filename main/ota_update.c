/*
 * ota_update.c — P4-side v5.4/v5.5 OTA update: HMAC-authenticated
 * Ed25519 verify-key provisioning + Ed25519-verified A/B slot update
 * over the §18.4 BUS-STREAM (bus_proto.h "bus-streaming OTA (protocol
 * v5.5 §18.4, D1 closure)"). The P4 app has NO network (the C61
 * engine owns WiFi/LWIP/TLS), so the engine downloads and streams
 * the image block by block; the P4 alone owns the key, verifies the
 * signature and writes the image.
 *
 * v5.5 (D2/D4 audit fixes): key frames are epoch-monotonic — the P4
 * keeps NVS "otakey"/"epoch" and refuses any frame whose epoch is not
 * STRICTLY greater (fresh device: installed 0, so the first install
 * needs epoch >= 1), both for install and rotation, BEFORE any MAC
 * check; the epoch is MAC-bound in both domain proofs, so a replayed
 * frame can never roll the key back. Update offers (BUS_T_OTA_AVAIL)
 * arrive as bus_ota_avail_t and the offer version is verified under
 * K_ota_bus ("otaavail"||ver_le(4)) before it is acted on; an accepted
 * offer answers with a MACed BUS_T_OTA_START asking the engine to
 * stream it (the P4 alone knows its installed ver, so the trigger
 * semantics are unchanged from the direct-path days — only the
 * transport moved to the engine).
 *
 * Streaming flow (bus_proto.h §18.4 diagram): BEGIN(ver,size,sig,mac)
 * -> esp_ota_begin; BLOCK(seq,len,data) -> strict seq gate +
 * esp_ota_write (duplicates re-ACKed, never rewritten; gaps abort);
 * COMMIT(total_blocks,mac) -> size+count cross-check, mmap the slot,
 * Ed25519-verify the RAW image with the session-snapshotted key
 * (v5.5.1: s_pub from BEGIN, never an NVS re-read), esp_ota_end (which
 * only validates the image and frees the write handle — in IDF v6.1.1
 * the otadata switch lives in esp_ota_set_boot_partition, like it did
 * inside the retired esp_https_ota path), esp_ota_set_boot_partition
 * (the ONLY call that switches the boot slot) and NVS ver update — in
 * THAT order, so a failed verify or a failed switch never leaves a
 * half-activated update: the running partition keeps booting until
 * the switch succeeds, and the ver is recorded only after it (a
 * failed switch leaves the ver unwritten so the same ver can be
 * re-offered and the stream retried). Every step is ACKed; the
 * engine sends the next frame only after the previous ACK
 * (stop-and-wait), which is why a single-slot mailbox below is
 * sufficient and why the P4's bus rx task never blocks on flash.
 *
 * v5.5.1 (session verify-key snapshot): on_begin copies the validated
 * installed key into the session state (s_pub) and on_commit verifies
 * the Ed25519 signature against THAT copy, never a re-read of NVS —
 * an OTA_KEY rotation landing mid-stream no longer kills the running
 * stream (the image was signed by the BEGIN-time key); the rotation
 * applies to the NEXT stream. NVS otakey/pub+epoch still advance the
 * moment the rotation frame validates (the anti-rollback epoch gate is
 * untouched), and the BEGIN/COMMIT MACs stay under K_ota_bus
 * (pairing-only), so neither is affected.
 *
 * Crypto policy (no custom math):
 *   - HMAC-SHA256 under K_ota_bus via PSA (psa_import_key +
 *     psa_mac_compute/verify — setup_channel.c style). K_ota_bus is
 *     enrolled at pairing (v5.10/F4: the engine generates it in
 *     sealed_install and exports it as BUS_T_OTA_BUS_KEY; this
 *     ota_update_enroll_bus_mac stores it, NVS "otakey"/"busmac") and
 *     is the ONE secret the P4 keeps.
 *   - Ed25519 verify via the vendored orlp/ed25519 ref10 subset
 *     (third_party/ed25519, zlib license). mbedTLS 4.1.1 PSA has no
 *     EdDSA driver, so this is the native path for verification.
 *
 * The new slot is marked valid by ota_update_boot_ok() on the next
 * successful boot (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE); a boot
 * that never gets there rolls back automatically.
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
#include <esp_ota_ops.h>
#include <esp_partition.h>

#include "ota_update.h"
#include "bus_client.h"
#include "setup_channel.h"   /* setup_channel_ota_enroll_result (panel) */
#include <ed25519.h>

static const char *TAG = "ota";

#define NVS_NS     "otakey"
#define NVS_PUB    "pub"      /* 32B blob: installed Ed25519 verify key */
#define NVS_BUSMAC "busmac"   /* 32B blob: K_ota_bus (v5.4 pairing) */
#define NVS_VER    "ver"      /* u32: installed image version */
#define NVS_EPOCH  "epoch"    /* u32: installed key epoch (v5.5, D2) */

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

/* HMAC-SHA256(key, msg) -> mac — mirror of hmac_verify for the one
 * frame the P4 SEALS itself (BUS_T_OTA_START, "otastart"||ver_le(4)). */
static psa_status_t hmac_compute(const uint8_t key[32], const uint8_t *msg,
                                 size_t msg_len, uint8_t mac[32])
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&a, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_key_id_t id = 0;
    psa_status_t st = psa_import_key(&a, key, 32, &id);
    if (st == PSA_SUCCESS) {
        size_t ml = 0;
        st = psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                             msg, msg_len, mac, 32, &ml);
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

/* v5.11 (wave-7 F4): the P4's half of the K_ota_bus export dance.
 * Returns true iff the NVS write committed — the caller (ota task)
 * answers BUS_T_OTA_BUS_KEY_ACK only on a key it demonstrably holds. */
bool ota_update_enroll_bus_mac(const uint8_t k_ota_bus[32])
{
    if (!k_ota_bus) {
        return false;
    }
    ota_ensure_init();
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "otakey NVS open failed — busmac not enrolled");
        return false;
    }
    esp_err_t e = nvs_set_blob(h, NVS_BUSMAC, k_ota_bus, 32);
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    if (e == ESP_OK) {
        ESP_LOGI(TAG, "K_ota_bus enrolled — OTA control frames authenticated");
        return true;
    }
    ESP_LOGE(TAG, "busmac NVS write failed: %d", e);
    return false;
}

/* ---- §18.4 bus-streaming OTA (D1 closure) --------------------------------
 *
 * The P4 has no netif, so the engine downloads and streams (bus_proto.h
 * §18.4 diagram). Everything below runs in a dedicated task: the bus rx
 * task only validates + copies one frame into the single-slot mailbox. */

/* Idle teardown: if the engine dies mid-stream the P4 must not sit on
 * an armed session forever (a later BEGIN would hit BUSY). The engine
 * ABORTs on its own failures; this timeout is the backstop and covers
 * the engine's per-step retry budgets while a stream is armed — the
 * BLOCK/COMMIT 3 x 5 s with margin (BEGIN's long 60 s x 2 budget runs
 * while no session is armed yet, so it never races this timer). */
#define OTA_IDLE_TIMEOUT_MS 30000

/* Single-slot mailbox: the bus rx task copies ONE streaming frame in
 * and notifies the ota task, which processes + ACKs it. Safe because
 * the engine is strictly stop-and-wait (bus_proto.h §18.4): it never
 * puts a second OTA frame on the wire before the previous ACK, so a
 * frame arriving while the slot is occupied is a protocol violation
 * and is dropped without acknowledgement — ONE exception (D1-c): an
 * incoming ABORT outranks a frame still pending in the slot, via the
 * s_abort_pend latch. Without the priority, an engine that times out
 * a BEGIN mid-erase would have its ABORT dropped (slot busy holding a
 * stale retried BEGIN) and the stale BEGIN would then re-arm a dead
 * session and wedge the NEXT session's BEGIN with BUSY. The latch is
 * used instead of a direct slot overwrite because the ota task may be
 * mid-copy of the slot: while the latch is armed nothing new enters
 * the slot, so the frame it holds provably predates the ABORT and is
 * drained as stale. See bus_proto.h §18.4 "P4 admission + mailbox". */
typedef struct {
    uint8_t  type;                    /* BUS_T_OTA_* frame type */
    uint16_t len;                    /* validated body length */
    uint8_t  body[6 + BUS_OTA_BLOCK_DATA_MAX];  /* worst case: BLOCK */
} ota_rx_msg_t;

static ota_rx_msg_t s_rx;            /* bus rx task -> ota task */
static volatile bool s_rx_full;
/* D1-c abort latch: set by the bus rx task when an ABORT arrives while
 * the slot is full; drained by the ota task BEFORE the slot, and any
 * frame still in the slot is discarded as stale. */
static volatile bool s_abort_pend;
static volatile uint8_t s_abort_reason;
static TaskHandle_t s_task;

/* v5.11 (wave-7 F4) K_ota_bus enrollment mailbox: the bus rx task
 * (BUS_T_OTA_BUS_KEY) copies the 32 raw bytes here and wakes the same
 * ota task, which does the NVS write + the proof-of-hold ACK off the
 * rx hot path. One slot is enough: the export happens exactly once
 * per pairing and the engine re-exports (at most once) only after a
 * 2 s timeout, by which time this slot has long been drained; a key
 * arriving while one is still pending is dropped without
 * acknowledgement — the engine's re-export is the retry. */
static uint8_t s_buskey_pend[32];
static volatile bool s_buskey_full;

/* The ota task's half of the enrollment dance: persist the key, then
 * answer BUS_T_OTA_BUS_KEY_ACK = HMAC-SHA256(key, "ota-bus-ack")[0..8)
 * — the ack is computed under the key that just committed, so it is a
 * proof the P4 HOLDS K_ota_bus, not merely that a frame arrived. The
 * result also reaches the pairing panel (state 3 on failure): a
 * "paired" clock must not hide a dead OTA path. */
static void on_bus_key(const uint8_t key[32])
{
    bool ok = ota_update_enroll_bus_mac(key);
    if (ok) {
        uint8_t msg[11];
        size_t mlen = bus_ota_bus_ack_mac_msg(msg);
        uint8_t mac[BUS_OTA_BUS_ACK_MAC_LEN];
        if (hmac_compute(key, msg, mlen, mac) == PSA_SUCCESS) {
            bus_client_ota_bus_key_ack(mac);
        } else {
            /* The key IS enrolled; only the proof failed to compute.
             * No ack -> the engine re-exports -> a fresh enroll+ack
             * attempt. Report success to the panel either way: the
             * P4's store is the truth this side owns. */
            ESP_LOGE(TAG, "K_ota_bus ack HMAC failed — engine will "
                     "re-export (enroll itself succeeded)");
        }
    }
#if defined(CONFIG_CLOCK_SETUP_CHANNEL) && CONFIG_CLOCK_SETUP_CHANNEL
    setup_channel_ota_enroll_result(ok);
#else
    if (!ok) {
        ESP_LOGE(TAG, "K_ota_bus enroll failed and no pairing panel is "
                 "compiled (CLOCK_SETUP_CHANNEL off)");
    }
#endif
}

/* bus rx task entry for BUS_T_OTA_BUS_KEY: admission + copy + wake —
 * never blocks, never writes flash (same contract as
 * ota_update_on_stream_frame). */
static void ota_stream_task(void *arg);   /* defined below */

void ota_update_on_bus_key_frame(const uint8_t *body, uint16_t len)
{
    if (len != 32) {
        ESP_LOGW(TAG, "OTA_BUS_KEY wrong size (%u) — dropped", (unsigned)len);
        return;
    }
    if (!s_task) {
        /* First flash-bound frame ever: create the handler task here
         * (this runs only in the bus rx task — no create race, the
         * same lazy-spawn rule as on_stream_frame below). */
        if (xTaskCreate(ota_stream_task, "ota_stream", 8192, NULL, 5,
                        &s_task) != pdPASS) {
            ESP_LOGE(TAG, "ota task alloc failed — key frame dropped");
            return;
        }
    }
    if (s_buskey_full) {
        /* Pending enroll not yet drained: drop; the engine's ack
         * timeout re-export is the retry path. */
        return;
    }
    memcpy(s_buskey_pend, body, 32);
    s_buskey_full = true;
    xTaskNotifyGive(s_task);
}

/* Session state, owned by the ota task alone (the bus rx task reads
 * s_active only to skip duplicate offers). */
static volatile bool s_active;       /* BEGIN accepted, esp_ota open */
static uint32_t s_ver;               /* image version (BEGIN) */
static uint32_t s_size;              /* exact image size (BEGIN) */
static uint32_t s_written;           /* bytes written so far */
static uint32_t s_blocks;            /* blocks written so far */
static uint32_t s_next_seq;          /* next expected block seq */
static uint8_t  s_sig[64];           /* detached Ed25519 sig (BEGIN) */
static uint8_t  s_pub[32];           /* v5.5.1: session verify-key snapshot
                                      * — BEGIN copies the validated NVS key
                                      * here; COMMIT verifies against THIS,
                                      * never a re-read, so a mid-stream key
                                      * rotation cannot kill the running
                                      * stream (it applies to the NEXT one) */
static esp_ota_handle_t s_handle;

static void ack_send(uint8_t what, uint8_t status, uint32_t seq)
{
    bus_ota_ack_t a = { .what = what, .status = status, .seq = seq };
    bus_client_ota_ack(&a);
}

/* Tear the session down WITHOUT touching the boot flags: esp_ota_abort
 * invalidates the half-written slot and keeps the running partition
 * booting (the property esp_https_ota_abort had in the retired direct
 * path). */
static void stream_teardown(void)
{
    if (!s_active) {
        return;
    }
    s_active = false;
    esp_err_t err = esp_ota_abort(s_handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ota abort: %s", esp_err_to_name(err));
    }
}

/* --- BEGIN: MAC, downgrade re-check, esp_ota_begin ---------------------- */

static void on_begin(const bus_ota_begin_t *b)
{
    /* MAC first, silent drop on failure (T2 posture, bus_proto.h). */
    uint8_t k_bus[32];
    if (!nvs_read_blob32(NVS_BUSMAC, k_bus)) {
        ESP_LOGW(TAG, "OTA_BEGIN dropped: K_ota_bus not enrolled "
                 "(pairing not complete)");
        return;
    }
    uint8_t msg[16];
    size_t mlen = bus_ota_begin_mac_msg(msg, b->ver, b->size);
    if (hmac_verify(k_bus, msg, mlen, b->hmac) != PSA_SUCCESS) {
        ESP_LOGW(TAG, "OTA_BEGIN MAC mismatch — dropped, no ack");
        return;
    }

    /* BEGIN retry after a lost ACK: idempotent re-ack of the very
     * session we already armed (no re-begin, no state change). */
    if (s_active) {
        if (b->ver == s_ver && b->size == s_size) {
            ack_send(BUS_OTA_ACK_BEGIN, BUS_OTA_E_OK, 0);
            return;
        }
        ESP_LOGW(TAG, "OTA_BEGIN refused: a stream is already active");
        ack_send(BUS_OTA_ACK_BEGIN, BUS_OTA_E_BUSY, 0);
        return;
    }

    /* The manifest may have moved on since the offer; the P4 re-checks
     * the sticky downgrade guard at BEGIN too (same NVS record the
     * offer was checked against). */
    uint32_t installed = 0;
    (void)nvs_read_u32(NVS_VER, &installed);
    if (!bus_ota_ver_ok(installed, b->ver)) {
        ESP_LOGI(TAG, "OTA_BEGIN ver %u <= installed %u — refused",
                 (unsigned)b->ver, (unsigned)installed);
        ack_send(BUS_OTA_ACK_BEGIN, BUS_OTA_E_DOWNGRADE, 0);
        return;
    }
    uint8_t pub[32];
    if (!nvs_read_blob32(NVS_PUB, pub)) {
        ESP_LOGW(TAG, "OTA_BEGIN refused: no verify key installed");
        ack_send(BUS_OTA_ACK_BEGIN, BUS_OTA_E_NOKEY, 0);
        return;
    }
    if (b->size == 0) {
        ack_send(BUS_OTA_ACK_BEGIN, BUS_OTA_E_BADSEQ, 0);
        return;
    }

    /* Same slot the retired direct path used (both call
     * esp_ota_get_next_update_partition(NULL), which walks ota_0..ota_1
     * after the running slot — deterministic, so the mmap at COMMIT
     * maps exactly what begin() opened). */
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part || b->size > part->size) {
        ESP_LOGE(TAG, "update slot missing/too small for %u bytes — refused",
                 (unsigned)b->size);
        ack_send(BUS_OTA_ACK_BEGIN, BUS_OTA_E_FLASH, 0);
        return;
    }
    esp_err_t err = esp_ota_begin(part, b->size, &s_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin: %s — refused", esp_err_to_name(err));
        ack_send(BUS_OTA_ACK_BEGIN, BUS_OTA_E_FLASH, 0);
        return;
    }
    s_active = true;
    s_ver = b->ver;
    s_size = b->size;
    s_written = 0;
    s_blocks = 0;
    s_next_seq = 0;
    memcpy(s_sig, b->sig, sizeof(s_sig));
    /* v5.5.1: snapshot the verify key into the session. COMMIT verifies
     * against THIS copy, so a rotation landing mid-stream (NVS pub
     * advances the moment its frame validates; the epoch gate is
     * untouched) cannot kill the running stream — the image was signed
     * by the BEGIN-time key, and the new key applies to the NEXT
     * stream only. */
    memcpy(s_pub, pub, sizeof(s_pub));
    ESP_LOGI(TAG, "stream begin: ver %u, %u bytes into %s",
             (unsigned)b->ver, (unsigned)b->size, part->label);
    ack_send(BUS_OTA_ACK_BEGIN, BUS_OTA_E_OK, 0);
}

/* --- BLOCK: seq gate + esp_ota_write ------------------------------------- */

static void on_block(uint32_t seq, uint16_t len, const uint8_t *data)
{
    if (!s_active) {
        ESP_LOGW(TAG, "OTA_BLOCK with no session — dropped");
        return;
    }
    /* Seq gate FIRST (bus_proto.h §18.4): a duplicate must re-ack
     * WITHOUT the size gate — a lost-ACK retry of the final block has
     * written + len > size and would otherwise kill a stream whose
     * bytes all landed. */
    switch (bus_ota_block_seq_check(s_next_seq, seq)) {
    case BUS_OTA_RX_DUP:
        /* Lost-ACK retry of an already-written block (or a hostile
         * replay — indistinguishable, and equally harmless): re-ack,
         * NEVER rewrite; the slot keeps the first copy. */
        ack_send(BUS_OTA_ACK_BLOCK, BUS_OTA_E_OK, seq);
        return;
    case BUS_OTA_RX_GAP:
        ESP_LOGW(TAG, "block %u out of order (expected %u) — aborted",
                 (unsigned)seq, (unsigned)s_next_seq);
        stream_teardown();
        ack_send(BUS_OTA_ACK_BLOCK, BUS_OTA_E_BADSEQ, seq);
        return;
    default:
        break;   /* BUS_OTA_RX_WRITE */
    }
    if (!bus_ota_block_len_ok(s_written, s_size, len)) {
        ESP_LOGW(TAG, "block %u len %u invalid (written %u/%u) — aborted",
                 (unsigned)seq, len, (unsigned)s_written, (unsigned)s_size);
        stream_teardown();
        ack_send(BUS_OTA_ACK_BLOCK, BUS_OTA_E_BADSEQ, seq);
        return;
    }
    if (esp_ota_write(s_handle, data, len) != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_write failed at seq %u — aborted",
                 (unsigned)seq);
        stream_teardown();
        ack_send(BUS_OTA_ACK_BLOCK, BUS_OTA_E_FLASH, seq);
        return;
    }
    s_written += len;
    s_blocks++;
    s_next_seq++;
    ack_send(BUS_OTA_ACK_BLOCK, BUS_OTA_E_OK, seq);
}

/* --- COMMIT: cross-check, mmap + Ed25519, esp_ota_end, NVS ver ----------- */

static void on_commit(const bus_ota_commit_t *c)
{
    if (!s_active) {
        ESP_LOGW(TAG, "OTA_COMMIT with no session — dropped");
        return;
    }
    /* MAC first, silent drop on failure (T2 posture). The ver is NOT
     * in the frame — it is the session's BEGIN ver, MAC-bound here. */
    uint8_t k_bus[32];
    if (!nvs_read_blob32(NVS_BUSMAC, k_bus)) {
        return;
    }
    uint8_t msg[17];
    size_t mlen = bus_ota_commit_mac_msg(msg, s_ver, c->total_blocks);
    if (hmac_verify(k_bus, msg, mlen, c->hmac) != PSA_SUCCESS) {
        ESP_LOGW(TAG, "OTA_COMMIT MAC mismatch — dropped, no ack");
        return;
    }

    /* Truncation / over-long stream / count mismatch: refuse without
     * touching the boot flags. */
    if (!bus_ota_stream_complete(s_size, s_written, s_blocks,
                                 c->total_blocks)) {
        ESP_LOGE(TAG, "stream incomplete: %u of %u bytes, %u of %u "
                 "blocks — aborted, running partition kept",
                 (unsigned)s_written, (unsigned)s_size, (unsigned)s_blocks,
                 (unsigned)c->total_blocks);
        stream_teardown();
        ack_send(BUS_OTA_ACK_COMMIT, BUS_OTA_E_VERIFY, 0);
        return;
    }

    /* Verify the RAW written image by mapping the SAME slot begin()
     * wrote; mmap maps the enclosing 64K pages and hands back an
     * offset pointer. The boot slot is switched only AFTER the
     * signature checks out — esp_ota_end just validates the image and
     * frees the write handle; esp_ota_set_boot_partition below is the
     * call that flips otadata — so a failed verify leaves the running
     * partition booting. v5.5.1: the verify key is the SESSION
     * snapshot s_pub (BEGIN's copy), never an NVS re-read — BEGIN
     * already refused the session when no key was installed (that is
     * why no NOKEY branch exists here), and a rotation landing
     * mid-stream cannot kill the running stream: its image was signed
     * by the BEGIN-time key, the new key applies to the NEXT stream. */
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    const void *map = NULL;
    esp_partition_mmap_handle_t mh;
    esp_err_t err = part ? esp_partition_mmap(part, 0, s_size,
                            ESP_PARTITION_MMAP_DATA, &map, &mh)
                         : ESP_FAIL;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "slot mmap failed: %s — aborted",
                 esp_err_to_name(err));
        stream_teardown();
        ack_send(BUS_OTA_ACK_COMMIT, BUS_OTA_E_VERIFY, 0);
        return;
    }
    bool ok = ed25519_verify(s_sig, (const unsigned char *)map, s_size,
                             s_pub) == 1;
    esp_partition_munmap(mh);
    if (!ok) {
        ESP_LOGE(TAG, "Ed25519 signature INVALID — aborted, running "
                 "partition kept");
        stream_teardown();
        ack_send(BUS_OTA_ACK_COMMIT, BUS_OTA_E_VERIFY, 0);
        return;
    }

    err = esp_ota_end(s_handle);
    s_active = false;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end: %s — running partition kept",
                 esp_err_to_name(err));
        ack_send(BUS_OTA_ACK_COMMIT, BUS_OTA_E_FLASH, 0);
        return;
    }

    /* D1-a: esp_ota_end only VALIDATES the image and frees the write
     * handle — in IDF v6.1.1 the otadata switch happens ONLY here, in
     * esp_ota_set_boot_partition (the retired esp_https_ota path did
     * this internally; the bus-stream rewrite dropped it, so streamed
     * updates validated but never activated — and the NVS ver write
     * below then blocked re-offering the same ver). part is the same
     * slot begin() opened (esp_ota_get_next_update_partition is
     * deterministic, and no reboot happened mid-session). Switch the
     * boot slot BEFORE recording the ver: on failure the ver is NOT
     * written, so the engine can re-offer this ver and the whole
     * stream retries onto the same validated slot. */
    err = esp_ota_set_boot_partition(part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition: %s — ver NOT "
                 "recorded, same ver can be re-offered",
                 esp_err_to_name(err));
        ack_send(BUS_OTA_ACK_COMMIT, BUS_OTA_E_FLASH, 0);
        return;
    }

    /* Record the installed version so the downgrade guard can see it
     * (best effort — a failed write only loses the guard, not the
     * slot). */
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        esp_err_t e = nvs_set_u32(h, NVS_VER, s_ver);
        if (e == ESP_OK) {
            nvs_commit(h);
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG, "update ver %u streamed, Ed25519-verified and "
             "activated (boot slot switched) — the new slot boots on "
             "the next reboot", (unsigned)s_ver);
    ack_send(BUS_OTA_ACK_COMMIT, BUS_OTA_E_OK, 0);
}

static void on_abort(uint8_t reason)
{
    if (!s_active) {
        return;
    }
    stream_teardown();
    ESP_LOGW(TAG, "engine aborted the stream (reason 0x%02x) — slot "
             "invalidated, running partition kept", reason);
}

/* ---- ota task ------------------------------------------------------------
 * esp_ota_begin's partition erase takes seconds and every block costs a
 * flash write — this task keeps all of that OFF the bus rx task
 * (heartbeats, TIME, ROWS_BATCH keep flowing while an update streams).
 * Since v5.11 (wave-7 F4) it also owns the pairing-time K_ota_bus
 * enroll + proof-of-hold ACK — an NVS write that used to run inline in
 * the bus rx handler (the wave-6 audit's rx-hot-path finding). */
static void ota_stream_task(void *arg)
{
    (void)arg;
    while (1) {
        uint32_t n = ulTaskNotifyTake(pdTRUE, s_active
                                        ? pdMS_TO_TICKS(OTA_IDLE_TIMEOUT_MS)
                                        : portMAX_DELAY);
        if (n == 0) {
            if (s_active) {
                ESP_LOGW(TAG, "stream idle %d ms — session torn down",
                         OTA_IDLE_TIMEOUT_MS);
                stream_teardown();
            }
            continue;
        }
        /* D1-c: the ABORT latch drains FIRST and outranks the slot.
         * Any frame still in the slot arrived BEFORE the latched ABORT
         * (nothing new enters the slot while the latch is armed), so
         * it is stale by definition — discard it without processing:
         * a pending BEGIN would otherwise re-arm a session the engine
         * just killed and wedge the NEXT session's BEGIN with BUSY. */
        if (s_abort_pend) {
            s_abort_pend = false;
            if (s_rx_full) {
                ESP_LOGW(TAG, "stale pending OTA frame (type 0x%02x) "
                         "discarded — latched ABORT outranks it",
                         s_rx.type);
                s_rx_full = false;
            }
            on_abort(s_abort_reason);
            continue;
        }
        if (s_buskey_full) {
            /* v5.11 wave-7 F4: the pairing-time K_ota_bus enroll —
             * drained BEFORE the streaming slot (a pairing never
             * overlaps a stream: the export fires the moment the
             * sealed payload lands) and WITHOUT `continue`, so a
             * streaming frame that shares this wake is still served
             * below. */
            uint8_t key[32];
            memcpy(key, s_buskey_pend, 32);
            s_buskey_full = false;
            on_bus_key(key);
            memset(key, 0, sizeof(key));
        }
        if (!s_rx_full) {
            continue;   /* spurious wake: nothing queued */
        }
        ota_rx_msg_t m = s_rx;   /* consume before the next frame may land */
        s_rx_full = false;

        switch (m.type) {
        case BUS_T_OTA_BEGIN:
            if (m.len >= sizeof(bus_ota_begin_t)) {
                bus_ota_begin_t b;
                memcpy(&b, m.body, sizeof(b));
                on_begin(&b);
            }
            break;
        case BUS_T_OTA_BLOCK: {
            /* body: seq u32 | len u16 | data[len]; on_stream_frame
             * already proved len == m.len - 6. */
            bus_ota_block_t h;
            memcpy(&h, m.body, 6);
            on_block(h.seq, h.len, m.body + 6);
            break;
        }
        case BUS_T_OTA_COMMIT:
            if (m.len >= sizeof(bus_ota_commit_t)) {
                bus_ota_commit_t c;
                memcpy(&c, m.body, sizeof(c));
                on_commit(&c);
            }
            break;
        case BUS_T_OTA_ABORT:
            if (m.len >= 1) {
                on_abort(m.body[0]);
            }
            break;
        default:
            break;
        }
    }
}

/* bus_client RX entry point for the four §18.4 streaming frames. Runs
 * in the bus rx task: validate cheaply (the EXACT body-size gate
 * below), copy at most one frame into the slot, notify the ota task —
 * never blocks, never writes flash. */
void ota_update_on_stream_frame(uint8_t type, const uint8_t *body,
                                uint16_t len)
{
    ota_ensure_init();

    /* D1-b: EXACT body-size admission BEFORE the mailbox copy — the
     * bus can deliver up to 1094-byte bodies (BUS_RX_MAX 1104 minus
     * the 10-byte frame overhead), while the slot's body is 1030
     * bytes, so a forged CRC-valid BEGIN with a 1094-byte body used to
     * pass the old lower-bound check and overflow 64 bytes past s_rx
     * BEFORE any MAC check ran. Malformed sizes are dropped without
     * acknowledgement (T2). Shared inline: the host test compiles
     * this exact gate, so firmware and test cannot drift. */
    if (!bus_ota_frame_len_ok(type, body, len)) {
        return;
    }

    if (!s_task) {
        /* First streaming frame ever: the handler task is created here
         * (this runs only in the bus rx task — no create race). */
        if (xTaskCreate(ota_stream_task, "ota_stream", 8192, NULL, 5,
                        &s_task) != pdPASS) {
            ESP_LOGE(TAG, "ota task alloc failed — frame dropped");
            return;
        }
    }
    if (type == BUS_T_OTA_ABORT && s_rx_full) {
        /* D1-c: an incoming ABORT outranks a frame still pending in
         * the slot — the engine that just gave up must not leave a
         * stale BEGIN behind to re-arm a dead session. Overwriting the
         * slot directly would race the ota task's consume copy, so
         * the eviction rides the latch: the ota task drains it first
         * and discards whatever the slot holds (it predates the
         * ABORT). */
        s_abort_reason = body[0];
        s_abort_pend = true;
        xTaskNotifyGive(s_task);
        return;
    }
    if (s_rx_full) {
        /* Stop-and-wait violation (bus_proto.h §18.4): drop, never
         * overwrite an unconsumed frame. */
        return;
    }
    s_rx.type = type;
    s_rx.len = len;
    memcpy(s_rx.body, body, len);
    s_rx_full = true;
    xTaskNotifyGive(s_task);
}

/* ---- update offers (BUS_T_OTA_AVAIL) ------------------------------------- */

void ota_update_on_avail(const bus_ota_avail_t *a)
{
    ota_ensure_init();

    /* v5.5 (D4): the offer version is MAC-covered — verify under
     * K_ota_bus ("otaavail"||ver_le(4), bus_proto.h) BEFORE acting on
     * it; any unauthenticated offer is dropped without
     * acknowledgement. */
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
    if (!bus_ota_ver_ok(installed, ver)) {
        ESP_LOGI(TAG, "update offer ver %u <= installed %u — refused "
                 "(downgrade guard)", (unsigned)ver, (unsigned)installed);
        return;
    }
    if (s_active) {
        ESP_LOGW(TAG, "update offer ver %u skipped — a stream is running",
                 (unsigned)ver);
        return;
    }

    /* D1: the P4 has no network, so it does not download — it asks the
     * engine (which owns WiFi/LWIP/TLS) to stream the image (§18.4).
     * The START frame is MACed under K_ota_bus ("otastart"||ver_le(4),
     * bus_proto.h) so only a paired P4 can make the engine spend its
     * TLS stack on a download; the P4 alone knows its installed ver,
     * so the trigger stays exactly where it was in the direct-path
     * days — only the transport moved to the engine. */
    bus_ota_start_t s;
    s.ver = ver;
    uint8_t smsg[12];
    size_t slen = bus_ota_start_mac_msg(smsg, ver);
    if (hmac_compute(k_bus, smsg, slen, s.hmac) != PSA_SUCCESS) {
        ESP_LOGE(TAG, "OTA_START HMAC failed — offer dropped");
        return;
    }
    bus_client_ota_start(&s);
    ESP_LOGI(TAG, "update offer ver %u accepted — engine asked to stream",
             (unsigned)ver);
}
