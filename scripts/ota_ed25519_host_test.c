/*
 * ota_ed25519_host_test.c — host proof for the vendored orlp/ed25519
 * verify-only subset (main/third_party/ed25519, zlib license) that
 * ota_update.c uses for the v5.4 OTA image check.
 *
 * Two modes (run via scripts/ota_selftest.sh):
 *   no args  -> RFC 8032 §7.1 Ed25519 test vectors 1-3: every valid
 *               signature must verify AND every tampered signature /
 *               message must FAIL.
 *   3 args   -> image.bin pub.hex sig.hex: verify a 256 KiB image
 *               signed with python3-cryptography, then a flipped
 *               image byte must FAIL. Byte-for-byte the same call the
 *               OTA path makes over the mmap-ed slot:
 *               ed25519_verify(sig, raw_image, size, pub).
 *
 * SPDX-License-Identifier: GPL-3.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ed25519.h"

static int fails;

static void check(int ok, const char *name)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) {
        fails++;
    }
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static int hex2bin(const char *hex, unsigned char *out, size_t n)
{
    if (strlen(hex) != 2 * n) {
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        int hi = hexval(hex[2 * i]), lo = hexval(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return -1;
        }
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return 0;
}

/* RFC 8032 §7.1 test vectors 1-3 (verbatim). */
static void rfc8032_vectors(void)
{
    static const struct {
        const char *name;
        const char *pk;   /* 64 hex */
        const char *msg;  /* hex, may be empty */
        const char *sig;  /* 128 hex */
    } v[] = {
        { "RFC8032 7.1 TEST 1 (empty message)",
          "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
          "",
          "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
          "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b" },
        { "RFC8032 7.1 TEST 2 (1 byte)",
          "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
          "72",
          "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
          "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00" },
        { "RFC8032 7.1 TEST 3 (2 bytes)",
          "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025",
          "af82",
          "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
          "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a" },
    };

    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        unsigned char pk[32], sig[64], msg[258];
        size_t mlen = strlen(v[i].msg) / 2;
        if (hex2bin(v[i].pk, pk, 32) < 0 || hex2bin(v[i].sig, sig, 64) < 0 ||
            (mlen && hex2bin(v[i].msg, msg, mlen) < 0)) {
            check(0, v[i].name);
            continue;
        }
        char name[96];
        /* valid signature verifies */
        snprintf(name, sizeof(name), "%s valid sig", v[i].name);
        check(ed25519_verify(sig, msg, mlen, pk) == 1, name);
        /* tampered signature (last byte) must FAIL */
        snprintf(name, sizeof(name), "%s tampered sig", v[i].name);
        unsigned char bad[64];
        memcpy(bad, sig, 64);
        bad[63] ^= 0x01;
        check(ed25519_verify(bad, msg, mlen, pk) == 0, name);
        /* tampered message must FAIL (empty message: use one 0x00 byte
         * — the same signature over a different message is invalid) */
        snprintf(name, sizeof(name), "%s tampered msg", v[i].name);
        unsigned char m2[258];
        if (mlen == 0) {
            m2[0] = 0x00;
            check(ed25519_verify(sig, m2, 1, pk) == 0, name);
        } else {
            memcpy(m2, msg, mlen);
            m2[mlen / 2] ^= 0x80;   /* flip a middle byte */
            check(ed25519_verify(sig, m2, mlen, pk) == 0, name);
        }
    }
}

static unsigned char *read_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    unsigned char *buf = malloc((size_t)sz ? (size_t)sz : 1);
    if (!buf || (sz && fread(buf, 1, (size_t)sz, f) != (size_t)sz)) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static char *read_text(const char *path)
{
    size_t n = 0;
    unsigned char *raw = read_file(path, &n);
    if (!raw) {
        return NULL;
    }
    char *s = malloc(n + 1);
    if (s) {
        memcpy(s, raw, n);
        s[n] = 0;
        /* trim trailing newline the shell heredoc/echo may add */
        while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) {
            s[--n] = 0;
        }
    }
    free(raw);
    return s;
}

/* The OTA runtime check, byte for byte: Ed25519-verify a raw image. */
static int image_mode(const char *img_path, const char *pub_path,
                      const char *sig_path)
{
    size_t ilen = 0;
    unsigned char *img = read_file(img_path, &ilen);
    char *pub_hex = read_text(pub_path);
    char *sig_hex = read_text(sig_path);
    if (!img || !pub_hex || !sig_hex) {
        fprintf(stderr, "cannot read %s / %s / %s\n", img_path, pub_path,
                sig_path);
        return 1;
    }
    unsigned char pub[32], sig[64];
    if (hex2bin(pub_hex, pub, 32) < 0 || hex2bin(sig_hex, sig, 64) < 0) {
        fprintf(stderr, "pub/sig not 64/128 hex chars\n");
        return 1;
    }
    printf("image: %zu bytes, pub %.16s..., sig %.16s...\n", ilen, pub_hex,
           sig_hex);

    char name[96];
    snprintf(name, sizeof(name), "python3-cryptography sig over %zu-byte image",
             ilen);
    check(ed25519_verify(sig, img, ilen, pub) == 1, name);
    snprintf(name, sizeof(name), "flipped image byte rejected");
    img[ilen / 2] ^= 0x01;
    check(ed25519_verify(sig, img, ilen, pub) == 0, name);

    free(img);
    free(pub_hex);
    free(sig_hex);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 1) {
        rfc8032_vectors();
    } else if (argc == 4) {
        if (image_mode(argv[1], argv[2], argv[3]) != 0) {
            return 2;
        }
    } else {
        fprintf(stderr, "usage: %s [image.bin pub.hex sig.hex]\n", argv[0]);
        return 2;
    }

    if (fails) {
        printf("%d FAILURE(S)\n", fails);
        return 1;
    }
    printf("ALL TESTS PASSED\n");
    return 0;
}
