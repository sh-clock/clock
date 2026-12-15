#pragma once
/*
 * bus_proto.h — P4 <-> C61 UART RPC framing (protocol v5.5 §18.4).
 *
 * v5.5 change: OTA key-rollback replay fix (D2 audit) + MACed update
 * offers (D4 audit). bus_ota_key_t grew a trailing `uint32_t epoch`
 * (96 -> 100 bytes) — a monotonic counter MAC-bound into BOTH domain
 * proofs, so a replayed/reordered frame can no longer roll an
 * installed key back (the P4 refuses epoch <= installed before it
 * even looks at the MACs). BUS_T_OTA_AVAIL grew from a bare u32 to
 * bus_ota_avail_t (ver u32 + hmac[32] under K_ota_bus, domain
 * "otaavail"||ver_le(4)) — the offer version is now actually covered
 * by the MAC the docs promised. Both bodies are appended-to with the
 * receiver size checks grown to match (bus_client.c), so the wire
 * frame version (BUS_VERSION 1) is unchanged; a stale v5.4 peer's
 * short frame simply fails the size check / MAC and is dropped
 * without acknowledgement.
 *
 * v5.1 change: bus_event_t gained a trailing `flags` byte — bit0
 * carries the alarm's require_exit so an engine-relayed RING can
 * escalate on the P4 (5-min re-rings until exit proof, §11). The byte
 * is appended, so an old 81-byte EVENT frame is still parseable
 * (flags reads 0).
 *
 * v5.2 change: the X25519 setup channel (bootstrap). Two new frames,
 * BUS_T_SETUP_ANNOUNCE (engine->app) and BUS_T_SETUP_REQUEST
 * (app->engine), see bus_setup_announce_t / bus_setup_request_t.
 *
 * v5.3 change: SETUP_REQUEST may carry optional TRAILING TLVs after the
 * fixed 80-byte v5.2 body — sealed WiFi credentials for the engine
 * (wifi_ssid/wifi_pass, AES-256-GCM under the setup K_aes), see the
 * "v5.3 setup TLVs" block below. Trailing + optional keeps both old
 * directions parseable: a v5.2 engine ignores the bytes after 80, and
 * a v5.3 engine pairs an old app that sends none (stays offline —
 * honest degradation, unchanged from v5.2).
 *
 * v5.3 relay note (no wire change): the §10 WS event payload carries
 * only the alarm id, so the C61 relays EVENT frames with flags=0 and
 * empty date/occ. The P4 back-fills require_exit AND the occurrence
 * date from its row cache (bus_client.c BUS_T_EVENT) — the same
 * authority the alarm engine reads (§18.3) — so a relayed ring keys
 * into the escalation dedup exactly like a locally-originated one;
 * wire fields keep precedence when the server grows them. occ stays
 * empty on the P4: it is an HMAC under K_c2u (C61-only, §18.2), no
 * P4 consumer reads it, and the dedup/exit-proof match key on
 * (alm, date).
 *
 * "RPC: versioned framed messages over UART (>= 2 Mbaud; SDIO for
 *  headroom). Sketch: engine -> app : CONFIG_VER(ep), ROWS_BATCH
 *  (plaintext rows), EVENT(ring/silenced/snoozed), PRESENCE, TIME,
 *  NET_STATE(up/down, rssi), OTA_BLOCK(img, off), SAS_SHOW(digits)
 *  app -> engine : ROWS_ACK, TELEMETRY(batt, charging, state),
 *  EXIT_PROOF(alm, date), OTA_BEGIN/COMMIT, SAS_CONFIRM(ok)"
 *
 * Wire format (little-endian, CRC-32 protected):
 *   magic(2) 0xBE 0xEF | ver u8 =1 | type u8 | len u16 LE | body[len] | crc32 u32 LE
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BUS_MAGIC0 0xBE
#define BUS_MAGIC1 0xEF
#define BUS_VERSION 1
/* Protocol revision v5.x as major<<8|minor — bumped to 0x0505 by the
 * OTA epoch/MAC change above (see the change log). This is the LOGICAL
 * protocol revision carried in the docs, NOT the wire frame version:
 * v5.x bodies are appended-to and stay parseable, so BUS_VERSION above
 * stays 1 and no frame field carries this number. */
#define BUS_PROTO_VER 0x0505
#define BUS_FRAME_OVERHEAD 10              // magic(2)+ver+type+len(2)=6 header + crc(4) after body
#define BUS_BODY_MAX 65535                 // len is u16
#define BUS_UART_BAUD 2000000              // ">= 2 Mbaud" per §18.4

/* Frame types: engine -> app */
#define BUS_T_CONFIG_VER   0x01             // u32 ep
#define BUS_T_ROWS_BATCH   0x02             // rows_bundle_t
#define BUS_T_EVENT        0x03             // bus_event_t
#define BUS_T_PRESENCE     0x04             // u8 present
#define BUS_T_TIME         0x05             // bus_time_t
#define BUS_T_NET_STATE    0x06             // bus_net_state_t
#define BUS_T_OTA_BLOCK     0x07             // bus_ota_block_t
#define BUS_T_SAS_SHOW     0x08             // 6 ASCII digits + NUL
#define BUS_T_HEARTBEAT    0x09             // u8 engine state flags: bit0 provisioned,
                                             // bit1 radios_suspended (body len 1)
#define BUS_T_SETUP_ANNOUNCE 0x0A           // bus_setup_announce_t (v5.2, engine unpaired)
/* app -> engine */
#define BUS_T_ROWS_ACK     0x81             // u32 max_id_stable
#define BUS_T_TELEMETRY    0x82             // bus_telemetry_t
#define BUS_T_EXIT_PROOF   0x83             // bus_exit_proof_t
#define BUS_T_OTA_BEGIN    0x84             // u32 total_len, u8 slot
#define BUS_T_OTA_COMMIT   0x85             // empty
#define BUS_T_SAS_CONFIRM  0x86             // u8 ok
#define BUS_T_SETUP_REQUEST 0x87            // bus_setup_request_t (v5.2) + optional wifi TLVs (v5.3)
/* engine -> app, protocol v5.4/v5.5 (OTA updates; see the v5.4 block below) */
#define BUS_T_OTA_KEY   0x0B             // bus_ota_key_t (Ed25519 verify key provisioning, epoch-MACed v5.5)
#define BUS_T_OTA_AVAIL 0x0C             // bus_ota_avail_t (v5.5: ver + HMAC, Worker offers an update)

/* --- X25519 setup channel (protocol v5.2 bootstrap) ---------------------
 *
 * User plan: "QR code generated on the esp32 c61, sent to p4 and
 * displayed. AES key generated on esp32 c61, saved to nvs, NO
 * encryption." The QR itself carries plaintext (out-of-channel
 * artifact for the phone); the AES key never crosses the wire — BOTH
 * sides derive it locally:
 *
 *   shared = X25519(local_priv, remote_pub)
 *            (PSA ECDH, PSA_ECC_FAMILY_MONTGOMERY @255 bits = X25519;
 *             native mbedTLS, no custom math)
 *   K_hmac = HKDF-SHA256(ikm=shared, salt=n1||n2, info="clock-v5/setup/hmac")
 *   K_aes  = HKDF-SHA256(ikm=shared, salt=n1||n2, info="clock-v5/setup/aes")
 *            -> AES1 (C61 WS/row channel key, stored in NVS)
 *   K_auth = HKDF-SHA256(ikm=shared, salt=n1||n2, info="clock-v5/setup/auth")
 *            -> AUTH_CLOCK bearer
 *
 * Flow: while unprovisioned the C61 broadcasts SETUP_ANNOUNCE (its
 * static X25519 pub + a per-session nonce + the human password that
 * rides along because the QR is generated on the C61 and rendered on
 * the P4). The P4 answers SETUP_REQUEST with a fresh EPHEMERAL X25519
 * pub + its own nonce2 + HMAC-SHA256(K_hmac, n1||n2) — key
 * confirmation that both sides derived the same shared secret. The C61
 * verifies (wrong MAC => silently DROPPED, never acknowledged) and
 * installs K_aes/K_auth in NVS; the P4 discards its copies (§18.2: P4
 * holds no keys). Pairing success reaches the P4 via HEARTBEAT bit0.
 *
 * Security properties (user): the Worker only ever sees ciphertext; a
 * row/WS frame sealed under a different key fails its GCM tag and is
 * dropped without acknowledgement; replays are harmless — the
 * announce nonce is fixed per pairing session and the derived keys are
 * bound to both nonces, so a bit-identical replayed SETUP_REQUEST
 * re-installs the very same key, and a stale one fails the MAC.
 */

/* --- OTA updates (protocol v5.4, extended in v5.5) ----------------------
 *
 * Spec: "Clock can be updated via OTA, keys are retained across
 * firmware versions." Two new engine->app frames (the app->engine
 * OTA_BEGIN/OTA_COMMIT ids stay reserved for the future bus-streaming
 * download path, §18.4):
 *
 *   BUS_T_OTA_KEY   0x0B  bus_ota_key_t   — Ed25519 verify-key provisioning
 *   BUS_T_OTA_AVAIL 0x0C  bus_ota_avail_t — Worker offers update (v5.5: MACed)
 *
 * Key provisioning MAC (mirrors the v5.2/v5.3 setup derivation):
 *   K_ota_bus = HKDF-SHA256(ikm=X25519 shared, salt=n1||n2,
 *                           info="clock-v5/ota/bus")
 * derived at pairing on BOTH sides alongside K_aes/K_auth — engine:
 * setup_channel_on_request stores it in NVS "clock"/"ota_bus"; P4:
 * setup_channel_on_announce passes it to ota_update_enroll_bus_mac()
 * (NVS "otakey"/"busmac"). The P4 keeps exactly ONE secret from the
 * pairing — the OTA bus MAC guarding only these control frames
 * (§18.2 "P4 holds no [sync] keys" is untouched).
 *
 * The engine cannot know whether the P4 already has a key installed,
 * so the frame carries BOTH domain proofs and the P4 checks the one
 * matching its state (it alone enforces the sticky rule):
 *   first install: hmac_set = HMAC-SHA256(K_ota_bus, "otakey"||epoch_le(4)||pub)
 *   rotation:      hmac_rot = HMAC-SHA256(K_ota_bus, "otakey-rot"||epoch_le(4)||pub)
 *
 * v5.5 anti-rollback epoch (D2): `epoch` is a MONOTONIC counter the
 * engine draws from NVS "otakey"/"epoch" (incremented on every relay)
 * and the P4 mirrors in the same namespace. The P4 refuses any frame
 * whose epoch is NOT strictly greater than its installed one — a
 * fresh device has no epoch installed (reads 0), so its first
 * install needs epoch >= 1 — and BOTH domains require it. Combined
 * with the epoch being MAC-bound into both proofs, a replayed or
 * reordered frame — first-install OR rotation, whatever MAC it
 * carries — can never install or roll the key: a replay of the frame
 * that installed key N cannot bring back key N-1, and cannot
 * re-install N either (same epoch = refused). The rotation MAC
 * cannot bind the current key bytes because the relaying engine
 * never learns the installed key — domain separation plus the
 * monotonic epoch are the strongest proofs that cross the bus. A
 * failed MAC or a stale (<= installed) epoch is dropped without
 * acknowledgement (T2 posture, like a failed SETUP_REQUEST).
 *
 * Update offers (D4, v5.5): BUS_T_OTA_AVAIL used to carry a bare,
 * unauthenticated ver u32 while the docs claimed "these control
 * frames" were MAC-covered. Now the body is bus_ota_avail_t: ver
 * plus HMAC-SHA256(K_ota_bus, "otaavail"||ver_le(4)). The P4
 * verifies the HMAC BEFORE acting on the offer; unauthenticated
 * offers are dropped without acknowledgement. A v5.4-era 4-byte
 * offer body fails the receiver's size check (>= 36) and is dropped.
 */
typedef struct __attribute__((packed)) {
    uint8_t pub[32];       /* new Ed25519 verify key (raw 32B) */
    uint8_t hmac_set[32];  /* HMAC over "otakey"||epoch_le(4)||pub */
    uint8_t hmac_rot[32];  /* HMAC over "otakey-rot"||epoch_le(4)||pub */
    uint32_t epoch;        /* v5.5: monotonic key epoch, LE. Appended so a
                            * v5.4 parser (96-byte size check) still copies
                            * its 96 bytes safely — it then fails the MAC
                            * (the new proofs cover the epoch) and drops. */
} bus_ota_key_t;           /* 100 bytes since v5.5 (was 96) */

typedef struct __attribute__((packed)) {
    uint32_t ver;          /* offered image version (LE, > 0) */
    uint8_t  hmac[32];     /* HMAC-SHA256(K_ota_bus, "otaavail"||ver_le(4)) */
} bus_ota_avail_t;         /* 36 bytes (v5.5; was a bare u32 in v5.4) */

/* Build the exact HMAC message for a BUS_T_OTA_KEY domain proof:
 * msg = domain || epoch_le(4) || pub. Shared by BOTH personalities
 * (engine seals, P4 verifies) so the two sides cannot diverge on the
 * byte layout. out must hold strlen(domain) + 36 bytes; returns the
 * message length. */
static inline size_t bus_ota_key_mac_msg(uint8_t *out, const char *domain,
                                         size_t domain_len, uint32_t epoch,
                                         const uint8_t pub[32])
{
    memcpy(out, domain, domain_len);
    out[domain_len]      = (uint8_t)(epoch);
    out[domain_len + 1]  = (uint8_t)(epoch >> 8);
    out[domain_len + 2]  = (uint8_t)(epoch >> 16);
    out[domain_len + 3]  = (uint8_t)(epoch >> 24);
    memcpy(out + domain_len + 4, pub, 32);
    return domain_len + 4 + 32;
}

/* Build the exact HMAC message for a BUS_T_OTA_AVAIL offer:
 * msg = "otaavail" || ver_le(4). out must hold 12 bytes. */
static inline size_t bus_ota_avail_mac_msg(uint8_t out[12], uint32_t ver)
{
    memcpy(out, "otaavail", 8);
    out[8]  = (uint8_t)(ver);
    out[9]  = (uint8_t)(ver >> 8);
    out[10] = (uint8_t)(ver >> 16);
    out[11] = (uint8_t)(ver >> 24);
    return 12;
}

/* v5.5 monotonic key-epoch gate: a frame's epoch must be STRICTLY
 * greater than the installed one. A fresh device reads installed=0,
 * so its first install requires epoch >= 1. Host-testable (pure). */
static inline bool bus_ota_epoch_ok(uint32_t installed_epoch,
                                    uint32_t frame_epoch)
{
    return frame_epoch > installed_epoch;
}

typedef struct __attribute__((packed)) {
    uint8_t pub[32];    /* C61 static X25519 public key (Montgomery
                         * u-coordinate, little-endian, 32B) */
    uint8_t nonce[16];  /* n1: C61 nonce, fixed for the pairing session */
    char    pass[33];   /* human password base32(20B rand), NUL-padded —
                         * rides on the announce (QR payload material) */
} bus_setup_announce_t;

typedef struct __attribute__((packed)) {
    uint8_t pub[32];    /* P4 ephemeral X25519 public key */
    uint8_t nonce[16];  /* n2: P4 nonce, fresh per request */
    uint8_t hmac[32];   /* HMAC-SHA256(K_hmac, n1||n2) key confirmation */
} bus_setup_request_t;   /* exactly 80 bytes — v5.3 TLVs may follow */

/* --- v5.3 setup TLVs: WiFi provisioning over SETUP_REQUEST ---------------
 *
 * Problem (WORKLOG top open item): v5.2 pairing delivers the sync keys
 * but NOT the WiFi credentials, so a fresh engine pairs and then stays
 * offline — net_client.c reads NVS "clock"/wifi_ssid+wifi_pass and
 * nothing ever wrote them. v5.3 appends OPTIONAL TLVs after the 80-byte
 * v5.2 body:
 *
 *   TLV: type u8 | len u8 | value[len]
 *   0x01 WIFI_SSID: value = nonce(12) || AES-256-GCM_{K_aes}(ssid)[ct||tag(16)]
 *   0x02 WIFI_PASS: value = nonce(12) || AES-256-GCM_{K_aes}(pass)[ct||tag(16)]
 *
 * ssid <= 32 bytes, pass <= 64 bytes (length-prefixed by the TLV len:
 * len = 12 + pt_len + 16, so 28..60 / 28..92). K_aes is the SAME HKDF
 * output the engine installs as AES1 — only the engine that completed
 * the X25519+HMAC handshake can unseal. GCM AAD = n1||n2 (binds the
 * sealed creds to this pairing session, mirroring the HKDF salt; the
 * 12-byte nonce is fresh per seal). The SSID/pass are user PII: they
 * MUST NOT cross the UART/QR paths plaintext — hence AES-GCM, while
 * the v5.2 announce/request bodies stay exactly as they were (the QR
 * password remains out-of-channel by design).
 *
 * Parser rules (engine, setup_channel.c): the fixed body always comes
 * first; TLVs are walked with bus_setup_tlv_next(); unknown types are
 * SKIPPED (self-describing length, forward tolerant); a malformed
 * stream stops the walk; a failed GCM tag drops the credentials but
 * NOT the pairing (the HMAC proof already validated the requester). */
#define BUS_SETUP_TLV_WIFI_SSID 0x01
#define BUS_SETUP_TLV_WIFI_PASS 0x02
#define BUS_SETUP_WIFI_SSID_MAX 32
#define BUS_SETUP_WIFI_PASS_MAX 64
/* worst-case TLV area on a v5.3 request:
 * 2+(12+32+16) + 2+(12+64+16) = 156 bytes after the 80-byte body */
#define BUS_SETUP_TLV_AREA_MAX \
    (2 + 12 + BUS_SETUP_WIFI_SSID_MAX + 16 + 2 + 12 + BUS_SETUP_WIFI_PASS_MAX + 16)

/* Append one TLV (type | len | value) to out. Returns bytes written
 * (2 + value_len), 0 if it does not fit in cap. Pure framing — no
 * crypto here; callers seal the value first. */
size_t bus_setup_tlv_encode(uint8_t type, const uint8_t *value,
                            uint8_t value_len, uint8_t *out, size_t cap);

/* Walk a TLV stream: reads the TLV at buf[*off], sets *value to point
 * INTO buf (value_len bytes), advances *off past the whole TLV.
 * Returns 0 on success, -1 on a malformed/truncated stream (*off left
 * untouched). A zero value_len is legal (empty plaintext). */
int bus_setup_tlv_next(const uint8_t *buf, size_t len, size_t *off,
                       uint8_t *type, const uint8_t **value,
                       uint8_t *value_len);

/* QR payload format (P4-renders, phone-scans, out-of-channel, NOT
 * encrypted):  "shclock1|" <32-char base32 password> "|" <64-char hex
 * pub>  = 106 bytes. Phone-side meaning: sign on with the QR (or the
 * typed password) to pair + instantly sync. */
#define BUS_SETUP_QR_PREFIX "shclock1"

typedef struct __attribute__((packed)) {
    uint32_t epoch_s;     // unix seconds (NMEA-set)
    uint32_t subsec;      // 0 — PPS discipline handled on the P4 side
    int32_t  tz_offset;   // seconds east of UTC, fixed home TZ
} bus_time_t;

typedef struct __attribute__((packed)) {
    uint8_t  up;          // 0 down / 1 up
    int8_t   rssi;        // dBm
} bus_net_state_t;

typedef struct __attribute__((packed)) {
    uint8_t  battery;     // percent, 0xFF unknown
    uint8_t  charging;    // bool
    uint8_t  state;       // clock_mode_t as u8
} bus_telemetry_t;

typedef struct __attribute__((packed)) {
    uint8_t  kind;        // clock_alarm_event_kind_t
    char     alm[48];     // "alm:{uuid}" NUL-padded
    char     date[11];    // "YYYY-MM-DD"
    char     occ[17];     // hex16
    uint32_t ts;
    uint8_t  flags;       // v5.1, trailing: see BUS_EVENT_F_* below
} bus_event_t;

/* bus_event_t.flags bits */
#define BUS_EVENT_F_REQUIRE_EXIT 0x01   // alarm.require_exit (§11 escalation)

typedef struct __attribute__((packed)) {
    char     alm[48];
    char     date[11];
    char     occ[17];
} bus_exit_proof_t;

typedef struct __attribute__((packed)) {
    uint32_t offset;
    uint32_t len;
    uint8_t  data[1024];   // OTA chunk; frame body max 65535, 1KiB chosen
} bus_ota_block_t;

/* ROWS_BATCH body: count u16 then count * bus_row_t (packed, u16 blob_len
 * includes the JSON plaintext; the engine already decrypted it — §18.3
 * "the alarm engine fires from a LOCAL PLAINTEXT row cache"). */
#define BUS_ROWS_BATCH_MAX 32

typedef struct __attribute__((packed)) {
    uint16_t id_len;
    uint16_t blob_len;
    uint32_t ver;
    /* followed by id[id_len] then blob[blob_len] */
} bus_row_hdr_t;

/* --- framing API (works on any transport: UART, or a loopback for tests) --- */

typedef struct {
    uint8_t  type;
    uint16_t len;
    const uint8_t *body;   // valid until next parse call
} bus_frame_t;

/* Parse one frame from a byte buffer. Returns bytes consumed (>=
 * BUS_FRAME_OVERHEAD) on success, 0 if more data needed, -1 on error
 * (bad magic/version/crc/len). Never reads past buf_len. */
int bus_frame_parse(const uint8_t *buf, size_t buf_len, bus_frame_t *out);

/* Serialize one frame into out (must hold len + BUS_FRAME_OVERHEAD).
 * Returns total bytes written. body may be NULL when len==0. */
size_t bus_frame_encode(uint8_t type, const uint8_t *body, uint16_t len, uint8_t *out);

uint32_t bus_crc32(const uint8_t *data, size_t len);   // IEEE 802.3, poly 0xEDB88320

#ifdef __cplusplus
}
#endif
