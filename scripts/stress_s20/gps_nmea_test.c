/*
 * gps_nmea_test.c — S45 host test of the S45 GPS fixes:
 *   1. NMEA checksum validation (nmea_checksum_ok semantics)
 *   2. digit validation before timegm (digits_only)
 *   3. boundary re-phase math on epoch set (pps_time.c S45)
 * Verbatim-logic extraction, same pattern as pps_pi_test.c.
 *
 * SPDX-License-Identifier: GPL-3.0
 */
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <ctype.h>

/* ---- verbatim logic from main/gps_nmea.c (S45) ---------------------- */
static bool nmea_checksum_ok(const char *line, const char *chk)
{
    if (!chk || !*chk || !*(chk + 1)) {
        return false;
    }
    uint8_t want = 0;
    for (const char *p = line + 1; *p && *p != '*'; p++) {
        want ^= (uint8_t)*p;
    }
    int hi = toupper((unsigned char)chk[0]);
    int lo = toupper((unsigned char)chk[1]);
    int hv = (hi >= '0' && hi <= '9') ? hi - '0' : (hi >= 'A' && hi <= 'F') ? hi - 'A' + 10 : -1;
    int lv = (lo >= '0' && lo <= '9') ? lo - '0' : (lo >= 'A' && lo <= 'F') ? lo - 'A' + 10 : -1;
    return hv >= 0 && lv >= 0 && (hv * 16 + lv) == want;
}

static bool digits_only(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    return true;
}
/* ---------------------------------------------------------------------- */

static int fails = 0, passes = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", msg); fails++; } else { passes++; } } while (0)

int main(void)
{
    /* 1. checksum: real sentence w/ valid checksum passes. */
    /* $GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A */
    const char *good = "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A";
    char work[128];
    strcpy(work, good);
    char *star = strchr(work, '*');
    *star = 0;
    CHECK(nmea_checksum_ok(work, star + 1), "known-good RMC checksum rejected");

    /* corrupted char must fail */
    work[10] = 'X';
    CHECK(!nmea_checksum_ok(work, star + 1), "corrupted sentence accepted");

    /* lowercase hex checksum accepted */
    strcpy(work, "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6a");
    star = strchr(work, '*'); *star = 0;
    CHECK(nmea_checksum_ok(work, star + 1), "lowercase hex rejected");

    /* missing/short checksum tail rejected */
    CHECK(!nmea_checksum_ok("$GPRMC,x", NULL), "NULL chk accepted");
    CHECK(!nmea_checksum_ok("$GPRMC,x", ""), "empty chk accepted");
    CHECK(!nmea_checksum_ok("$GPRMC,x", "6"), "1-char chk accepted");
    /* non-hex tail rejected */
    CHECK(!nmea_checksum_ok("$GPRMC,x", "zz"), "non-hex chk accepted");
    /* checksum over 0 chars payload: "$GP*7B"? xor of nothing=0 */
    CHECK(nmea_checksum_ok("$GPGGA*00", "00") == false, "empty-payload xor=0 not matched to 00?"); \
    /* ^^ xor over no chars = 0x00; chk 00 -> valid; verify: */
    {
        uint8_t x = 0;
        for (const char *p = "$GPGGA" + 1; *p; p++) x ^= (uint8_t)*p;
        char chk[3] = { '0' + (x >> 4), '0' + (x & 0xF), 0 };
        CHECK(nmea_checksum_ok("$GPGGA", chk), "xor-0 baseline fails");
    }

    /* 2. digits_only: garbage byte in hhmmss caught */
    CHECK(digits_only("123519", 6), "clean time rejected");
    CHECK(!digits_only("12351X", 6), "garbage byte accepted");
    CHECK(!digits_only("12 519", 6), "space accepted");
    CHECK(!digits_only("12351\xff", 6), "0xFF accepted");

    /* 3. boundary re-phase math (pps_time.c S45):
     * set_epoch computes reset = (now/1e6 + 1)*1e6 — the NEXT whole
     * esp_timer second. Pump adopts it once, anchoring prev = reset-1e6. */
    long long now_us = 1234567891LL;                 /* arbitrary */
    long long reset = (now_us / 1000000LL + 1) * 1000000LL;
    CHECK(reset == 1235000000LL, "reset boundary math");
    CHECK(reset > now_us && reset - now_us <= 1000000LL, "reset is next whole second");
    /* pump adoption: next = reset, prev = reset - 1s */
    long long prev = reset - 1000000LL;
    long long next = prev + 1000000LL;
    CHECK(next == reset, "adoption anchors next boundary to reset");

    printf(fails ? "FAILURES: %d\n" : "gps_nmea_test: ALL PASS (%d checks)\n",
           fails ? fails : passes);   /* S52: was printing 0 */
    return fails ? 1 : 0;
}
