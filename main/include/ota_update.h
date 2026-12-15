#pragma once
/*
 * ota_update.h — P4-side v5.4/v5.5 OTA update (see bus_proto.h "OTA
 * updates (protocol v5.4, extended in v5.5)" for the wire protocol and
 * key rules).
 *
 * Split of duties (§18.4): the C61 engine relays the phone-published
 * Ed25519 verify key and update offers as authenticated bus frames;
 * the APP alone owns the key, verifies signatures and writes the
 * image. The one secret the P4 keeps from a pairing is the OTA bus
 * MAC key K_ota_bus (NVS "otakey"/"busmac", enrolled at pairing by
 * setup_channel.c) — it authenticates exactly these control frames,
 * never data (§18.2 untouched).
 *
 * v5.5 coverage (both control frames fully MAC-covered under
 * K_ota_bus, message layouts shared via bus_proto.h inlines):
 *   - BUS_T_OTA_KEY: domain || epoch_le(4) || pub — the monotonic
 *     epoch (NVS "otakey"/"epoch") makes key installs/rotations
 *     replay-proof.
 *   - BUS_T_OTA_AVAIL: "otaavail" || ver_le(4) — the offered version
 *     is authenticated (it crossed the bus unauthenticated in v5.4).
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
 * "otakey"/"ver" is refused; anything newer fetches the
 * CONFIG_CLOCK_OTA_URL_BASE manifest and runs the download ->
 * Ed25519 verify -> commit flow in its own task (the bus rx task
 * must not block on TLS). An unauthenticated or stale-body (v5.4,
 * 4-byte) offer is dropped without acknowledgement. */
void ota_update_on_avail(const bus_ota_avail_t *a);

/* setup_channel_on_announce (v5.4 pairing): enroll the K_ota_bus this
 * side derived (HKDF info "clock-v5/ota/bus" over the same X25519
 * shared secret as K_aes/K_auth) into NVS "otakey"/"busmac" — the
 * only P4-held pairing secret, guarding just the OTA control frames. */
void ota_update_enroll_bus_mac(const uint8_t k_ota_bus[32]);

#ifdef __cplusplus
}
#endif
