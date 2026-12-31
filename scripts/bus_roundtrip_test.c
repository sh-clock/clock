/* Host round-trip test for the real bus_proto.c — proves the frame layout. */
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include "bus_proto.h"

static uint8_t enc[64];
static uint8_t stream[128];

int main(void)
{
    /* 1) NET_STATE-style tiny body */
    uint8_t body[2] = { 0x01, 0x34 };
    size_t n = bus_frame_encode(BUS_T_NET_STATE, body, 2, enc);
    assert(n == 12);
    bus_frame_t f;
    int used = bus_frame_parse(enc, n, &f);
    assert(used == 12);
    assert(f.type == BUS_T_NET_STATE);
    assert(f.len == 2);
    assert(f.body[0] == 0x01 && f.body[1] == 0x34);   /* payload NOT clobbered by CRC */

    /* 2) bus_time_t body: epoch + tz round-trip */
    bus_time_t t = { .epoch_s = 1796976000, .subsec = 0, .tz_offset = 28800 };
    n = bus_frame_encode(BUS_T_TIME, (const uint8_t *)&t, sizeof(t), enc);
    used = bus_frame_parse(enc, n, &f);
    assert(used == (int)n);
    bus_time_t t2;
    memcpy(&t2, f.body, sizeof(t2));
    assert(t2.tz_offset == 28800);                    /* no garbage in last 4 bytes */
    assert(t2.epoch_s == 1796976000);

    /* 3) corrupt one byte -> CRC must fail */
    enc[3] ^= 0xFF;
    used = bus_frame_parse(enc, n, &f);
    assert(used == -1);

    /* 4) two frames back-to-back in a stream -> parse consumes exactly */
    uint8_t a[3] = { 1, 2, 3 };
    uint8_t b[4] = { 9, 8, 7, 6 };
    size_t n1 = bus_frame_encode(0x81, a, 3, stream);
    size_t n2 = bus_frame_encode(0x86, b, 4, stream + n1);
    size_t total = n1 + n2, off = 0;
    bus_frame_t g;
    int u1 = bus_frame_parse(stream + off, total - off, &g);
    assert(u1 == (int)n1 && g.type == 0x81 && g.len == 3);
    off += u1;
    int u2 = bus_frame_parse(stream + off, total - off, &g);
    assert(u2 == (int)n2 && g.type == 0x86 && g.len == 4 && g.body[3] == 6);

    /* 5) truncated frame -> 0 (need more) */
    u1 = bus_frame_parse(stream, n1 - 1, &g);
    assert(u1 == 0);

    /* 6) v5.8 §8.5 setup shapes: SETUP_REQUEST's body is the CLI's
     * 32-byte EPHEMERAL X25519 pub (the v5.3 TLV API is gone — wifi
     * extras ride INSIDE the CLI's sealed JSON); SAS_SHOW carries 6
     * digits + NUL; SAS_CONFIRM carries one u8. */
    _Static_assert(sizeof(bus_setup_request_t) == 32, "v5.8 body is the 32B pub");
    bus_setup_request_t rq;
    for (size_t i = 0; i < sizeof(rq.pub); i++) {
        rq.pub[i] = (uint8_t)(i * 7 + 1);
    }
    size_t n3 = bus_frame_encode(BUS_T_SETUP_REQUEST,
                                 (const uint8_t *)&rq, sizeof(rq), enc);
    bus_frame_t f3;
    int u3 = bus_frame_parse(enc, n3, &f3);
    assert(u3 == (int)n3 && f3.type == BUS_T_SETUP_REQUEST);
    assert(f3.len == sizeof(bus_setup_request_t));
    bus_setup_request_t rq2;
    memcpy(&rq2, f3.body, sizeof(rq2));
    assert(memcmp(&rq2, &rq, sizeof(rq)) == 0);   /* pub survives the CRC */
    static const char sas7[7] = "012345";          /* 6 digits + NUL */
    n3 = bus_frame_encode(BUS_T_SAS_SHOW, (const uint8_t *)sas7, 7, enc);
    u3 = bus_frame_parse(enc, n3, &f3);
    assert(u3 == (int)n3 && f3.type == BUS_T_SAS_SHOW && f3.len == 7);
    assert(memcmp(f3.body, sas7, 7) == 0);
    uint8_t ok1 = 1;
    n3 = bus_frame_encode(BUS_T_SAS_CONFIRM, &ok1, 1, enc);
    u3 = bus_frame_parse(enc, n3, &f3);
    assert(u3 == (int)n3 && f3.type == BUS_T_SAS_CONFIRM &&
           f3.len == 1 && f3.body[0] == 1);

    /* 7) the CLI's sealed provisioning blob (nonce12 || ct || tag16,
     * AES-256-GCM under K_setup — opaque to the P4) round-trips at its
     * BUS_SETUP_SEALED_MAX cap; the wire budget still fits both
     * endpoints' 1104-byte RX buffers. */
    assert(BUS_FRAME_OVERHEAD + BUS_SETUP_SEALED_MAX <= 1104);
    static uint8_t sealed_body[BUS_SETUP_SEALED_MAX];
    static uint8_t big[BUS_FRAME_OVERHEAD + BUS_SETUP_SEALED_MAX];
    for (size_t i = 0; i < sizeof(sealed_body); i++) {
        sealed_body[i] = (uint8_t)(i * 3 + 5);
    }
    n3 = bus_frame_encode(BUS_T_SETUP_SEALED, sealed_body,
                          BUS_SETUP_SEALED_MAX, big);
    u3 = bus_frame_parse(big, n3, &f3);
    assert(u3 == (int)n3 && f3.type == BUS_T_SETUP_SEALED);
    assert(f3.len == BUS_SETUP_SEALED_MAX);
    for (size_t i = 0; i < BUS_SETUP_SEALED_MAX; i++) {
        assert(f3.body[i] == (uint8_t)(i * 3 + 5));   /* blob bit-exact */
    }
    /* spec-minimal seal: empty plaintext = 12 + 0 + 16 = 28 bytes */
    uint8_t tiny[12 + 16];
    memset(tiny, 0xAB, sizeof(tiny));
    n3 = bus_frame_encode(BUS_T_SETUP_SEALED, tiny, sizeof(tiny), enc);
    u3 = bus_frame_parse(enc, n3, &f3);
    assert(u3 == (int)n3 && f3.len == 28 && f3.body[0] == 0xAB);

    /* 8) stale-peer tolerance at the FRAME layer: an old v5.2-era
     * 80-byte SETUP_REQUEST body still frame-parses under BUS_VERSION
     * 1 (bodies only ever grow by appending); the v5.8 engine reads
     * the first 32 bytes as the pub and ignores the rest (receiver-
     * side len handling is setup_channel.c's, proven by the §8.5
     * selftest in scripts/sas_s24_selftest). */
    uint8_t old80[80];
    memset(old80, 0x5C, sizeof(old80));
    n3 = bus_frame_encode(BUS_T_SETUP_REQUEST, old80, sizeof(old80), big);
    u3 = bus_frame_parse(big, n3, &f3);
    assert(u3 == (int)n3 && f3.type == BUS_T_SETUP_REQUEST && f3.len == 80);

    /* 9) v5.7 chunked ROWS_BATCH codec round-trip: ONE chunk rides a
     * BUS_T_ROWS_BATCH frame as count==BUS_ROWS_CHUNK_FLAG || bus_row_chunk_t
     * || id[id_len] || data[]. The full reassembly state machine is
     * row_json.c's (host-proven T9-T12 in scripts/net_selftest); what
     * THIS test owns is the wire shape: the header fields survive the
     * CRC, the id and chunk bytes are bit-exact, the worst-case body
     * (2 + 10 + 64 + BUS_ROW_CHUNK_DATA_MAX = 1094) fits the 1104-byte
     * RX body budget of both bus personalities, and the disambiguation
     * rule holds (first u16 == 0x8000 for a chunk, <= 32 for plain). */
    _Static_assert(sizeof(bus_row_chunk_t) == 10, "v5.7 chunk header is 10B");
    assert(BUS_FRAME_OVERHEAD + 2 + sizeof(bus_row_chunk_t) + BUS_ROW_ID_MAX +
           BUS_ROW_CHUNK_DATA_MAX <= 1104);   /* the documented budget */
    static uint8_t chunk[2 + sizeof(bus_row_chunk_t) + 64 +
                         BUS_ROW_CHUNK_DATA_MAX];
    const char *cid = "cal:20261220";
    bus_row_chunk_t ch = { .id_len = 12, .chunk_off = 1018,
                          .blob_len = 2638, .ver = 4 };
    chunk[0] = BUS_ROWS_CHUNK_FLAG & 0xFF;
    chunk[1] = BUS_ROWS_CHUNK_FLAG >> 8;
    memcpy(chunk + 2, &ch, sizeof(ch));
    memcpy(chunk + 2 + sizeof(ch), cid, strlen(cid));
    for (size_t i = 0; i < 300; i++) {
        chunk[2 + sizeof(ch) + strlen(cid) + i] = (uint8_t)(i * 11 + 3);
    }
    size_t clen = 2 + sizeof(ch) + strlen(cid) + 300;
    size_t n4 = bus_frame_encode(BUS_T_ROWS_BATCH, chunk, (uint16_t)clen, big);
    bus_frame_t f4;
    int u4 = bus_frame_parse(big, n4, &f4);
    assert(u4 == (int)n4 && f4.type == BUS_T_ROWS_BATCH && f4.len == clen);
    /* disambiguation: the receiver's first u16 read */
    uint16_t count = f4.body[0] | ((uint16_t)f4.body[1] << 8);
    assert(count == BUS_ROWS_CHUNK_FLAG && count > BUS_ROWS_BATCH_MAX);
    bus_row_chunk_t ch2;
    memcpy(&ch2, f4.body + 2, sizeof(ch2));
    assert(ch2.id_len == 12 && ch2.chunk_off == 1018 && ch2.blob_len == 2638 &&
           ch2.ver == 4);                            /* header survives CRC */
    assert(memcmp(f4.body + 2 + sizeof(ch2), cid, 12) == 0);   /* id intact */
    for (size_t i = 0; i < 300; i++) {               /* chunk bytes intact */
        assert(f4.body[2 + sizeof(ch2) + 12 + i] == (uint8_t)(i * 11 + 3));
    }
    /* worst-case body at the wire budget: a BUS_ROW_ID_MAX (63) char
     * id + a full 1018-byte chunk payload = 1093 bytes (bus_proto.h's
     * "1094" is the loose id_len<=64 doc math; the receiver gate is 63
     * and the sender's is 62 — both far inside the 1104 budget). */
    static uint8_t worst[2 + sizeof(bus_row_chunk_t) + 64 +
                         BUS_ROW_CHUNK_DATA_MAX];
    bus_row_chunk_t cw = { .id_len = 63, .chunk_off = 1018,
                           .blob_len = 8192, .ver = 1 };
    worst[0] = BUS_ROWS_CHUNK_FLAG & 0xFF;
    worst[1] = BUS_ROWS_CHUNK_FLAG >> 8;
    memcpy(worst + 2, &cw, sizeof(cw));
    memset(worst + 2 + sizeof(cw), 'a', 63);          /* 63-char id, no NUL */
    memset(worst + 2 + sizeof(cw) + 63, 0x77, BUS_ROW_CHUNK_DATA_MAX);
    size_t wlen = 2 + sizeof(cw) + 63 + BUS_ROW_CHUNK_DATA_MAX;
    assert(wlen == 1093);                            /* the budget claim */
    static uint8_t wframe[BUS_FRAME_OVERHEAD + 1094];  /* full budget */
    n4 = bus_frame_encode(BUS_T_ROWS_BATCH, worst, (uint16_t)wlen, wframe);
    u4 = bus_frame_parse(wframe, n4, &f4);
    assert(u4 == (int)n4 && f4.len == wlen && f4.body[wlen - 1] == 0x77);

    /* 10) v5.10/v5.11 K_ota_bus export + ack shapes: the export is 32
     * raw bytes engine->app; the ack is the FIRST 8 bytes of
     * HMAC-SHA256(K_ota_bus, "ota-bus-ack") app->engine (a proof the
     * P4 holds the key, verified engine-side before pairing counts as
     * complete). The shared message builder is pinned here so the two
     * personalities cannot drift. */
    _Static_assert(BUS_OTA_BUS_ACK_LEN == 8, "ack body is an 8B HMAC prefix");
    uint8_t kbus[32];
    for (size_t i = 0; i < sizeof(kbus); i++) {
        kbus[i] = (uint8_t)(i * 9 + 7);
    }
    n4 = bus_frame_encode(BUS_T_OTA_BUS_KEY, kbus, sizeof(kbus), big);
    u4 = bus_frame_parse(big, n4, &f4);
    assert(u4 == (int)n4 && f4.type == BUS_T_OTA_BUS_KEY && f4.len == 32);
    assert(memcmp(f4.body, kbus, 32) == 0);          /* key bytes bit-exact */
    uint8_t ack_msg[11];
    size_t aml = bus_ota_bus_ack_mac_msg(ack_msg);
    assert(aml == 11 && memcmp(ack_msg, "ota-bus-ack", 11) == 0);
    uint8_t ack8[BUS_OTA_BUS_ACK_LEN];
    for (int i = 0; i < BUS_OTA_BUS_ACK_LEN; i++) {
        ack8[i] = (uint8_t)(0xE0 + i);
    }
    n4 = bus_frame_encode(BUS_T_OTA_BUS_KEY_ACK, ack8, BUS_OTA_BUS_ACK_LEN,
                          big);
    u4 = bus_frame_parse(big, n4, &f4);
    assert(u4 == (int)n4 && f4.type == BUS_T_OTA_BUS_KEY_ACK &&
           f4.len == BUS_OTA_BUS_ACK_LEN && f4.body[0] == 0xE0 &&
           f4.body[7] == 0xE7);                       /* prefix survives CRC */

    printf("ALL BUS ROUND-TRIP TESTS PASS\n");
    return 0;
}
