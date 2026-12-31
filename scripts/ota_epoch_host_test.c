/*
 * ota_epoch_host_test.c — host proof for the v5.5 OTA key-epoch rules
 * (bus_proto.h D2/D4 audit fixes). Runs on the host with gcc + OpenSSL
 * (the firmware PSA/NVS glue is not host-extractable; what IS extracted
 * is the real protocol code): the wire layout, the shared MAC-message
 * builders and the epoch gate are the exact header code both firmware
 * personalities compile.
 *
 * Covered:
 *   1. layout: bus_ota_key_t 96 -> 100 bytes (epoch appended at offset
 *      96), bus_ota_avail_t 36 bytes, BUS_PROTO_VER 0x050B (v5.11 §9a/K_ota_bus + ack).
 *   2. bus_ota_key_mac_msg / bus_ota_avail_mac_msg byte layouts.
 *   3. bus_ota_epoch_ok matrix (strictly greater; fresh device >= 1).
 *   4. end-to-end D2 replay scenario with real HMACs (OpenSSL stands in
 *      for PSA): install at epoch 1, rotate at epoch 2, then REPLAY the
 *      old install frame (valid hmac_set AND valid hmac_rot, exactly
 *      what the engine seals on every frame) — the epoch gate must
 *      refuse it before the MAC is even consulted.
 *   5. D4: "otaavail"||ver_le(4) MAC verifies; a flipped ver byte fails.
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <openssl/hmac.h>
#include <openssl/evp.h>

#include "bus_proto.h"   /* real protocol header, host-compiled */

static int fails;

static void check(int ok, const char *name)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) {
        fails++;
    }
}

/* Engine-side seal + P4-side verify, mirroring ota_engine.c /
 * ota_update.c (PSA swapped for OpenSSL — same HMAC-SHA256). */
static void hmac_sha256(const uint8_t key[32], const uint8_t *msg,
                        size_t len, uint8_t out[32])
{
    unsigned int olen = 0;
    HMAC(EVP_sha256(), key, 32, msg, len, out, &olen);
    assert(olen == 32);
}

static int hmac_ok(const uint8_t key[32], const uint8_t *msg, size_t len,
                   const uint8_t mac[32])
{
    uint8_t ref[32];
    hmac_sha256(key, msg, len, ref);
    return CRYPTO_memcmp(ref, mac, 32) == 0;
}

static void layout_tests(void)
{
    /* revision tripwire: bumped per protocol revision (v5.5 -> v5.9:
     * additive WS-radar/chunked-ROWS/§8.5-setup/v5.9-PRESENCE changes,
     * OTA bodies unchanged — see bus_proto.h; s31: pin was stale at
     * 0x0508 after the session-30 bump, found by wiring CI coverage). */
    check(BUS_PROTO_VER == 0x050B, "BUS_PROTO_VER is v5.11 (0x050B — the K_ota_bus ack bump)");
    check(sizeof(bus_ota_key_t) == 100,
          "sizeof(bus_ota_key_t) == 100 (was 96 in v5.4)");
    check(offsetof(bus_ota_key_t, epoch) == 96,
          "epoch appended at offset 96 (backward-tolerant tail)");
    check(sizeof(bus_ota_avail_t) == 36,
          "sizeof(bus_ota_avail_t) == 36 (v5.4 body was 4)");
}

static void msg_builder_tests(void)
{
    uint8_t pub[32], msg[64], exp[64];
    for (int i = 0; i < 32; i++) {
        pub[i] = (uint8_t)i;
    }
    /* "otakey" || epoch 0x04030201 LE || pub */
    size_t n = bus_ota_key_mac_msg(msg, "otakey", 6, 0x04030201u, pub);
    memcpy(exp, "otakey", 6);
    exp[6] = 0x01; exp[7] = 0x02; exp[8] = 0x03; exp[9] = 0x04;
    memcpy(exp + 10, pub, 32);
    check(n == 6 + 4 + 32 && memcmp(msg, exp, n) == 0,
          "bus_ota_key_mac_msg set-domain layout (domain||epoch_le||pub)");
    n = bus_ota_key_mac_msg(msg, "otakey-rot", 10, 7u, pub);
    memcpy(exp, "otakey-rot", 10);
    exp[10] = 7; exp[11] = 0; exp[12] = 0; exp[13] = 0;
    memcpy(exp + 14, pub, 32);
    check(n == 10 + 4 + 32 && memcmp(msg, exp, n) == 0,
          "bus_ota_key_mac_msg rot-domain layout");
    n = bus_ota_avail_mac_msg(msg, 0x0B0A0908u);
    memcpy(exp, "otaavail", 8);
    exp[8] = 0x08; exp[9] = 0x09; exp[10] = 0x0A; exp[11] = 0x0B;
    check(n == 12 && memcmp(msg, exp, 12) == 0,
          "bus_ota_avail_mac_msg layout (\"otaavail\"||ver_le)");
}

static void epoch_gate_tests(void)
{
    /* The gate is the header's real code (bus_ota_epoch_ok). */
    check(!bus_ota_epoch_ok(0, 0), "fresh device refuses epoch 0 (needs >= 1)");
    check(bus_ota_epoch_ok(0, 1), "fresh device accepts epoch 1 (first install)");
    check(!bus_ota_epoch_ok(1, 1), "same epoch refused (exact replay)");
    check(!bus_ota_epoch_ok(5, 3), "older epoch refused (reorder/replay)");
    check(bus_ota_epoch_ok(5, 6), "strictly greater accepted");
    check(!bus_ota_epoch_ok(0xFFFFFFFFu, 0xFFFFFFFFu),
          "exhausted counter refuses (engine also refuses to relay)");
}

/* D2 end-to-end at the rule level: engine seals both domains per relay
 * (what ota_engine_relay_key does), P4 gates on epoch then verifies the
 * domain matching its install state (what ota_update_on_key_frame does).
 */
static void replay_scenario_tests(void)
{
    uint8_t k_bus[32], pub1[32], pub2[32], msg[46];
    for (int i = 0; i < 32; i++) {
        k_bus[i] = (uint8_t)(0xA0 + i);
        pub1[i] = 0x11;
        pub2[i] = 0x22;
    }

    /* Engine relay #1 (epoch 1): frame carrying BOTH domain proofs. */
    bus_ota_key_t f1;
    memcpy(f1.pub, pub1, 32);
    f1.epoch = 1;
    size_t n = bus_ota_key_mac_msg(msg, "otakey", 6, f1.epoch, f1.pub);
    hmac_sha256(k_bus, msg, n, f1.hmac_set);
    n = bus_ota_key_mac_msg(msg, "otakey-rot", 10, f1.epoch, f1.pub);
    hmac_sha256(k_bus, msg, n, f1.hmac_rot);

    /* P4 fresh (installed epoch 0): install path. */
    uint32_t installed_epoch = 0;
    int accepted = bus_ota_epoch_ok(installed_epoch, f1.epoch) &&
                   hmac_ok(k_bus, msg, bus_ota_key_mac_msg(msg, "otakey", 6,
                         f1.epoch, f1.pub), f1.hmac_set);
    check(accepted, "install: fresh device accepts epoch-1 install frame");
    if (accepted) {
        installed_epoch = f1.epoch;
    }

    /* Engine relay #2 (epoch 2): rotate to pub2. */
    bus_ota_key_t f2;
    memcpy(f2.pub, pub2, 32);
    f2.epoch = 2;
    n = bus_ota_key_mac_msg(msg, "otakey-rot", 10, f2.epoch, f2.pub);
    hmac_sha256(k_bus, msg, n, f2.hmac_rot);
    n = bus_ota_key_mac_msg(msg, "otakey", 6, f2.epoch, f2.pub);
    hmac_sha256(k_bus, msg, n, f2.hmac_set);

    accepted = bus_ota_epoch_ok(installed_epoch, f2.epoch);
    n = bus_ota_key_mac_msg(msg, "otakey-rot", 10, f2.epoch, f2.pub);
    check(accepted && hmac_ok(k_bus, msg, n, f2.hmac_rot),
          "rotation: epoch-2 frame with valid hmac_rot accepted");
    if (accepted) {
        installed_epoch = f2.epoch;
    }

    /* THE BUG (pre-v5.5): replay of relay #1 — its hmac_rot is VALID
     * (the engine seals both domains on every frame), so the old P4
     * verified it and rolled the key back to pub1. Now the epoch gate
     * refuses it before the MAC is even consulted. */
    n = bus_ota_key_mac_msg(msg, "otakey-rot", 10, f1.epoch, f1.pub);
    int replay_rot_mac_valid = hmac_ok(k_bus, msg, n, f1.hmac_rot);
    n = bus_ota_key_mac_msg(msg, "otakey", 6, f1.epoch, f1.pub);
    int replay_set_mac_valid = hmac_ok(k_bus, msg, n, f1.hmac_set);
    check(replay_rot_mac_valid && replay_set_mac_valid,
          "replayed frame's MACs are genuinely valid (engine seals both)");
    check(!bus_ota_epoch_ok(installed_epoch, f1.epoch),
          "replayed install frame refused by the epoch gate (D2 fix)");
    check(!bus_ota_epoch_ok(installed_epoch, f2.epoch),
          "replayed CURRENT frame (same epoch) also refused");

    /* Engine relay #3 (epoch 3) with a tampered hmac_rot: gate passes
     * (3 > 2), MAC must fail. */
    bus_ota_key_t f3 = f2;
    f3.epoch = 3;
    f3.hmac_rot[0] ^= 0x01;
    n = bus_ota_key_mac_msg(msg, "otakey-rot", 10, f3.epoch, f3.pub);
    check(bus_ota_epoch_ok(installed_epoch, f3.epoch) &&
          !hmac_ok(k_bus, msg, n, f3.hmac_rot),
          "newer frame with tampered MAC refused by the MAC check");
}

/* D4: the offer version is MAC-covered under K_ota_bus. */
static void avail_mac_tests(void)
{
    uint8_t k_bus[32], msg[12];
    for (int i = 0; i < 32; i++) {
        k_bus[i] = (uint8_t)(0xC0 + i);
    }
    bus_ota_avail_t a;
    a.ver = 42;
    size_t n = bus_ota_avail_mac_msg(msg, a.ver);
    hmac_sha256(k_bus, msg, n, a.hmac);
    check(hmac_ok(k_bus, msg, n, a.hmac),
          "OTA_AVAIL: ver MAC verifies under K_ota_bus");
    bus_ota_avail_t bad = a;
    bad.ver = 43;   /* tampered version, original MAC */
    n = bus_ota_avail_mac_msg(msg, bad.ver);
    check(!hmac_ok(k_bus, msg, n, bad.hmac),
          "OTA_AVAIL: tampered ver fails the MAC (D4 fix)");
    bad = a;
    bad.hmac[31] ^= 0x80;   /* tampered MAC, original ver */
    n = bus_ota_avail_mac_msg(msg, bad.ver);
    check(!hmac_ok(k_bus, msg, n, bad.hmac),
          "OTA_AVAIL: tampered MAC refused");
}

int main(void)
{
    layout_tests();
    msg_builder_tests();
    epoch_gate_tests();
    replay_scenario_tests();
    avail_mac_tests();
    if (fails) {
        printf("%d FAILURE(S)\n", fails);
        return 1;
    }
    printf("ALL TESTS PASSED\n");
    return 0;
}
