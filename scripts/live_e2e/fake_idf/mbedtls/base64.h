#pragma once
/* mbedtls/base64 shim (same surface as the net_selftest fake; the
 * implementation is in live_stubs.c). */
#include <stddef.h>
int mbedtls_base64_decode(unsigned char *dst, size_t dlen, size_t *olen,
                          const unsigned char *src, size_t slen);
