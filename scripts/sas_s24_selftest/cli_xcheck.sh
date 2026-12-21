#!/usr/bin/env bash
#
# cli_xcheck.sh — independent §8.5 formula cross-check via the OpenSSL
# CLI TOOL (a third implementation, distinct from both the fake CLI's
# in-process EVP calls and the PSA-shim path the engine code uses).
#
# Chain, on the RFC 7748 §6.1 fixed vectors:
#   shared   = X25519(a_priv, b_pub)                      (RFC vector,
#             re-derived + cross-checked before use — see evidence)
#   K_setup  = HKDF-SHA256(ikm=shared, salt="", info="clock-v5/setup")
#   SAS      = "%06u" of u32be(HMAC-SHA256(K_setup,"sas")[0:4]) % 10^6
#
# The CLI-tool HKDF/HMAC results are compared against the same
# computations performed in-process through the actual PSA shim the
# engine uses (fake_idf/psa/crypto.h, included by setup_channel.c).
# Exit 0 = both paths agree on K_setup AND on the 6 SAS digits.

set -euo pipefail
SELF="$(cd "$(dirname "$0")" && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

INFO="clock-v5/setup"

# --- shared secret: RFC 7748 §6.1 K (independently re-derived and
# cross-checked against pub(a)/pub(b)/symmetry before use; see the
# session evidence) ---
SHARED=4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742

# --- CLI-tool K_setup: HKDF-SHA256, salt "" (== HashLen zeros per RFC
# 5869 salt-not-provided), info "clock-v5/setup", 32 bytes ---
CLI_K=$(openssl kdf -keylen 32 -kdfopt digest:SHA256 \
        -kdfopt hexkey:"$SHARED" -kdfopt salt: -kdfopt info:"$INFO" \
        HKDF | tr -d ':\n' | tr 'A-F' 'a-f')

# --- CLI-tool SAS digits: HMAC-SHA256(K_setup, "sas"), first 4 bytes
# u32be, % 10^6, %06u ---
MAC=$(printf %s sas | openssl dgst -sha256 -mac hmac \
      -macopt hexkey:"$CLI_K" -binary | od -An -tx1 | tr -d ' \n')
B0=$((16#${MAC:0:2})); B1=$((16#${MAC:2:2})); B2=$((16#${MAC:4:2})); B3=$((16#${MAC:6:2}))
V=$((B0 * 16777216 + B1 * 65536 + B2 * 256 + B3))
CLI_SAS=$(printf '%06u' $((V % 1000000)))

# --- in-process path: the SAME psa shim functions setup_channel.c
# calls (psa_key_derivation_* output, psa_import_key + psa_mac_compute
# with the sas_digits() reading), compiled standalone ---
cat > "$WORK/xcheck.c" <<EOF
#include <stdio.h>
#include <string.h>
#include <psa/crypto.h>
int main(void)
{
    /* RFC 7748 §6.1 shared secret (hex above) */
    static const uint8_t shared[32] = {
        0x4a,0x5d,0x9d,0x5b,0xa4,0xce,0x2d,0xe1,0x72,0x8e,0x3b,0xf4,
        0x80,0x35,0x0f,0x25,0xe0,0x7e,0x21,0xc9,0x47,0xd1,0x9e,0x33,
        0x76,0xf0,0x9b,0x3c,0x1e,0x16,0x17,0x42 };
    /* K_setup via the shim's HKDF (the path x25519_k_setup drives) */
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    uint8_t k_setup[32];
    if (psa_key_derivation_setup(
            &op, PSA_ALG_KEY_AGREEMENT(PSA_ALG_ECDH,
                                       PSA_ALG_HKDF(PSA_ALG_SHA_256)))
            != PSA_SUCCESS
        || psa_key_derivation_input_bytes(
            &op, PSA_KEY_DERIVATION_INPUT_SECRET, shared, 32) != PSA_SUCCESS
        || psa_key_derivation_input_bytes(
            &op, PSA_KEY_DERIVATION_INPUT_INFO,
            (const uint8_t *)"$INFO", (size_t)strlen("$INFO")) != PSA_SUCCESS
        || psa_key_derivation_output_bytes(&op, k_setup, 32) != PSA_SUCCESS) {
        fprintf(stderr, "shim HKDF failed\n");
        return 1;
    }
    psa_key_derivation_abort(&op);
    /* SAS via the shim's HMAC import + mac_compute (sas_digits path) */
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&a, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&a, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_key_id_t id = 0;
    uint8_t mac[32];
    size_t ml = 0;
    if (psa_import_key(&a, k_setup, 32, &id) != PSA_SUCCESS
        || psa_mac_compute(id, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                           (const uint8_t *)"sas", 3, mac, sizeof(mac),
                           &ml) != PSA_SUCCESS) {
        fprintf(stderr, "shim HMAC failed\n");
        return 1;
    }
    psa_destroy_key(id);
    uint32_t v = ((uint32_t)mac[0] << 24) | ((uint32_t)mac[1] << 16)
               | ((uint32_t)mac[2] << 8) | (uint32_t)mac[3];
    for (int i = 0; i < 32; i++) { printf("%02x", k_setup[i]); }
    printf("\n%06u\n", (unsigned)(v % 1000000u));
    return 0;
}
EOF
gcc -O1 -Wall -Wextra -Werror -I"$SELF/fake_idf" "$WORK/xcheck.c" -lcrypto \
    -o "$WORK/xcheck"
mapfile -t XC < <("$WORK/xcheck")
SHIM_K=${XC[0]}
SHIM_SAS=${XC[1]}

echo "shared (RFC 7748 §6.1): $SHARED"
echo "K_setup  openssl CLI   : $CLI_K"
echo "K_setup  psa-shim path : $SHIM_K"
echo "SAS     openssl CLI   : $CLI_SAS"
echo "SAS     psa-shim path : $SHIM_SAS"

if [ "$CLI_K" != "$SHIM_K" ]; then
    echo "FAIL: K_setup mismatch (CLI tool vs psa shim)"
    exit 1
fi
if [ "$CLI_SAS" != "$SHIM_SAS" ]; then
    echo "FAIL: SAS digits mismatch (CLI tool vs psa shim)"
    exit 1
fi
echo "PASS: §8.5 K_setup + SAS formula agree across the OpenSSL CLI tool and the psa-shim path"
