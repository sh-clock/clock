#pragma once
/*
 * ota_update.h — P4-side v5.4/v5.5 OTA update (see bus_proto.h "OTA
 * updates" and "bus-streaming OTA (protocol v5.5 §18.4, D1 closure)"
 * for the wire protocol and key rules).
 *
 * Split of duties (§18.4): the C61 engine owns WiFi/LWIP/TLS — it
 * downloads the image and STREAMS it over the bus; the APP alone owns
 * the key, verifies the signature and writes the image (the P4 has no
 * netif; the retired direct esp_https_ota path could never work on
 * real hardware — that was defect D1). The one secret the P4 keeps
 * from a pairing is the OTA bus MAC key K_ota_bus (NVS
 * "otakey"/"busmac", enrolled at pairing by setup_channel.c) — it
 * authenticates exactly these control frames, never data (§18.2
 * untouched).
 *
 * v5.5 MAC coverage (message layouts shared via bus_proto.h inlines):
 *   - BUS_T_OTA_KEY: "otakey"/"otakey-rot" || epoch_le(4) || pub —
 *     the monotonic epoch (NVS "otakey"/"epoch") makes key installs/
 *     rotations replay-proof.
 *   - BUS_T_OTA_AVAIL: "otaavail" || ver_le(4) — the offered version
 *     is authenticated.
 *   - OTA_START (sealed BY the P4): "otastart" || ver_le(4).
 *   - OTA_BEGIN: "otabegin" || ver_le(4) || size_le(4).
 *   - OTA_COMMIT: "otacommit" || ver_le(4) || total_blocks_le(4).
 *
 * Ed25519 verification uses the vendored orlp/ed25519 ref10 subset
 * (third_party/ed25519, zlib license): mbedTLS 4.1.1 PSA has no
 * EdDSA driver, so the vendored verify-only path is the native choice.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdbool.h>
#include <stdint.h>

#include "bus_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One-time module init: psa_crypto_init() + seed NVS "otakey"/"pub"
 * from CONFIG_CLOCK_OTA_PUBKEY_HEX if the namespace is still empty
 * (64 hex chars -> 32 bytes; anything else is ignored with a log —
 * OTA then waits for a runtime BUS_T_OTA_KEY provisioning). Idempotent
 * and also run lazily by every entry point below, so callers may skip
 * it; calling it once at boot is still the honest order. */
void ota_update_init(void);

/* app_main: a successful boot (display + bus up on hw; always on sim)
 * — marks the running image valid so CONFIG_BOOTLOADER_APP_ROLLBACK
 * does not roll it back on the next reboot. */
void ota_update_boot_ok(void);

/* bus_client RX (BUS_T_OTA_KEY): HMAC-authenticated Ed25519 verify-key
 * provisioning. Sticky rule + monotonic epoch are enforced HERE, the
 * only place that knows the install state. v5.5: the frame's epoch
 * must be STRICTLY greater than the installed NVS "otakey"/"epoch"
 * (a fresh device has 0 installed, so its first install needs
 * epoch >= 1) — checked BEFORE the MAC, for install and rotation
 * alike, so no replayed frame (whatever valid MAC it carries) can
 * roll the key back. After the epoch gate: first install needs a
 * valid HMAC-SHA256(K_ota_bus, "otakey"||epoch_le(4)||pub); replacing
 * an installed key needs a valid
 * HMAC-SHA256(K_ota_bus, "otakey-rot"||epoch_le(4)||pub). A wrong MAC
 * or stale epoch is dropped without acknowledgement + an honest log
 * (T2). */
void ota_update_on_key_frame(const bus_ota_key_t *f);

/* bus_client RX (BUS_T_OTA_AVAIL): the Worker offers an update
 * (bus_ota_avail_t = ver u32 + hmac[32], v5.5). The offer is first
 * authenticated — HMAC-SHA256(K_ota_bus, "otaavail"||ver_le(4)) must
 * verify — then the downgrade guard applies: ver <= installed NVS
 * "otakey"/"ver" is refused. A NEWER offer is accepted by sending a
 * MACed BUS_T_OTA_START asking the engine to stream the image (the
 * engine owns WiFi/LWIP/TLS, §18.4); the actual stream arrives as
 * OTA_BEGIN/OTA_BLOCK/OTA_COMMIT and lands in
 * ota_update_on_stream_frame below. An unauthenticated or stale-body
 * (v5.4, 4-byte) offer is dropped without acknowledgement. */
void ota_update_on_avail(const bus_ota_avail_t *a);

/* bus_client RX entry point for the four §18.4 streaming frames
 * (OTA_BEGIN 0x84, OTA_BLOCK 0x07, OTA_COMMIT 0x85, OTA_ABORT 0x0D).
 * Runs in the bus rx task: it validates the body, copies at most one
 * frame into a single-slot mailbox and wakes the dedicated ota task
 * (stop-and-wait: the engine never has a second frame in flight
 * before an ACK, bus_proto.h §18.4). The ota task owns the session:
 * BEGIN -> MAC + downgrade re-check + esp_ota_begin; BLOCK -> strict
 * seq gate (duplicates re-ACKed, never rewritten; gaps abort) +
 * esp_ota_write; COMMIT -> size/count cross-check + mmap + Ed25519
 * verify + esp_ota_end + NVS ver update, ONLY in that order, so a
 * failed verify never touches the boot flags; ABORT -> teardown. */
void ota_update_on_stream_frame(uint8_t type, const uint8_t *body,
                                uint16_t len);

/* bus_client RX (BUS_T_OTA_BUS_KEY, v5.10 F4 / v5.11 wave-7): the
 * engine's pairing-time K_ota_bus export. Runs in the bus rx task:
 * exact-size (32) admission, copy into a one-slot pending buffer,
 * wake the ota task — no flash touched here. The ota task enrolls the
 * key via ota_update_enroll_bus_mac(), sends the proof-of-hold
 * BUS_T_OTA_BUS_KEY_ACK, and reports the result to the pairing panel
 * (setup_channel_ota_enroll_result). A frame arriving while a prior
 * key is still pending is dropped without acknowledgement (the
 * engine's ack-timeout re-export is the retry). */
void ota_update_on_bus_key_frame(const uint8_t *body, uint16_t len);

/* The P4's half of the v5.10/v5.11 pairing export: persist K_ota_bus
 * to NVS "otakey"/"busmac" — the only P4-held pairing secret, guarding
 * just the OTA control frames. Called on the ota task since v5.11 (the
 * bus rx task used to call it inline, touching flash on the hot path).
 * Returns true iff the NVS write committed. */
bool ota_update_enroll_bus_mac(const uint8_t k_ota_bus[32]);

#ifdef __cplusplus
}
#endif
