#!/usr/bin/env bash
#
# ota_selftest.sh — v5.4 OTA Ed25519 host selftest (no ESP headers):
#   1. gcc host compile of the vendored orlp/ed25519 verify-only
#      subset (main/third_party/ed25519) + the test binary (-Werror).
#   2. RFC 8032 §7.1 test vectors 1-3: valid signatures verify and
#      tampered signatures / messages are rejected.
#   3. A 256 KiB image signed with python3-cryptography is verified
#      by the vendored code (byte-for-byte the call ota_update.c makes
#      over the mmap-ed OTA slot), plus a flipped-byte rejection.
#
# Usage: scripts/ota_selftest.sh
# Exit: 0 = all green, nonzero = a check failed.

set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
ED="$REPO/main/third_party/ed25519/src"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

echo "== gcc host compile (vendored ed25519 subset + test, -Werror) =="
gcc -O2 -std=c99 -Wall -Wextra -Werror -I"$ED" \
    "$REPO/scripts/ota_ed25519_host_test.c" \
    "$ED/fe.c" "$ED/ge.c" "$ED/sc.c" "$ED/sha512.c" "$ED/verify.c" \
    -o "$WORK/ota_ed25519_host_test"
echo "compiled clean (rc=0)"

echo
echo "== RFC 8032 §7.1 test vectors 1-3 (valid + tampered sig/msg) =="
"$WORK/ota_ed25519_host_test"

echo
echo "== 256 KiB image signed with python3-cryptography =="
python3 - "$WORK" <<'PY'
import os
import sys
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

work = sys.argv[1]
img = os.urandom(256 * 1024)
sk = Ed25519PrivateKey.generate()
sig = sk.sign(img)  # detached Ed25519 signature over the raw image
pub = sk.public_key().public_bytes(serialization.Encoding.Raw,
                                   serialization.PublicFormat.Raw)
assert len(img) == 256 * 1024 and len(sig) == 64 and len(pub) == 32
with open(os.path.join(work, "ota_image.bin"), "wb") as f:
    f.write(img)
with open(os.path.join(work, "ota_pub.hex"), "w") as f:
    f.write(pub.hex())
with open(os.path.join(work, "ota_sig.hex"), "w") as f:
    f.write(sig.hex())
print("signed 262144-byte image with Ed25519 (python cryptography)")
PY
"$WORK/ota_ed25519_host_test" "$WORK/ota_image.bin" "$WORK/ota_pub.hex" \
    "$WORK/ota_sig.hex"

echo
echo "== same suite under ASan + UBSan (s31: closed the sanitizer gap) =="
# -fno-sanitize=shift-base: the vendored orlp/ed25519 (ref10) field
# arithmetic deliberately left-shifts negative int64 (two's-complement
# idiom, well-defined on every real target, UB per the C standard).
# Only that ONE check class is suppressed for the vendored objects —
# all memory-error (ASan) and all other UBSan checks stay on.
gcc -O1 -g -std=c99 -Wall -Wextra -Werror -I"$ED" \
    -fsanitize=address,undefined -fno-sanitize=shift-base \
    -fno-sanitize-recover=all \
    -fno-omit-frame-pointer \
    "$REPO/scripts/ota_ed25519_host_test.c" \
    "$ED/fe.c" "$ED/ge.c" "$ED/sc.c" "$ED/sha512.c" "$ED/verify.c" \
    -o "$WORK/ota_ed25519_host_test_asan"
"$WORK/ota_ed25519_host_test_asan"          # RFC 8032 vectors under ASan
"$WORK/ota_ed25519_host_test_asan" "$WORK/ota_image.bin" \
    "$WORK/ota_pub.hex" "$WORK/ota_sig.hex"

echo
echo "OTA ED25519 HOST SELFTEST PASSED"
