#pragma once
/*
 * bus_proto.h — P4 <-> C61 UART RPC framing (protocol v5.8 §18.4).
 *
 * v5.8 change (session 24, §8.5 conformance): the setup channel now
 * implements §8.5 EXACTLY — per-session EPHEMERAL X25519 on BOTH sides
 * (the engine's static NVS identity is gone), a single
 *   K_setup = HKDF-SHA256(ikm=X25519(shared), salt="",
 *                         info="clock-v5/setup")
 * (the v5.2 n1||n2 salt and the /hmac /aes /auth key splits are gone),
 * the SAS comparison step (SAS_SHOW/SAS_CONFIRM, first live use of the
 * reserved ids), and the CLI-sealed provisioning payload
 *   {"aes1":"<b64 32B>","auth_clock":"<hex64>"}
 * sealed as AES-256-GCM(K_setup, fresh 12B nonce, payload,
 * AAD=ASCII("setup")) — the engine unseals and persists AES1 +
 * AUTH_CLOCK to NVS. New frame id BUS_T_SETUP_SEALED (appended at the
 * END, no renumbering); SETUP_REQUEST's body shrinks to the CLI's
 * ephemeral public key (the app relays it as a courier). The P4 holds
 * NO key material and can never open the sealed blob (§18.3/§8.5
 * "the P4 never sees either value"). The v5.3 wifi TLVs are gone with
 * the P4-side crypto: home wifi credentials may ride INSIDE the CLI's
 * sealed JSON as optional "wifi_ssid"/"wifi_pass" fields (still
 * AEAD-protected — user PII never crosses the bus plaintext). See the
 * "X25519 setup channel (§8.5)" block below for the full dance.
 *
 * v5.8 K_ota_bus note (audit §18.3 finding, honest status): the v5.4
 * OTA bus MAC key was derived at pairing on BOTH sides — impossible
 * under §8.5 (the P4 no longer sees the pairing shared secret, and the
 * engine derives exactly ONE key from the session: K_setup). The OTA
 * control-frame MAC machinery (OTA_KEY/OTA_AVAIL/OTA_BEGIN/
 * OTA_COMMIT/OTA_START under K_ota_bus) is therefore UN-ENROLLABLE on
 * pairings made after v5.8 and stays functional only for pre-v5.8
 * -paired devices + the host tests; the proposed replacement
 * (phone-signed offers + old-key-signed rotations + baked-in first
 * key, P4 holds ONLY public key material) is documented in the
 * session-24 §8.5 deliverable. No OTA frame layout changed in v5.8.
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
 * v5.5 §18.4 addition (D1 closure): the bus-streaming OTA download
 * the docs always promised — the C61 engine owns WiFi/LWIP/TLS and
 * downloads the image, the P4 (no netif) writes + Ed25519-verifies
 * it. See the "bus-streaming OTA (v5.5 §18.4)" block below: OTA_BEGIN
 * /OTA_COMMIT (ids reserved since the v5.0 sketch, never sent by any
 * build) and OTA_BLOCK (dead v5.0 sketch layout, never sent either)
 * get their real bodies and directions, OTA_ACK/OTA_START/OTA_ABORT
 * are new. Still all under BUS_VERSION 1 — no existing frame layout
 * changed on the wire.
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
 *  NET_STATE(up/down, rssi), SAS_SHOW(digits), OTA_* (v5.5 §18.4:
 *  BLOCK/BEGIN/COMMIT/ABORT, see the streaming block below)
 *  app -> engine : ROWS_ACK, TELEMETRY(batt, charging, state),
 *  EXIT_PROOF(alm, date), OTA_ACK/OTA_START (v5.5 §18.4), SAS_CONFIRM(ok)"
 *
 * v5.6 WS-radar closure (session 24, §10 wiring): the sketch lists
 * EVENT(ring/silenced/snoozed) engine->app, but the alarm engine lives
 * on the P4 (§18.3) while the WS client lives on the C61 (§18.2), and
 * §10 has ring/silenced/snoozed flow CLOCK -> UI — so the emission
 * direction the wire actually needs is app->engine. Two new frames
 * (both reuse existing structs, no layout change):
 *   BUS_T_ALARM_EVENT 0x8A (app -> engine, bus_event_t): the P4 alarm
 *     engine's ring/silenced/snoozed/missed emissions, relayed to the
 *     WS radar by ws_client.c. kind is clock_alarm_event_kind_t; occ
 *     stays empty (the C61 seals it under K_c2u — the P4 holds no
 *     keys, §18.2); flags bit0 carries require_exit so the engine can
 *     track the OUTSTANDING occurrence an exit_proof must match
 *     (§10/§11). MISSED rides the same frame for the §11 status
 *     "missed" latch — it is NOT a §10 event and never becomes a WS
 *     frame.
 *   BUS_T_EXIT_PROOF_SEALED 0x0E (engine -> app, bus_exit_proof_t):
 *     the C61 sealed + validated an exit proof (a WS §10 frame from
 *     the ui, or the P4's own EXIT_PROOF sealed under K_c2u per
 *     §18.3) against the outstanding require_exit occurrence; the P4
 *     stops the escalation (§11). The clock NEVER sends exit_proof on
 *     the WS itself — §10 forbids a clock-class connection from
 *     originating it — so the local proof is validated engine-side
 *     instead of being relayed.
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
/* Protocol revision v5.x as major<<8|minor — 0x0505 by the OTA
 * epoch/MAC change, 0x0506 by the WS-radar closure frames above
 * (BUS_T_ALARM_EVENT / BUS_T_EXIT_PROOF_SEALED — additive types only,
 * no existing layout changed), 0x0507 by the chunked ROWS_BATCH
 * transport (no new frame id, no layout change for plain rows — see
 * the "v5.7 chunked ROWS_BATCH" block below), 0x0508 by the §8.5
 * setup-channel rewrite (ephemeral X25519 + K_setup + SAS + the
 * CLI-sealed provisioning payload — see the v5.8 change note above;
 * one new frame id appended at the end, no renumbering), 0x0509 by
 * the §10 ui-status PRESENCE relay (the reserved v5.0 sketch id
 * BUS_T_PRESENCE gets its real producer + consumer: engine relays the
 * phone's §10 status "state" verdict, ws_client.c maps
 * "present"/"night"->1 / "away"->0; no new frame id, no layout
 * change). This is the LOGICAL protocol revision carried in the docs,
 * NOT the wire frame version: v5.x bodies are appended-to and stay
 * parseable, so BUS_VERSION above stays 1 and no frame field carries
 * this number. */
#define BUS_PROTO_VER 0x0509
#define BUS_FRAME_OVERHEAD 10              // magic(2)+ver+type+len(2)=6 header + crc(4) after body
#define BUS_BODY_MAX 65535                 // len is u16
#define BUS_UART_BAUD 2000000              // ">= 2 Mbaud" per §18.4

/* Frame types: engine -> app */
#define BUS_T_CONFIG_VER   0x01             // u32 ep
#define BUS_T_ROWS_BATCH   0x02             // rows_bundle_t
#define BUS_T_EVENT        0x03             // bus_event_t
#define BUS_T_PRESENCE     0x04             // u8 present — §10 ui status "state"
                                              // relay (v5.9: bus_server_presence
                                              // -> bus_client.c -> alarm_engine_
                                              // phone_presence; "present"/"night"
                                              // = user home, "away" = gone)
#define BUS_T_TIME         0x05             // bus_time_t
#define BUS_T_NET_STATE    0x06             // bus_net_state_t
#define BUS_T_OTA_BLOCK     0x07             // bus_ota_block_t (v5.5 §18.4 streaming;
                                              // body 7..6+BUS_OTA_BLOCK_DATA_MAX bytes)
#define BUS_T_SAS_SHOW     0x08             // 6 ASCII digits + NUL
#define BUS_T_HEARTBEAT    0x09             // u8 engine state flags: bit0 provisioned,
                                              // bit1 radios_suspended (body len 1)
#define BUS_T_SETUP_ANNOUNCE 0x0A           // bus_setup_announce_t (v5.2, engine unpaired)
/* engine -> app, protocol v5.4/v5.5 (OTA updates; see the v5.4 block below) */
#define BUS_T_OTA_KEY   0x0B             // bus_ota_key_t (Ed25519 verify key provisioning, epoch-MACed v5.5)
#define BUS_T_OTA_AVAIL 0x0C             // bus_ota_avail_t (v5.5: ver + HMAC, Worker offers an update)
/* engine -> app, protocol v5.5 §18.4 (bus-streaming OTA; see the
 * §18.4 block below). OTA_BEGIN/OTA_COMMIT were reserved as app->
 * engine ids in the v5.0 sketch and NEVER sent by any build — v5.5
 * gives them their real engine->app bodies, so no deployed peer ever
 * sees a different frame on the wire. */
#define BUS_T_OTA_ABORT 0x0D             // u8 reason (engine tears the stream down)
#define BUS_T_EXIT_PROOF_SEALED 0x0E     // bus_exit_proof_t (v5.6: engine sealed +
                                          // validated an exit proof; P4 stops
                                          // escalation, §10/§11)
#define BUS_T_OTA_BEGIN 0x84             // bus_ota_begin_t (stream metadata + Ed25519 sig)
#define BUS_T_OTA_COMMIT 0x85            // bus_ota_commit_t (all blocks sent)
/* app -> engine */
#define BUS_T_ROWS_ACK     0x81             // u32 max_id_stable
#define BUS_T_TELEMETRY    0x82             // bus_telemetry_t
#define BUS_T_EXIT_PROOF   0x83             // bus_exit_proof_t
#define BUS_T_SAS_CONFIRM  0x86             // u8 ok (§8.5 step 3: the user compared
                                              // the SAS digits on the clock display
                                              // and the CLI; 1 = match confirmed,
                                              // 0 = mismatch — session torn down)
#define BUS_T_SETUP_REQUEST 0x87            // bus_setup_request_t (§8.5 step 1: the
                                              // app relays the CLI's EPHEMERAL X25519
                                              // public — the app is a courier, not a
                                              // pairing party; v5.8 body = pub only)
/* app -> engine, protocol v5.5 §18.4 (bus-streaming OTA) */
#define BUS_T_OTA_ACK    0x88             // bus_ota_ack_t (per-step ack / refusal)
#define BUS_T_OTA_START  0x89             // bus_ota_start_t (P4 accepts an offer, asks the
                                           // engine to stream it — the P4 alone knows its
                                           // installed ver, so it alone triggers the download)
#define BUS_T_ALARM_EVENT 0x8A            // bus_event_t (v5.6: P4 alarm engine's
                                           // ring/silenced/snoozed/missed emissions for
                                           // the WS radar, §10/§11 — occ stays empty,
                                           // the C61 seals it under K_c2u)
#define BUS_T_SETUP_SEALED 0x8B           // §8.5 step 4: the app relays the CLI's
                                           // sealed provisioning blob OPAQUELY
                                           // (nonce12 || ct || tag16, AES-256-GCM
                                           // under K_setup, AAD "setup"). Appended
                                           // at the END (no renumbering).

/* --- X25519 setup channel (§8.5, v5.8) -------------------------------------
 *
 * §8.5 verbatim (the normative source; the wire below implements it):
 *   1. CLI and clock each generate an ephemeral X25519 keypair;
 *      exchange publics.
 *   2. K_setup = HKDF-SHA256(ikm = X25519(shared), salt = "",
 *      info = "clock-v5/setup").
 *   3. SAS = first 4 bytes of HMAC-SHA256(K_setup, "sas") as 6
 *      zero-padded decimal digits, displayed on BOTH the clock's
 *      screen and the CLI; the user confirms they match. (In the
 *      split clock the engine relays the digits to the P4 display
 *      over the bus; the P4 shows them, the engine holds the secret.)
 *   4. CLI sends { "aes1":"<b64 32B>", "auth_clock":"<hex64>" }
 *      sealed as AES-256-GCM(K_setup, fresh 12B nonce, payload,
 *      AAD = "setup").
 *   5. The crypto owner persists AES1 + AUTH_CLOCK to its NVS and
 *      closes the channel. The P4 never sees either value.
 *
 * Bus realization (the C61's provisioning radio transport — SoftAP/BLE
 * per §8.5 — does not exist in this repo; the P4 relays the CLI's
 * frames over the bus as a COURIER. It cannot read anything sealed:
 * the blob is AEAD under K_setup and the P4 never holds a key that
 * could open it, not even transiently — the v5.2/v5.3 on-P4 crypto is
 * gone. §18.5's "bus is on-board and unauthenticated — physical, out
 * of scope" covers this relay; the §8.5 crypto is end-to-end between
 * CLI and C61 regardless of the courier):
 *
 *   engine -> app : SETUP_ANNOUNCE  (ephemeral pub + session id +
 *                                   QR password, while unprovisioned)
 *                   SAS_SHOW        (the 6 digits, body = 6 ASCII
 *                                   digits + NUL — public by design)
 *   app  -> engine : SETUP_REQUEST  (the CLI's ephemeral pub relay)
 *                   SAS_CONFIRM     (u8 ok — the USER's answer after
 *                                   comparing the two digit displays)
 *                   SETUP_SEALED    (the CLI's sealed blob, relayed
 *                                   opaquely)
 *
 * Engine state machine (setup_channel.c): ANNOUNCING -> [SETUP_REQUEST
 * -> derive K_setup, emit SAS_SHOW] -> AWAIT_CONFIRM -> [SAS_CONFIRM
 * ok=1] -> AWAIT_SEALED -> [SETUP_SEALED passes its GCM tag] -> paired
 * (AES1+AUTH_CLOCK in NVS, channel closed, session secrets wiped).
 * SAS_CONFIRM ok=0 (mismatch) tears the session down and draws a FRESH
 * ephemeral — a rejected session's K_setup/SAS can never be confirmed
 * afterwards. Each session is bounded by SETUP_WINDOW (60 s, §2):
 * measured from the SETUP_REQUEST, enforced lazily on every incoming
 * frame and every announce iteration; expiry tears the session down
 * with a fresh ephemeral (the channel itself stays open while the
 * engine is unprovisioned — a missed window must not brick pairing
 * until reboot, the §15 re-provision trap). A NEW SETUP_REQUEST mid-
 * session restarts the dance (CLI retry semantics).
 *
 * Security properties (§8.5/§18): per-session forward secrecy (both
 * keys ephemeral, destroyed at close); SAS gives the user a 19.9-bit
 * man-in-the-middle comparison (the transport is not authenticated);
 * the sealed payload's GCM tag is the only acceptance gate — anything
 * failing it (wrong key, tamper, wrong AAD, wrong nonce) is dropped
 * WITHOUT acknowledgement (T2/L3 posture), leaving the session armed
 * for a CLI retry; replaying a captured sealed blob re-installs the
 * same AES1/AUTH_CLOCK (harmless); no frame ever carries K_setup,
 * AES1 or AUTH_CLOCK bytes — the SAS_SHOW digits are the designed
 * user-visible leakage.
 */

/* The sealed JSON the CLI sends (§8.5 step 4 + the repo's optional
 * forward-compatible growth inside the already-opaque AEAD payload —
 * §17's "more opaque bytes, same trust model" test passes; unknown
 * fields are IGNORED by the engine, §5):
 *   REQUIRED  "aes1"       b64, decodes to EXACTLY 32 bytes
 *   REQUIRED  "auth_clock" 64 lowercase hex chars (§5 "Hex fields
 *                          lowercase" — uppercase is rejected)
 *   OPTIONAL  "wifi_ssid"  1..32 chars (engine stores it to its own
 *                          NVS clock/wifi_ssid for the deferred net
 *                          start — the v5.3 wifi feature, now riding
 *                          the CLI's seal instead of a P4-held key)
 *   OPTIONAL  "wifi_pass"  0..64 chars (empty = open network)
 * Wire body of BUS_T_SETUP_SEALED: the raw sealed blob
 *   nonce(12) || ct || tag(16)
 * relayed untouched; pt is the JSON text. Cap leaves headroom for the
 * optional extras (the spec-minimal payload is ~138 B). */
#define BUS_SETUP_SEALED_MAX 512

typedef struct __attribute__((packed)) {
    uint8_t pub[32];    /* CLI ephemeral X25519 public key (Montgomery
                         * u-coordinate, little-endian, 32B) — relayed
                         * by the app; the CLI generates it fresh per
                         * pairing session (§8.5 step 1) */
} bus_setup_request_t;  /* 32 bytes since v5.8 (was 80: the v5.2 nonce +
                        * HMAC proof are gone — key confirmation is the
                         * SAS now; trailing-field growth stays legal,
                         * receivers parse the fixed prefix) */

/* --- OTA updates (protocol v5.4, extended in v5.5) ----------------------
 *
 * Spec: "Clock can be updated via OTA, keys are retained across
 * firmware versions." Two engine->app frames:
 *
 *   BUS_T_OTA_KEY   0x0B  bus_ota_key_t   — Ed25519 verify-key provisioning
 *   BUS_T_OTA_AVAIL 0x0C  bus_ota_avail_t — Worker offers update (v5.5: MACed)
 *
 * Key provisioning MAC (v5.4 design; see the v5.8 K_ota_bus note at
 * the top of this file for the current status):
 *   K_ota_bus = HKDF-SHA256(ikm=X25519 shared, salt=n1||n2,
 *                           info="clock-v5/ota/bus")
 * was derived at pairing on BOTH sides (engine: NVS "clock"/"ota_bus";
 * P4: NVS "otakey"/"busmac"). The §8.5 rewrite (v5.8) removed the
 * P4-side derivation — the P4 is no longer a pairing party and the
 * engine derives exactly ONE session key (K_setup) — so this MAC key
 * is UN-ENROLLABLE on post-v5.8 pairings: the frame formats and the
 * verification code below are unchanged (host tests stay green, and
 * pre-v5.8-paired devices keep working), but fresh pairings cannot
 * enroll it. The replacement design is proposed in the session-24 §8.5
 * deliverable; until it lands, an un-enrolled K_ota_bus means the
 * engine refuses to relay OTA control frames (load_k_ota_bus fails
 * closed) and the P4 drops any that arrive — both sides degrade
 * honestly with a log.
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

/* --- bus-streaming OTA (protocol v5.5 §18.4, D1 closure) ------------------
 *
 * The P4 app has NO network (the C61 engine owns WiFi/LWIP/TLS), so
 * the old direct download (esp_https_ota on the P4) could never work
 * on real hardware — offers failed closed at the manifest fetch/DNS.
 * The real §18.4 split, as the docs always drew it: the ENGINE
 * downloads over its TLS stack and STREAMS the image over the bus;
 * the P4 writes it to the OTA partition, Ed25519-verifies and
 * commits. Only the transport changed — the trigger keeps today's
 * semantics (the engine relays a MACed offer, the P4 alone knows its
 * installed ver, so the P4 alone decides):
 *
 *   engine                              P4
 *   ------                              --
 *   /config ota_ver ---- OTA_AVAIL(ver,mac) -->          (existing v5.5 frame)
 *                                          MAC-verify + downgrade guard
 *                                     <-- OTA_START(ver, mac)      0x89
 *   fetch manifest (ver,size,url,sig) — on any failure: OTA_ABORT
 *                                     --> OTA_BEGIN(ver,size,sig,mac) 0x84
 *                                          MAC-verify, esp_ota_begin,
 *                                          re-check ver > installed
 *                                     <-- OTA_ACK(BEGIN, ok)          0x88
 *   stream image in BUS_OTA_BLOCK_DATA_MAX-byte chunks:
 *                                     --> OTA_BLOCK(seq, len, data)   0x07
 *                                          seq gate, esp_ota_write
 *                                     <-- OTA_ACK(BLOCK, ok, seq)
 *   (stop-and-wait: the engine sends block n+1 only after block n's
 *    ACK — at most one un-acked OTA frame exists at any instant,
 *    which is what bounds both RX sides' buffering)
 *   image complete:
 *                                     --> OTA_COMMIT(total_blocks,mac) 0x85
 *                                          size/count cross-check, mmap +
 *                                          Ed25519 verify, esp_ota_end
 *                                          (validates + frees),
 *                                          esp_ota_set_boot_partition
 *                                          (the otadata switch), NVS ver
 *                                     <-- OTA_ACK(COMMIT, ok)
 *   engine-side failure at any point: --> OTA_ABORT(reason)          0x0D
 *
 * MAC policy (K_ota_bus, the one P4-held pairing secret):
 *   - BEGIN/COMMIT/START are MACed control frames (domains
 *     "otabegin"/"otacommit"/"otastart"; messages below). A tampered
 *     one is dropped WITHOUT acknowledgement (T2 posture, like
 *     OTA_KEY/OTA_AVAIL) — the sender's retry+timeout then fails.
 *   - BLOCK bodies are NOT MACed: the image bytes are already
 *     end-to-end Ed25519-protected (sig in BEGIN covers the WHOLE
 *     image) and every bus frame carries a CRC-32 — a per-block HMAC
 *     would double the stream's crypto for no new attacker class.
 *   - ACK/ABORT are NOT MACed: they carry no key material and can
 *     only advance or stop a stream (pure denial surface); the
 *     stream itself stays authenticated end-to-end. A forged ACK can
 *     at worst make the engine skip ahead — the P4's strict seq gate
 *     then sees a gap and refuses.
 *
 * Key rotation mid-stream (session snapshot, v5.5.1): BEGIN snapshots
 * the installed verify key into the session (ota_update.c s_pub) and
 * COMMIT verifies the detached Ed25519 signature against THAT
 * snapshot, never a re-read of NVS. NVS otakey/pub+epoch still advance
 * the moment a validly MAC-proofed, epoch-fresh OTA_KEY lands (the
 * anti-rollback epoch gate is untouched), but a rotation arriving
 * while a stream is running cannot kill it — the running image was
 * signed by the BEGIN-time key, so a rotation applies to the NEXT
 * stream only. The BEGIN/COMMIT MACs stay under K_ota_bus
 * (pairing-only), unaffected.
 *
 * Reassembly rules (enforced on the P4, host-testable below):
 *   - the SEQ gate runs FIRST: block seq must EQUAL the expected seq
 *     to be written; a lower seq is a duplicate (lost-ACK retry from
 *     the engine — re-acked, NEVER rewritten: a hostile replay of an
 *     old block cannot corrupt the slot); a higher seq is a gap ->
 *     refusal + teardown. Ordering matters: a duplicate of the FINAL
 *     block would otherwise fail the size gate (written + len would
 *     exceed the BEGIN size) and kill a stream that actually landed.
 *   - written bytes must reach the BEGIN size exactly (no
 *     truncation, no over-long stream) and the block count must equal
 *     COMMIT's total_blocks before esp_ota_end is allowed to run.
 *
 * P4 admission + mailbox (D1-b/D1-c audit fixes): every §18.4 frame
 * body is size-gated BEFORE any copy into the ota task's mailbox —
 * fixed-size frames at their EXACT body size, BLOCK at a well-formed
 * 6+len with a matching len field (bus_ota_frame_len_ok, the shared
 * inline the host test compiles). The mailbox is a single slot, safe
 * under stop-and-wait, with ONE priority rule: an incoming ABORT
 * outranks a frame still pending in the slot. The engine's BEGIN ack
 * budget is deliberately long (60 s x 2 — the P4 acks BEGIN only after
 * esp_ota_begin's synchronous slot erase, typ ~2.4 s / worst ~32 s per
 * 1 MB image and worse as images grow; BLOCK/COMMIT stay 5 s x 3), so
 * an engine that gives up mid-erase sends ABORT; without the priority
 * rule that ABORT would be dropped (slot busy holding a stale retried
 * BEGIN) and the stale BEGIN would then re-arm a dead session and
 * wedge the NEXT session's BEGIN with BUSY. The P4 implements the
 * priority as an abort LATCH, never a slot overwrite (a direct
 * overwrite would race the ota task's consume copy of the slot): the
 * latch is drained FIRST and any frame still in the slot is discarded
 * as stale — it provably predates the ABORT, because nothing new
 * enters the slot while the latch is armed.
 */
#define BUS_OTA_BLOCK_DATA_MAX 1024   /* see bus_ota_block_t: fits the two
                                       * sides' 1104-byte RX body buffers
                                       * (bus_client.c/bus_server.c) with
                                       * margin; 1024 = natural flash
                                       * write granularity */

typedef struct __attribute__((packed)) {
    uint32_t ver;          /* image version from the manifest (LE, > 0) */
    uint32_t size;         /* EXACT image byte count (LE) */
    uint8_t  sig[64];      /* detached Ed25519 signature over the raw
                            * image, same domain as the retired direct
                            * path (ota_update.c) */
    uint8_t  hmac[32];     /* HMAC-SHA256(K_ota_bus,
                            * "otabegin"||ver_le(4)||size_le(4)) */
} bus_ota_begin_t;         /* 104 bytes */

typedef struct __attribute__((packed)) {
    uint32_t total_blocks; /* BLOCK frames the engine sent (LE) */
    uint8_t  hmac[32];     /* HMAC-SHA256(K_ota_bus,
                            * "otacommit"||ver_le(4)||total_blocks_le(4))
                            * — ver is the BEGIN ver (session state) */
} bus_ota_commit_t;        /* 36 bytes */

/* BLOCK frame body: seq u32 | len u16 | data[len]. The wire body is
 * 6 + len bytes (7..1030) — data is NOT zero-padded to the struct
 * size, so the receiver must size-check the FRAME BODY, not
 * sizeof(bus_ota_block_t), and require len == body_len - 6. 1024 was
 * chosen as the largest power-of-two body that fits the 1104-byte RX
 * body buffers both bus personalities compile with (1040 wire bytes
 * incl. CRC overhead, 74 bytes margin). */
typedef struct __attribute__((packed)) {
    uint32_t seq;          /* 0-based, strictly +1 per frame */
    uint16_t len;          /* valid bytes in data[]: 1024 except
                            * possibly the final block's tail */
    uint8_t  data[BUS_OTA_BLOCK_DATA_MAX];
} bus_ota_block_t;         /* 1030 bytes (wire bodies are 6+len) */

/* what field of bus_ota_ack_t */
#define BUS_OTA_ACK_BLOCK  0
#define BUS_OTA_ACK_BEGIN  1
#define BUS_OTA_ACK_COMMIT 2

/* OTA_ACK.status (P4) / internal refusal codes. The P4's refusals all
 * ride an ACK (every step it can refuse has an ack slot); the engine
 * aborts the stream on any nonzero status. */
#define BUS_OTA_E_OK        0x00
#define BUS_OTA_E_BUSY      0x81  /* P4: a stream is already active */
#define BUS_OTA_E_DOWNGRADE 0x82 /* P4: ver <= installed (sticky guard) */
#define BUS_OTA_E_NOKEY     0x83  /* P4: no Ed25519 verify key enrolled */
#define BUS_OTA_E_BADSEQ    0x84  /* P4: block seq gap / malformed body */
#define BUS_OTA_E_FLASH     0x85  /* P4: esp_ota_begin/write/end failed */
#define BUS_OTA_E_VERIFY    0x86  /* P4: size/blocks mismatch or the
                                   * Ed25519 signature is INVALID */

/* OTA_ABORT.reason (engine side; the P4 tears its session down). */
#define BUS_OTA_A_MANIFEST   0x01  /* manifest fetch/parse failed */
#define BUS_OTA_A_DOWNLOAD   0x02  /* image download failed / short / HTTP */
#define BUS_OTA_A_ACKTIMEOUT 0x03  /* P4 never acked a frame (per-step
                                    * tries: 3 for BLOCK/COMMIT, 2 for
                                    * the erase-bound BEGIN) */

typedef struct __attribute__((packed)) {
    uint8_t  what;         /* BUS_OTA_ACK_*: which step is acked */
    uint8_t  status;       /* BUS_OTA_E_OK or the refusal code */
    uint32_t seq;           /* block seq echoed (block acks; else 0) */
} bus_ota_ack_t;            /* 6 bytes */

typedef struct __attribute__((packed)) {
    uint32_t ver;           /* the accepted offer's ver (LE) */
    uint8_t  hmac[32];      /* HMAC-SHA256(K_ota_bus, "otastart"||ver_le(4)) */
} bus_ota_start_t;          /* 36 bytes */

/* Build the exact HMAC messages for the MACed streaming control
 * frames (shared by BOTH personalities, like the key/avail builders
 * above, so the two sides cannot diverge on the byte layout). */
static inline size_t bus_ota_begin_mac_msg(uint8_t out[16], uint32_t ver,
                                           uint32_t size)
{
    memcpy(out, "otabegin", 8);
    out[8]  = (uint8_t)(ver);
    out[9]  = (uint8_t)(ver >> 8);
    out[10] = (uint8_t)(ver >> 16);
    out[11] = (uint8_t)(ver >> 24);
    out[12] = (uint8_t)(size);
    out[13] = (uint8_t)(size >> 8);
    out[14] = (uint8_t)(size >> 16);
    out[15] = (uint8_t)(size >> 24);
    return 16;
}

static inline size_t bus_ota_commit_mac_msg(uint8_t out[17], uint32_t ver,
                                           uint32_t total_blocks)
{
    memcpy(out, "otacommit", 9);
    out[9]  = (uint8_t)(ver);
    out[10] = (uint8_t)(ver >> 8);
    out[11] = (uint8_t)(ver >> 16);
    out[12] = (uint8_t)(ver >> 24);
    out[13] = (uint8_t)(total_blocks);
    out[14] = (uint8_t)(total_blocks >> 8);
    out[15] = (uint8_t)(total_blocks >> 16);
    out[16] = (uint8_t)(total_blocks >> 24);
    return 17;
}

static inline size_t bus_ota_start_mac_msg(uint8_t out[12], uint32_t ver)
{
    memcpy(out, "otastart", 8);
    out[8]  = (uint8_t)(ver);
    out[9]  = (uint8_t)(ver >> 8);
    out[10] = (uint8_t)(ver >> 16);
    out[11] = (uint8_t)(ver >> 24);
    return 12;
}

/* Downgrade gate for offers/BEGINs (LE ver u32, monotonic versions):
 * strictly greater than the installed record wins. The P4 re-checks
 * this at BEGIN (the manifest ver may differ from the offered one).
 * Host-testable (pure). */
static inline bool bus_ota_ver_ok(uint32_t installed, uint32_t offer)
{
    return offer > installed;
}

/* P4 BLOCK admission, pure of flash/NVS. Host-testable (pure). */
typedef enum {
    BUS_OTA_RX_WRITE = 0,   /* seq == expected: write it, expected++ */
    BUS_OTA_RX_DUP,          /* seq <  expected: already-written retry
                              * (lost ACK) — re-ack, NEVER rewrite */
    BUS_OTA_RX_GAP,          /* seq >  expected: refuse + abort */
} bus_ota_rx_action_t;

static inline bus_ota_rx_action_t bus_ota_block_seq_check(uint32_t expected,
                                                          uint32_t seq)
{
    if (seq == expected) {
        return BUS_OTA_RX_WRITE;
    }
    return seq < expected ? BUS_OTA_RX_DUP : BUS_OTA_RX_GAP;
}

/* A block body's len is admissible iff it carries at least one byte,
 * does not exceed the fixed data[] size, and does not push the stream
 * past the BEGIN size (over-long streams are caught here per block;
 * truncation is caught at COMMIT). Host-testable (pure). */
static inline bool bus_ota_block_len_ok(uint32_t written, uint32_t size,
                                        uint16_t len)
{
    return len >= 1 && len <= BUS_OTA_BLOCK_DATA_MAX &&
           written + (uint32_t)len <= size;
}

/* §18.4 streaming-frame BODY admission (D1-b audit fix): the size
 * check the P4's bus rx task runs BEFORE copying a frame into the
 * ota task's single-slot mailbox. Fixed-size frames must arrive at
 * their EXACT wire body size — BEGIN 104, COMMIT 36, ABORT 1 — not
 * merely at least that size: the bus can deliver up to 1094-byte
 * bodies (the 1104-byte RX buffers minus the 10-byte frame overhead),
 * while the mailbox body is 1030 bytes, so a forged CRC-valid BEGIN
 * with a 1094-byte body used to pass a lower-bound check and overflow
 * 64 bytes past the mailbox BEFORE any MAC check ran. A BLOCK body is
 * variable (6 + len) but must be well-formed: 7..1030 bytes total and
 * the embedded len field must equal body_len - 6 exactly. Anything
 * else — including non-streaming frame types — is refused, so the
 * caller drops the frame without acknowledgement (T2 posture).
 *
 * Forward-compat policy (deliberate deviation): §18.4 streaming frames
 * use EXACT-size admission (BEGIN == 104, COMMIT == 36, ABORT == 1,
 * BLOCK 7..1030 with len == body-6) via bus_ota_frame_len_ok, NOT the
 * general appended-field tolerance policy stated at the top of this
 * header (trailing-field growth with receiver size checks raised to
 * match). A future firmware that appends a field to BEGIN or COMMIT
 * will therefore be REFUSED by deployed receivers. The deviation is
 * deliberate: this gate runs BEFORE the MAC check (T2:
 * admission-before-MAC — the frame is dropped before any copy or
 * crypto runs), so it must bound the mailbox copy exactly rather than
 * trust a lower bound. Growing these bodies needs a NEW frame type,
 * not an appended field.
 *
 * Shared inline: the firmware gate and the host test compile this
 * exact code, so the test cannot drift from the P4's real rule.
 * Host-testable (pure; reads body[4..5] only for BLOCK, and only
 * after 7 <= len is proven). */
static inline bool bus_ota_frame_len_ok(uint8_t type, const uint8_t *body,
                                        uint16_t len)
{
    switch (type) {
    case BUS_T_OTA_BEGIN:
        return len == sizeof(bus_ota_begin_t);
    case BUS_T_OTA_COMMIT:
        return len == sizeof(bus_ota_commit_t);
    case BUS_T_OTA_ABORT:
        return len == 1;
    case BUS_T_OTA_BLOCK: {
        if (len < 7 || len > 6 + BUS_OTA_BLOCK_DATA_MAX) {
            return false;
        }
        uint16_t blen = (uint16_t)(body[4] | ((uint16_t)body[5] << 8));
        return blen == (uint16_t)(len - 6);
    }
    default:
        return false;
    }
}

/* The stream may be committed iff every promised byte arrived, the
 * P4's block count matches the engine's COMMIT count, and at least
 * one block was sent (a zero-size image was already refused at
 * BEGIN). Host-testable (pure). */
static inline bool bus_ota_stream_complete(uint32_t size, uint32_t written,
                                           uint32_t blocks,
                                           uint32_t total_blocks)
{
    return total_blocks > 0 && written == size && blocks == total_blocks;
}

typedef struct __attribute__((packed)) {
    uint8_t pub[32];    /* C61 EPHEMERAL X25519 public key (Montgomery
                         * u-coordinate, little-endian, 32B) — drawn
                         * FRESH per pairing session (§8.5 step 1),
                         * never persisted; the private half lives only
                         * in a volatile PSA slot on the engine */
    uint8_t nonce[16];  /* pairing SESSION id (UX only: lets the app
                         * key an announce to one session; no crypto
                         * role since v5.8 — K_setup's salt is "" per
                         * §8.5 step 2) */
    char    pass[33];   /* QR password base32(20B rand), NUL-padded —
                         * out-of-channel pairing artifact for the
                         * settings panel (identifies the device to
                         * the user; the §8.5 crypto never depends on
                         * it) */
} bus_setup_announce_t;

/* --- v5.8: what replaced the v5.3 setup TLVs ------------------------------
 *
 * The v5.3 wifi TLVs (SETUP_REQUEST trailing TLVs sealed under K_aes
 * BY THE P4) are GONE: sealing them required the P4 to derive K_aes
 * from the pairing shared secret — exactly the "P4 transiently holds
 * AES1" §8.5 violation the v5.0 audit flagged. Home wifi credentials
 * now ride INSIDE the CLI's sealed JSON (optional "wifi_ssid"/
 * "wifi_pass" fields, see the §8.5 block above): still AEAD-protected
 * end-to-end, user PII never crosses the bus plaintext, and the P4
 * runs no crypto at all in the pairing path. Field length caps the
 * old TLVs carried over unchanged: */
#define BUS_SETUP_WIFI_SSID_MAX 32
#define BUS_SETUP_WIFI_PASS_MAX 64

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

/* --- v5.7 chunked ROWS_BATCH (S2 audit fix, session 24) --------------------
 *
 * A legal §12 calendar bucket carries <=16 events/day, which measures
 * ~2028 B of plaintext (125 B/event, host-proven by the S24 audit) —
 * larger than the ~1018 B a single ROWS_BATCH frame can carry inside
 * the 1094-byte bus body budget (1104-byte RX buffers on both sides
 * minus the 10-byte frame overhead). Before v5.7 the engine DROPPED
 * every oversized row (net_rows.c send cap), so a full calendar day
 * never reached the P4.
 *
 * Transport: one oversized row is sent as a SEQUENCE of ROWS_BATCH
 * frames — the wire keeps using the existing 0x02 frame id, so no
 * existing frame id changes and an unchunked row is byte-identical to
 * a v5.5-era frame (chunking only kicks in for oversized payloads;
 * every alarm/todo/small row still rides the plain single frame).
 *
 * Disambiguation: a plain batch body starts with count u16 <=
 * BUS_ROWS_BATCH_MAX (32); a chunk body starts with count ==
 * BUS_ROWS_CHUNK_FLAG (0x8000). The high bit can never appear in a
 * plain count, so the receiver tells them apart by inspection — same
 * additive philosophy as the trailing-field growth used since v5.1
 * (old frames parse unchanged; new frames are refused only by old
 * receivers, which drop the unknown count>=0x8001 body after the
 * h->blob_len guard — honest degradation, no misparse: the plain-path
 * parser reads count as u16 and simply finds no admissible rows in
 * a chunk body).
 *
 * Chunk body layout (ONE chunk per frame, engine->app):
 *   count u16          == BUS_ROWS_CHUNK_FLAG
 *   bus_row_chunk_t    id_len | chunk_off | blob_len(total) | ver
 *   id[id_len]         the FULL row id in every chunk (self-describing;
 *                      the receiver re-keys its reassembly on it)
 *   data[...]          the chunk: row blob bytes [chunk_off,
 *                      chunk_off+data_len)
 * A body is 2 + 10 + id_len + data_len bytes; id_len <= 64 and
 * data_len <= BUS_ROW_CHUNK_DATA_MAX (1018) keep the worst case at
 * exactly 1094 = the bus body budget.
 *
 * P4 reassembly rules (rows_batch_apply in row_json.c, host-tested in
 * scripts/net_selftest): a chunk at chunk_off==0 (re)starts the row;
 * a chunk whose id differs from the pending one, or whose chunk_off
 * != the contiguous bytes already held, drops the PENDING row (a
 * lost/late chunk makes the row incomplete — dropped with a log,
 * never spliced) and starts fresh only if its own chunk_off==0; the
 * row completes when held bytes == blob_len and is then fed to
 * row_parse_blob() exactly like a plain row. The reassembly buffer is
 * capped at BUS_ROW_REASM_MAX: the engine's decrypt buffer is 8192 B
 * (net_rows.c CT_MAX), so no legal chunked row can exceed it; a
 * forged blob_len above the cap is refused before any copy.
 */
#define BUS_ROWS_CHUNK_FLAG  0x8000u  /* count high bit = chunk frame */
#define BUS_ROW_ID_MAX       63       /* longest row id we accept on
                                       * the bus (id[64] incl. NUL) */
#define BUS_ROW_CHUNK_DATA_MAX 1018   /* largest chunk payload that
                                       * fits: 2+10+64+1018 = 1094 */
#define BUS_ROW_REASM_MAX     8192    /* == engine CT_MAX (net_rows.c);
                                       * caps P4-side reassembly */

typedef struct __attribute__((packed)) {
    uint16_t id_len;    /* full row id length, 1..BUS_ROW_ID_MAX */
    uint16_t chunk_off; /* byte offset of this chunk within the row blob */
    uint16_t blob_len;  /* TOTAL row blob length (> BUS_ROW_CHUNK_DATA_MAX;
                         * a smaller row must use the plain frame) */
    uint32_t ver;       /* row ver, echoed in every chunk */
} bus_row_chunk_t;      /* 10 bytes, followed by id[id_len] then data */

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
