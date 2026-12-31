/*
 * ota_stream_host_test.c — host proof for the v5.5 §18.4 bus-streaming
 * OTA rules (bus_proto.h "bus-streaming OTA", D1 closure). Same
 * posture as ota_epoch_host_test.c: what runs on the host is the REAL
 * protocol code — the wire layouts, the shared MAC-message builders
 * and the pure P4 admission gates are the exact header code both
 * firmware personalities compile; the P4's "flash" is a RAM buffer,
 * PSA is swapped for OpenSSL HMAC, and the detached Ed25519 signature
 * comes from a fixture python-cryptography generated over the exact
 * multi-block image (the ota_selftest.sh pattern).
 *
 * Covered:
 *   1. layouts: bus_ota_begin_t 104, bus_ota_commit_t 36,
 *      bus_ota_block_t 1030 (data at 6), bus_ota_ack_t 6,
 *      bus_ota_start_t 36; block wire size fits the 1104-byte RX body
 *      buffers both bus personalities compile with.
 *   2. MAC message builders: "otabegin"/"otacommit"/"otastart" byte
 *      layouts, MAC-binding of size/total_blocks/ver.
 *   3. seq gate: WRITE / DUP (replay/duplicate: re-ack, never
 *      rewrite) / GAP refusal matrix.
 *   4. block len gate: zero/oversized/overlong rejection, short tail
 *      acceptance.
 *   5. stream completion: byte + block-count cross-check (truncated
 *      image refused).
 *   6. ver downgrade gate (offer <= installed refused).
 *   7. full reassembly of a 4219-byte signed image through the real
 *      gates into a RAM slot, byte-compared + Ed25519-verified; replay
 *      of an old block changes nothing; a seq gap is refused.
 *   8. bad-signature rejection; MAC-tampered BEGIN/COMMIT/START fail.
 *   9. frame round-trip of a 1030-byte BLOCK body through the real
 *      bus_proto.c encode/parse (CRC included).
 *  10. D1-b pre-mailbox body-size gate (bus_ota_frame_len_ok — the
 *      exact inline the P4 firmware compiles): BEGIN/COMMIT/ABORT at
 *      exactly their wire size accepted, at sizeof+1 refused, and a
 *      forged BEGIN/COMMIT/ABORT body at the bus's 1094-byte max
 *      refused BEFORE any copy (the 1030-byte mailbox cannot
 *      overflow); BLOCK len-field/body cross-check matrix; non-
 *      streaming types refused.
 *  11. v5.5.1 session verify-key snapshot: the session model gains a
 *      pub snapshot mirroring on_begin (p4_begin_snapshot) — (i) a
 *      mid-stream key rotation does NOT kill the running stream (the
 *      BEGIN-time key's signature verifies at COMMIT), (ii) a control
 *      case PROVES the pre-v5.5.1 behavior (re-reading the installed
 *      key at COMMIT) would fail the rotated-key image, (iii) the
 *      NEXT stream after the rotation uses the new key.
 *
 * Firmware-only (NVS-bound) vs modeled: firmware-only are the real
 * NVS key store ("otakey"/pub + "epoch", nvs_read_blob32) with its
 * anti-rollback epoch gate, the K_ota_bus pairing enrollment, the
 * esp_ota_begin/write/end flash writes, the boot-slot switch and the
 * mailbox/task machinery. Modeled here: the installed-key store as a
 * RAM p4_keystore_t (rotation is a plain copy — the epoch gate it
 * bypasses is host-proven by ota_epoch_host_test.c), the session
 * verify-key snapshot as p4_slot_t.pub_snap (ota_update.c s_pub) and
 * commit-time Ed25519 against that snapshot (p4_commit_verify).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>

#include <openssl/hmac.h>
#include <openssl/evp.h>

#include "bus_proto.h"   /* real protocol header, host-compiled */
#include <ed25519.h>     /* vendored ref10 verify (the P4's exact path) */

static int fails;
static int checks;

static void check(int ok, const char *name)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    checks++;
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

/* ---- 1. layouts --------------------------------------------------------- */

static void layout_tests(void)
{
    /* revision tripwire: bumped per protocol revision. v5.5 -> v5.9
     * (0x0509): v5.6 WS-radar frames, v5.7 chunked ROWS_BATCH, v5.8
     * §8.5 setup-channel rewrite, v5.9 §18.4 PRESENCE sketch slot
     * live (session 30) — all additive, no OTA body changed
     * (the K_ota_bus un-enrollability is documented in bus_proto.h).
     * s31: this pin went stale (still 0x0508) when session 30 bumped
     * the product to 0x0509 — nothing ran this suite, so it broke
     * silently; it is now in the CI host-test job. */
    check(BUS_PROTO_VER == 0x050B, "BUS_PROTO_VER is v5.11 (0x050B — the K_ota_bus ack bump)");
    check(sizeof(bus_ota_begin_t) == 104 &&
          offsetof(bus_ota_begin_t, sig) == 8 &&
          offsetof(bus_ota_begin_t, hmac) == 72,
          "bus_ota_begin_t == 104 (ver|size|sig[64]|hmac[32])");
    check(sizeof(bus_ota_commit_t) == 36 &&
          offsetof(bus_ota_commit_t, hmac) == 4,
          "bus_ota_commit_t == 36 (total_blocks|hmac[32])");
    check(sizeof(bus_ota_block_t) == 1030 &&
          offsetof(bus_ota_block_t, len) == 4 &&
          offsetof(bus_ota_block_t, data) == 6,
          "bus_ota_block_t == 1030 (seq|len|data[1024])");
    check(BUS_OTA_BLOCK_DATA_MAX == 1024, "block data max is 1024");
    check(6 + BUS_OTA_BLOCK_DATA_MAX + BUS_FRAME_OVERHEAD <= 1104,
          "worst BLOCK wire frame (1040) fits the 1104-byte RX buffers");
    check(sizeof(bus_ota_ack_t) == 6, "bus_ota_ack_t == 6");
    check(sizeof(bus_ota_start_t) == 36, "bus_ota_start_t == 36");
    check(BUS_T_OTA_BLOCK == 0x07 && BUS_T_OTA_ABORT == 0x0D &&
          BUS_T_OTA_BEGIN == 0x84 && BUS_T_OTA_COMMIT == 0x85 &&
          BUS_T_OTA_ACK == 0x88 && BUS_T_OTA_START == 0x89,
          "frame ids: BLOCK 0x07 ABORT 0x0D BEGIN 0x84 COMMIT 0x85 "
          "ACK 0x88 START 0x89");
}

/* ---- 2. MAC message builders --------------------------------------------- */

static void msg_builder_tests(void)
{
    uint8_t msg[32], exp[32];

    size_t n = bus_ota_begin_mac_msg(msg, 0x05040302u, 0x09080706u);
    memcpy(exp, "otabegin", 8);
    exp[8] = 0x02; exp[9] = 0x03; exp[10] = 0x04; exp[11] = 0x05;
    exp[12] = 0x06; exp[13] = 0x07; exp[14] = 0x08; exp[15] = 0x09;
    check(n == 16 && memcmp(msg, exp, 16) == 0,
          "bus_ota_begin_mac_msg layout (\"otabegin\"||ver_le||size_le)");

    n = bus_ota_commit_mac_msg(msg, 0x05040302u, 0x0A090807u);
    memcpy(exp, "otacommit", 9);
    exp[9] = 0x02; exp[10] = 0x03; exp[11] = 0x04; exp[12] = 0x05;
    exp[13] = 0x07; exp[14] = 0x08; exp[15] = 0x09; exp[16] = 0x0A;
    check(n == 17 && memcmp(msg, exp, 17) == 0,
          "bus_ota_commit_mac_msg layout (\"otacommit\"||ver_le||total_le)");

    n = bus_ota_start_mac_msg(msg, 42);
    memcpy(exp, "otastart", 8);
    exp[8] = 42; exp[9] = 0; exp[10] = 0; exp[11] = 0;
    check(n == 12 && memcmp(msg, exp, 12) == 0,
          "bus_ota_start_mac_msg layout (\"otastart\"||ver_le)");
}

/* ---- 3-6. pure admission gates ------------------------------------------- */

static void gate_tests(void)
{
    check(bus_ota_block_seq_check(0, 0) == BUS_OTA_RX_WRITE &&
          bus_ota_block_seq_check(5, 5) == BUS_OTA_RX_WRITE,
          "seq gate: in-order blocks are WRITE");
    check(bus_ota_block_seq_check(5, 3) == BUS_OTA_RX_DUP &&
          bus_ota_block_seq_check(5, 0) == BUS_OTA_RX_DUP,
          "seq gate: replayed/duplicate blocks are DUP (re-ack only)");
    check(bus_ota_block_seq_check(3, 5) == BUS_OTA_RX_GAP &&
          bus_ota_block_seq_check(0, 1) == BUS_OTA_RX_GAP,
          "seq gate: out-of-order blocks are GAP (refuse + abort)");

    check(bus_ota_block_len_ok(0, 3000, 1024),
          "len gate: full block accepted");
    check(bus_ota_block_len_ok(2048, 3000, 952),
          "len gate: short final tail accepted");
    check(!bus_ota_block_len_ok(0, 3000, 0),
          "len gate: zero-length block refused");
    check(!bus_ota_block_len_ok(0, 3000, 1025),
          "len gate: oversized block refused");
    check(!bus_ota_block_len_ok(2000, 3000, 1024),
          "len gate: block past the BEGIN size refused");

    check(bus_ota_stream_complete(3000, 3000, 3, 3),
          "complete: exact bytes + matching block count");
    check(!bus_ota_stream_complete(2999, 3000, 3, 3),
          "complete: truncated image refused");
    check(!bus_ota_stream_complete(3000, 3000, 2, 3),
          "complete: engine/P4 block-count mismatch refused");
    check(!bus_ota_stream_complete(0, 0, 0, 0),
          "complete: zero-size stream refused");
    check(!bus_ota_stream_complete(3000, 3000, 3, 4),
          "complete: inflated total_blocks refused");

    check(bus_ota_ver_ok(5, 6) && !bus_ota_ver_ok(5, 5) &&
          !bus_ota_ver_ok(5, 4) && bus_ota_ver_ok(0, 1),
          "ver gate: only strictly-greater offers accepted");
}

/* ---- 10. D1-b pre-mailbox body-size gate (bus_ota_frame_len_ok) -------- */

/* The P4's bus rx task runs this EXACT inline before copying a frame
 * into the 1030-byte mailbox body — the firmware and this test share
 * the header code, so the admission rule cannot drift. */
static void frame_gate_tests(void)
{
    /* The bus's largest deliverable body: the 1104-byte RX buffers
     * (bus_client.c/bus_server.c BUS_RX_MAX) minus the 10-byte frame
     * overhead. A forged CRC-valid BEGIN of this size used to pass a
     * lower-bound check and overflow 64 bytes past the mailbox
     * BEFORE any MAC check ran — the gate must refuse it before any
     * copy is attempted. */
    uint8_t garbage[1094];
    memset(garbage, 0xA5, sizeof(garbage));

    /* BEGIN: fixed size 104, EXACTLY. */
    check(bus_ota_frame_len_ok(BUS_T_OTA_BEGIN, garbage,
                               (uint16_t)sizeof(bus_ota_begin_t)),
          "frame gate: BEGIN accepted at exactly 104");
    check(!bus_ota_frame_len_ok(BUS_T_OTA_BEGIN, garbage,
                                (uint16_t)sizeof(bus_ota_begin_t) + 1),
          "frame gate: BEGIN refused at 105 (sizeof+1)");
    check(!bus_ota_frame_len_ok(BUS_T_OTA_BEGIN, garbage,
                                (uint16_t)sizeof(bus_ota_begin_t) - 1),
          "frame gate: BEGIN refused at 103 (short body)");
    check(!bus_ota_frame_len_ok(BUS_T_OTA_BEGIN, garbage, 1094),
          "frame gate: forged BEGIN at the 1094-byte bus max refused "
          "BEFORE any copy (D1-b .bss overflow closed)");

    /* COMMIT: fixed size 36, EXACTLY. */
    check(bus_ota_frame_len_ok(BUS_T_OTA_COMMIT, garbage,
                               (uint16_t)sizeof(bus_ota_commit_t)),
          "frame gate: COMMIT accepted at exactly 36");
    check(!bus_ota_frame_len_ok(BUS_T_OTA_COMMIT, garbage,
                                (uint16_t)sizeof(bus_ota_commit_t) + 1),
          "frame gate: COMMIT refused at sizeof+1");
    check(!bus_ota_frame_len_ok(BUS_T_OTA_COMMIT, garbage,
                                (uint16_t)sizeof(bus_ota_commit_t) - 1),
          "frame gate: COMMIT refused short");

    /* ABORT: fixed size 1, EXACTLY (a reason byte, no trailing junk). */
    check(bus_ota_frame_len_ok(BUS_T_OTA_ABORT, garbage, 1),
          "frame gate: ABORT accepted at exactly 1");
    check(!bus_ota_frame_len_ok(BUS_T_OTA_ABORT, garbage, 2),
          "frame gate: ABORT refused at sizeof+1 (trailing junk)");
    check(!bus_ota_frame_len_ok(BUS_T_OTA_ABORT, garbage, 0),
          "frame gate: ABORT refused at 0");

    /* BLOCK: variable 6+len, but the len field must equal body-6. */
    uint8_t b[6 + BUS_OTA_BLOCK_DATA_MAX];
    memset(b, 0, sizeof(b));
    b[4] = 1024 & 0xFF;
    b[5] = (uint8_t)(1024 >> 8);
    check(bus_ota_frame_len_ok(BUS_T_OTA_BLOCK, b, 6 + 1024),
          "frame gate: full BLOCK (1030-byte body, len field 1024) accepted");
    b[4] = 1023 & 0xFF;
    b[5] = (uint8_t)(1023 >> 8);
    check(!bus_ota_frame_len_ok(BUS_T_OTA_BLOCK, b, 6 + 1024),
          "frame gate: BLOCK len field != body-6 refused");
    b[4] = 1;
    b[5] = 0;
    check(bus_ota_frame_len_ok(BUS_T_OTA_BLOCK, b, 7),
          "frame gate: minimal BLOCK (7-byte body, len field 1) accepted");
    b[4] = 0;
    b[5] = 0;
    check(!bus_ota_frame_len_ok(BUS_T_OTA_BLOCK, b, 7),
          "frame gate: BLOCK with zero len field refused");
    b[4] = 1025 & 0xFF;
    b[5] = (uint8_t)(1025 >> 8);
    check(!bus_ota_frame_len_ok(BUS_T_OTA_BLOCK, b, 6 + 1025),
          "frame gate: BLOCK body over 1030 refused");
    check(!bus_ota_frame_len_ok(BUS_T_OTA_BLOCK, b, 6),
          "frame gate: BLOCK body under 7 refused");
    check(!bus_ota_frame_len_ok(BUS_T_OTA_BLOCK, garbage, 1094),
          "frame gate: BLOCK at the 1094-byte bus max refused");

    /* Only the four §18.4 streaming types are admissible at all. */
    check(!bus_ota_frame_len_ok(BUS_T_OTA_AVAIL, garbage, 36) &&
          !bus_ota_frame_len_ok(0x00, garbage, 1094),
          "frame gate: non-streaming frame types refused");
}

/* ---- 7-9. fixture scenario: reassembly + crypto --------------------------- */

/* The P4's "slot": a RAM buffer standing in for the OTA partition. The
 * delivery loop uses ONLY the real header gates — the exact decisions
 * ota_update.c makes per block (dup/gap/write + len + completion). */
typedef struct {
    uint8_t flash[512 * 1024];
    uint32_t size, written, blocks, next_seq;
    uint8_t pub_snap[32];   /* v5.5.1: session verify-key snapshot —
                             * mirrors ota_update.c s_pub (BEGIN's copy
                             * of the installed key; COMMIT verifies
                             * against THIS, never a re-read) */
} p4_slot_t;

/* Returns 0 ok, -1 refused, mirroring on_block(): the seq gate runs
 * FIRST so a duplicate of the final block re-acks instead of failing
 * the size gate (bus_proto.h §18.4 reassembly rules). */
static int p4_deliver_block(p4_slot_t *s, uint32_t seq, uint16_t len,
                            const uint8_t *data)
{
    switch (bus_ota_block_seq_check(s->next_seq, seq)) {
    case BUS_OTA_RX_DUP:
        return 0;   /* re-ack, never rewrite */
    case BUS_OTA_RX_GAP:
        return -1;
    default:
        break;
    }
    if (!bus_ota_block_len_ok(s->written, s->size, len)) {
        return -1;
    }
    memcpy(s->flash + s->written, data, len);
    s->written += len;
    s->blocks++;
    s->next_seq++;
    return 0;
}

/* Modeled NVS "otakey"/"pub" store — firmware-only in ota_update.c
 * (nvs_read_blob32 against real NVS, guarded by the anti-rollback
 * epoch gate). Here it is a RAM stand-in, so a rotation is a plain
 * copy; the epoch gate itself is host-proven separately
 * (ota_epoch_host_test.c). */
typedef struct {
    uint8_t pub[32];
    bool have;
} p4_keystore_t;

/* Mirrors ota_update.c on_begin (v5.5.1): the VALIDATED installed key
 * is copied into the session snapshot (s_pub); a missing key refuses
 * the BEGIN (NOKEY ack) — which is why an armed session always has a
 * snapshot and on_commit needs no key branch at all. */
static bool p4_begin_snapshot(p4_slot_t *s, const p4_keystore_t *nvs)
{
    if (!nvs->have) {
        return false;   /* BUS_OTA_E_NOKEY at BEGIN */
    }
    memcpy(s->pub_snap, nvs->pub, sizeof(s->pub_snap));
    return true;
}

/* Mirrors ota_update.c on_commit (v5.5.1): Ed25519 against the
 * SESSION snapshot — never a re-read of the installed key (the
 * pre-v5.5.1 behavior a mid-stream rotation used to trip). */
static bool p4_commit_verify(const p4_slot_t *s, const uint8_t sig[64],
                             size_t len)
{
    return ed25519_verify(sig, s->flash, len, s->pub_snap) == 1;
}

static uint8_t *load_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)n);
    assert(buf && fread(buf, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    *out_len = (size_t)n;
    return buf;
}

/* Load a file of exactly 2*n hex chars into out[n]. */
static void load_hex(const char *path, uint8_t *out, size_t n)
{
    size_t l = 0;
    uint8_t *h = load_file(path, &l);
    assert(l == 2 * n);
    for (size_t i = 0; i < n; i++) {
        char t[3] = { h[2 * i], h[2 * i + 1], 0 };
        out[i] = (uint8_t)strtoul(t, NULL, 16);
    }
    free(h);
}

static void scenario_tests(const char *img_path, const char *pub_hex_path,
                           const char *sig_hex_path)
{
    size_t img_len = 0;
    uint8_t *img = load_file(img_path, &img_len);
    uint8_t pub[32], sig[64];
    {
        size_t pl = 0, sl = 0;
        uint8_t *ph = load_file(pub_hex_path, &pl);
        uint8_t *sh = load_file(sig_hex_path, &sl);
        assert(pl == 64 && sl == 128);
        for (int i = 0; i < 32; i++) {
            char t[3] = { ph[2 * i], ph[2 * i + 1], 0 };
            pub[i] = (uint8_t)strtoul(t, NULL, 16);
        }
        for (int i = 0; i < 64; i++) {
            char t[3] = { sh[2 * i], sh[2 * i + 1], 0 };
            sig[i] = (uint8_t)strtoul(t, NULL, 16);
        }
        free(ph);
        free(sh);
    }
    uint32_t nblocks = (uint32_t)((img_len + BUS_OTA_BLOCK_DATA_MAX - 1) /
                                  BUS_OTA_BLOCK_DATA_MAX);
    check(img_len > 4 * BUS_OTA_BLOCK_DATA_MAX &&
          img_len < (size_t)nblocks * BUS_OTA_BLOCK_DATA_MAX,
          "fixture: 4219-byte image = 4 full blocks + a 123-byte tail");
    check(nblocks == 5, "fixture: 5 blocks expected");

    uint8_t k_bus[32];
    for (int i = 0; i < 32; i++) {
        k_bus[i] = (uint8_t)(0x60 + i);
    }

    /* BEGIN: engine seals, P4 verifies, then a tampered variant must
     * fail (MAC covers ver AND size — a size tamper would otherwise
     * let a hostile mid-stream re-BEGIN shrink the slot). */
    bus_ota_begin_t b;
    b.ver = 7;
    b.size = (uint32_t)img_len;
    memcpy(b.sig, sig, 64);
    uint8_t msg[17];
    size_t mlen = bus_ota_begin_mac_msg(msg, b.ver, b.size);
    hmac_sha256(k_bus, msg, mlen, b.hmac);
    check(hmac_ok(k_bus, msg, mlen, b.hmac),
          "BEGIN MAC verifies under K_ota_bus");
    bus_ota_begin_t bad = b;
    bad.hmac[15] ^= 0x40;
    mlen = bus_ota_begin_mac_msg(msg, bad.ver, bad.size);
    check(!hmac_ok(k_bus, msg, mlen, bad.hmac),
          "MAC-tampered BEGIN fails (dropped without ack, T2)");
    bad = b;
    bad.size += 1;   /* tampered size, original MAC */
    mlen = bus_ota_begin_mac_msg(msg, bad.ver, bad.size);
    check(!hmac_ok(k_bus, msg, mlen, bad.hmac),
          "BEGIN MAC binds the size (tampered size fails)");
    bad = b;
    bad.ver -= 1;   /* tampered ver, original MAC */
    mlen = bus_ota_begin_mac_msg(msg, bad.ver, bad.size);
    check(!hmac_ok(k_bus, msg, mlen, bad.hmac),
          "BEGIN MAC binds the ver (tampered ver fails)");

    /* Happy-path reassembly through the real gates. */
    p4_slot_t slot = { .size = (uint32_t)img_len };
    int refused = 0;
    for (uint32_t seq = 0; seq < nblocks; seq++) {
        size_t off = (size_t)seq * BUS_OTA_BLOCK_DATA_MAX;
        uint16_t len = (uint16_t)(img_len - off > BUS_OTA_BLOCK_DATA_MAX
                                    ? BUS_OTA_BLOCK_DATA_MAX
                                    : img_len - off);
        if (p4_deliver_block(&slot, seq, len, img + off) != 0) {
            refused = 1;
        }
    }
    check(!refused && slot.written == img_len && slot.blocks == nblocks,
          "reassembly: in-order blocks all accepted, none refused");
    check(memcmp(slot.flash, img, img_len) == 0,
          "reassembly: RAM slot is byte-identical to the image");
    check(bus_ota_stream_complete(slot.size, slot.written, slot.blocks,
                                  nblocks),
          "reassembly: stream complete cross-check passes");

    /* Replay / duplicate: a lost-ACK retry of block 2 must be
     * re-acked WITHOUT touching the slot. */
    uint32_t before = slot.written;
    check(p4_deliver_block(&slot, 2, BUS_OTA_BLOCK_DATA_MAX,
                           img + 2 * BUS_OTA_BLOCK_DATA_MAX) == 0 &&
          slot.written == before &&
          memcmp(slot.flash, img, img_len) == 0,
          "replay: duplicate block re-acked, slot bytes unchanged");
    /* Replay of the tail block too (short, different len). */
    check(p4_deliver_block(&slot, 4, 123, img + 4 * BUS_OTA_BLOCK_DATA_MAX) == 0 &&
          slot.written == before &&
          memcmp(slot.flash, img, img_len) == 0,
          "replay: duplicate tail block re-acked, slot unchanged");

    /* Gap: a fresh slot, blocks 0..1, then seq 3 must be refused. */
    p4_slot_t gap_slot = { .size = (uint32_t)img_len };
    (void)p4_deliver_block(&gap_slot, 0, BUS_OTA_BLOCK_DATA_MAX, img);
    (void)p4_deliver_block(&gap_slot, 1, BUS_OTA_BLOCK_DATA_MAX,
                           img + BUS_OTA_BLOCK_DATA_MAX);
    check(p4_deliver_block(&gap_slot, 3, BUS_OTA_BLOCK_DATA_MAX,
                           img + 3 * BUS_OTA_BLOCK_DATA_MAX) == -1,
          "gap: seq 3 while expecting 2 refused (no write)");
    check(gap_slot.written == 2 * BUS_OTA_BLOCK_DATA_MAX,
          "gap: refused block wrote nothing");

    /* Truncated image: only the first 2500 bytes (1024 + 1024 + 452)
     * arrive, the engine COMMITs anyway — the completion cross-check
     * must refuse. */
    p4_slot_t tr_slot = { .size = (uint32_t)img_len };
    (void)p4_deliver_block(&tr_slot, 0, BUS_OTA_BLOCK_DATA_MAX, img);
    (void)p4_deliver_block(&tr_slot, 1, BUS_OTA_BLOCK_DATA_MAX,
                           img + BUS_OTA_BLOCK_DATA_MAX);
    (void)p4_deliver_block(&tr_slot, 2, 452, img + 2 * BUS_OTA_BLOCK_DATA_MAX);
    check(tr_slot.written == 2500 && tr_slot.blocks == 3,
          "truncation fixture: 2500 of 4219 bytes in 3 blocks");
    check(!bus_ota_stream_complete(tr_slot.size, tr_slot.written,
                                   tr_slot.blocks, 3),
          "truncated image: COMMIT cross-check refuses (written != size)");
    check(!bus_ota_stream_complete(tr_slot.size, tr_slot.written,
                                   tr_slot.blocks, 5),
          "truncated image: honest bytes + wrong total_blocks refused");
    check(bus_ota_stream_complete((uint32_t)img_len, (uint32_t)img_len,
                                  5, 5),
          "truncated image: control — a complete stream would pass");

    /* COMMIT MAC: binds ver + total_blocks. */
    bus_ota_commit_t c = { .total_blocks = nblocks };
    mlen = bus_ota_commit_mac_msg(msg, 7, nblocks);
    hmac_sha256(k_bus, msg, mlen, c.hmac);
    check(hmac_ok(k_bus, msg, mlen, c.hmac),
          "COMMIT MAC verifies under K_ota_bus");
    bus_ota_commit_t cbad = c;
    cbad.total_blocks = 4;
    mlen = bus_ota_commit_mac_msg(msg, 7, 4);
    check(!hmac_ok(k_bus, msg, mlen, cbad.hmac),
          "COMMIT MAC binds total_blocks (tamper fails)");
    cbad = c;
    cbad.hmac[0] ^= 1;
    mlen = bus_ota_commit_mac_msg(msg, 7, nblocks);
    check(!hmac_ok(k_bus, msg, mlen, cbad.hmac),
          "MAC-tampered COMMIT fails");

    /* START MAC: binds the offered ver. */
    bus_ota_start_t st = { .ver = 7 };
    mlen = bus_ota_start_mac_msg(msg, 7);
    hmac_sha256(k_bus, msg, mlen, st.hmac);
    check(hmac_ok(k_bus, msg, mlen, st.hmac),
          "START MAC verifies under K_ota_bus");
    bus_ota_start_t sbad = st;
    sbad.ver = 8;
    mlen = bus_ota_start_mac_msg(msg, 8);
    check(!hmac_ok(k_bus, msg, mlen, sbad.hmac),
          "START MAC binds the ver (tampered request fails)");
    sbad = st;
    sbad.hmac[31] ^= 0x80;
    mlen = bus_ota_start_mac_msg(msg, 7);
    check(!hmac_ok(k_bus, msg, mlen, sbad.hmac),
          "MAC-tampered START fails");

    /* Ed25519 over the REASSEMBLED slot: the end-to-end proof that
     * reassembly order is exactly the signed image. */
    check(ed25519_verify(sig, slot.flash, img_len, pub) == 1,
          "Ed25519: signature verifies over the reassembled slot");
    uint8_t badsig[64];
    memcpy(badsig, sig, 64);
    badsig[9] ^= 0x01;
    check(ed25519_verify(badsig, slot.flash, img_len, pub) == 0,
          "Ed25519: tampered signature rejected");
    slot.flash[img_len / 2] ^= 0x01;
    check(ed25519_verify(sig, slot.flash, img_len, pub) == 0,
          "Ed25519: one flipped slot byte rejected (bad image)");
    slot.flash[img_len / 2] ^= 0x01;   /* restore */

    /* Frame round-trip of a full-size BLOCK through the real
     * bus_proto.c encode/parse (CRC + size accounting). */
    {
        uint8_t body[6 + BUS_OTA_BLOCK_DATA_MAX];
        body[0] = 7; body[1] = 0; body[2] = 0; body[3] = 0;   /* seq 7 */
        body[4] = 0x00; body[5] = 0x04;                        /* len 1024 */
        memcpy(body + 6, img, BUS_OTA_BLOCK_DATA_MAX);
        uint8_t wire[16 + 6 + BUS_OTA_BLOCK_DATA_MAX];
        size_t n = bus_frame_encode(BUS_T_OTA_BLOCK, body,
                                    6 + BUS_OTA_BLOCK_DATA_MAX, wire);
        check(n == 6 + BUS_OTA_BLOCK_DATA_MAX + BUS_FRAME_OVERHEAD,
              "framing: full BLOCK encodes to 1040 wire bytes");
        bus_frame_t f;
        int used = bus_frame_parse(wire, n, &f);
        check(used == (int)n && f.type == BUS_T_OTA_BLOCK &&
              f.len == 6 + BUS_OTA_BLOCK_DATA_MAX &&
              memcmp(f.body, body, f.len) == 0,
              "framing: full BLOCK parses back identically (CRC ok)");
        wire[10] ^= 0x01;   /* corrupt one data byte */
        check(bus_frame_parse(wire, n, &f) == -1,
              "framing: corrupted BLOCK fails the CRC");
    }

    free(img);
}

/* ---- 11. v5.5.1 session verify-key snapshot (mid-stream rotation) ------ */

/* Stream 1 runs with key A installed (the fixture's original keypair,
 * whose signature covers the image). MID-STREAM — after BEGIN armed
 * the session, while blocks are still landing — the installed key is
 * rotated to B: in the firmware ota_update_on_key_frame has ALREADY
 * rewritten NVS otakey/pub+epoch the moment the validly MAC-proofed,
 * epoch-fresh OTA_KEY arrived (anti-rollback gate unaffected), and
 * the running stream must not die — its image was signed by the
 * BEGIN-time key A, so the rotation applies to the NEXT stream only.
 * The same image bytes are used for both streams (signed by A and by
 * B), so the key is the only variable. */
static void rotation_tests(const char *img_path, const char *pub_a_path,
                           const char *sig_a_path, const char *pub_b_path,
                           const char *sig_b_path)
{
    size_t img_len = 0;
    uint8_t *img = load_file(img_path, &img_len);
    uint8_t pub_a[32], sig_a[64], pub_b[32], sig_b[64];
    load_hex(pub_a_path, pub_a, sizeof(pub_a));
    load_hex(sig_a_path, sig_a, sizeof(sig_a));
    load_hex(pub_b_path, pub_b, sizeof(pub_b));
    load_hex(sig_b_path, sig_b, sizeof(sig_b));
    uint32_t nblocks = (uint32_t)((img_len + BUS_OTA_BLOCK_DATA_MAX - 1) /
                                  BUS_OTA_BLOCK_DATA_MAX);

    p4_keystore_t nvs = { .have = true };
    memcpy(nvs.pub, pub_a, sizeof(nvs.pub));   /* key A installed */

    /* Stream 1: BEGIN snapshots key A, then all blocks land through
     * the real delivery gates. */
    p4_slot_t s1 = { .size = (uint32_t)img_len };
    bool armed = p4_begin_snapshot(&s1, &nvs);
    int refused = 0;
    for (uint32_t seq = 0; seq < nblocks; seq++) {
        size_t off = (size_t)seq * BUS_OTA_BLOCK_DATA_MAX;
        uint16_t len = (uint16_t)(img_len - off > BUS_OTA_BLOCK_DATA_MAX
                                    ? BUS_OTA_BLOCK_DATA_MAX
                                    : img_len - off);
        if (p4_deliver_block(&s1, seq, len, img + off) != 0) {
            refused = 1;
        }
    }

    /* MID-STREAM rotation: the installed key store advances to B
     * immediately (the epoch gate and the BEGIN/COMMIT MACs under
     * K_ota_bus are unaffected — see the firmware-only note in the
     * file header). */
    memcpy(nvs.pub, pub_b, sizeof(nvs.pub));

    /* (i) v5.5.1: COMMIT verifies against the BEGIN-time snapshot, so
     * the running stream survives the rotation. */
    check(armed && !refused &&
          bus_ota_stream_complete(s1.size, s1.written, s1.blocks, nblocks) &&
          p4_commit_verify(&s1, sig_a, img_len),
          "v5.5.1: mid-stream key rotation does not kill the running "
          "stream (BEGIN-time key verifies at COMMIT)");

    /* (ii) control — the pre-v5.5.1 behavior: re-read the installed
     * key at COMMIT (the old on_commit) and verify the same slot
     * against it. Key B never signed this image, so the old P4 would
     * have failed the stream at the very last step. */
    check(ed25519_verify(sig_a, s1.flash, img_len, nvs.pub) == 0,
          "v5.5.1 control: re-reading the installed key at COMMIT (old "
          "behavior) FAILS the rotated-key image");

    /* (iii) the rotation applies to the NEXT stream: BEGIN snapshots
     * key B, and B's signature verifies at COMMIT. */
    p4_slot_t s2 = { .size = (uint32_t)img_len };
    bool armed2 = p4_begin_snapshot(&s2, &nvs);
    int refused2 = 0;
    for (uint32_t seq = 0; seq < nblocks; seq++) {
        size_t off = (size_t)seq * BUS_OTA_BLOCK_DATA_MAX;
        uint16_t len = (uint16_t)(img_len - off > BUS_OTA_BLOCK_DATA_MAX
                                    ? BUS_OTA_BLOCK_DATA_MAX
                                    : img_len - off);
        if (p4_deliver_block(&s2, seq, len, img + off) != 0) {
            refused2 = 1;
        }
    }
    check(armed2 && memcmp(s2.pub_snap, pub_b, sizeof(pub_b)) == 0 &&
          !refused2 &&
          bus_ota_stream_complete(s2.size, s2.written, s2.blocks, nblocks) &&
          p4_commit_verify(&s2, sig_b, img_len),
          "v5.5.1: the NEXT stream after the rotation uses the new key");

    free(img);
}

int main(int argc, char **argv)
{
    layout_tests();
    msg_builder_tests();
    gate_tests();
    frame_gate_tests();
    if (argc == 6) {
        scenario_tests(argv[1], argv[2], argv[3]);
        rotation_tests(argv[1], argv[2], argv[3], argv[4], argv[5]);
    } else {
        printf("FAIL fixture missing (usage: %s img.bin pub_a.hex "
               "sig_a.hex pub_b.hex sig_b.hex)\n", argv[0]);
        return 1;
    }
    if (fails) {
        printf("%d FAILURE(S) of %d checks\n", fails, checks);
        return 1;
    }
    printf("ALL %d CHECKS PASSED\n", checks);
    return 0;
}
