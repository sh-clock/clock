#pragma once
/*
 * bus_proto.h — P4 <-> C61 UART RPC framing (protocol v5.2 §18.4).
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

#ifdef __cplusplus
extern "C" {
#endif

#define BUS_MAGIC0 0xBE
#define BUS_MAGIC1 0xEF
#define BUS_VERSION 1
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
#define BUS_T_SETUP_REQUEST 0x87            // bus_setup_request_t (v5.2)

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
} bus_setup_request_t;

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
