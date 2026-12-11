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

    printf("ALL BUS ROUND-TRIP TESTS PASS\n");
    return 0;
}
