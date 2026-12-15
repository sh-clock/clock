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

    /* 6) v5.3 setup TLVs: encode/walk round-trip, empty value, unknown
     * type skipped, truncated stream rejected, cap honored */
    _Static_assert(sizeof(bus_setup_request_t) == 80, "v5.2 body is 80B");
    _Static_assert(BUS_SETUP_TLV_AREA_MAX == 156, "v5.3 TLV area is 156B");
    uint8_t area[BUS_SETUP_TLV_AREA_MAX];
    size_t al = 0;
    uint8_t ssid_blob[12 + 32 + 16];   /* fake sealed blob, max size */
    for (size_t i = 0; i < sizeof(ssid_blob); i++) {
        ssid_blob[i] = (uint8_t)(i * 7);
    }
    size_t w = bus_setup_tlv_encode(BUS_SETUP_TLV_WIFI_SSID, ssid_blob,
                                    sizeof(ssid_blob), area + al,
                                    sizeof(area) - al);
    assert(w == 2 + sizeof(ssid_blob));
    al += w;
    w = bus_setup_tlv_encode(BUS_SETUP_TLV_WIFI_PASS, NULL, 0,
                             area + al, sizeof(area) - al);   /* open net */
    assert(w == 2);
    al += w;
    uint8_t tt; const uint8_t *vv; uint8_t vvl;
    size_t woff = 0;
    int found = 0;
    while (woff < al) {
        assert(bus_setup_tlv_next(area, al, &woff, &tt, &vv, &vvl) == 0);
        if (tt == BUS_SETUP_TLV_WIFI_SSID) {
            assert(vvl == sizeof(ssid_blob));
            assert(memcmp(vv, ssid_blob, vvl) == 0);
            found |= 1;
        } else if (tt == BUS_SETUP_TLV_WIFI_PASS) {
            assert(vvl == 0);
            found |= 2;
        }
    }
    assert(found == 3 && woff == al);   /* walk consumed exactly */

    /* unknown TLV type: self-describing length -> skipped by walkers */
    uint8_t unk[8];
    size_t ul = bus_setup_tlv_encode(0x55, (const uint8_t *)"xyz", 3,
                                     unk, sizeof(unk));
    assert(ul == 5);
    memcpy(area, unk, ul);
    woff = 0;
    assert(bus_setup_tlv_next(area, ul, &woff, &tt, &vv, &vvl) == 0);
    assert(tt == 0x55 && vvl == 3 && vv[0] == 'x');
    assert(woff == ul);

    /* truncated value -> -1, off untouched */
    uint8_t bad[3] = { 0x01, 0x05, 0xAA };
    woff = 0;
    assert(bus_setup_tlv_next(bad, 3, &woff, &tt, &vv, &vvl) == -1);
    assert(woff == 0);
    /* truncated header (1 trailing byte) -> -1 */
    woff = 0;
    assert(bus_setup_tlv_next(bad, 1, &woff, &tt, &vv, &vvl) == -1);
    /* cap too small -> 0 written */
    assert(bus_setup_tlv_encode(0x01, ssid_blob, sizeof(ssid_blob),
                                area, 2 + sizeof(ssid_blob) - 1) == 0);

    /* 7) full v5.3 SETUP_REQUEST: 80-byte v5.2 body + TLVs round-trips;
     * the fixed struct is untouched and the TLV area survives the CRC.
     * Max v5.3 frame = 10 + 80 + 156 = 246 bytes — fits both endpoints'
     * 1104-byte RX buffers. */
    assert(BUS_FRAME_OVERHEAD + 80 + BUS_SETUP_TLV_AREA_MAX <= 1104);
    bus_setup_request_t rq;
    memset(&rq, 0x5C, sizeof(rq));
    uint8_t body2[80 + BUS_SETUP_TLV_AREA_MAX];
    memcpy(body2, &rq, 80);
    /* build the two TLVs fresh (area was reused for the unknown test) */
    al = 0;
    al += bus_setup_tlv_encode(BUS_SETUP_TLV_WIFI_SSID, ssid_blob,
                               sizeof(ssid_blob), body2 + 80 + al,
                               BUS_SETUP_TLV_AREA_MAX - al);
    al += bus_setup_tlv_encode(BUS_SETUP_TLV_WIFI_PASS, (const uint8_t *)"",
                               1, body2 + 80 + al, BUS_SETUP_TLV_AREA_MAX - al);
    static uint8_t big[BUS_FRAME_OVERHEAD + 80 + BUS_SETUP_TLV_AREA_MAX];
    size_t n3 = bus_frame_encode(BUS_T_SETUP_REQUEST, body2, 80 + al, big);
    bus_frame_t f3;
    int u3 = bus_frame_parse(big, n3, &f3);
    assert(u3 == (int)n3 && f3.type == BUS_T_SETUP_REQUEST);
    assert(f3.len == 80 + al);
    bus_setup_request_t rq2;
    memcpy(&rq2, f3.body, sizeof(rq2));
    assert(memcmp(&rq2, &rq, sizeof(rq)) == 0);   /* fixed body intact */
    woff = 80;
    found = 0;
    while (woff < f3.len) {
        assert(bus_setup_tlv_next(f3.body, f3.len, &woff, &tt, &vv, &vvl) == 0);
        if (tt == BUS_SETUP_TLV_WIFI_SSID) {
            assert(vvl == sizeof(ssid_blob) && memcmp(vv, ssid_blob, vvl) == 0);
            found |= 1;
        } else if (tt == BUS_SETUP_TLV_WIFI_PASS) {
            assert(vvl == 1 && vv[0] == 0);
            found |= 2;
        }
    }
    assert(found == 3);

    /* 8) an old v5.2 app's bare 80-byte SETUP_REQUEST still parses and
     * the TLV walk simply finds nothing (engine-side degradation) */
    n3 = bus_frame_encode(BUS_T_SETUP_REQUEST, (const uint8_t *)&rq,
                          sizeof(rq), big);
    u3 = bus_frame_parse(big, n3, &f3);
    assert(u3 == (int)n3 && f3.len == 80);
    woff = 80;
    while (woff < f3.len) {   /* zero iterations */
        assert(bus_setup_tlv_next(f3.body, f3.len, &woff, &tt, &vv, &vvl) == 0);
    }
    assert(woff == 80);

    printf("ALL BUS ROUND-TRIP TESTS PASS\n");
    return 0;
}
