#!/usr/bin/env bash
#
# ota_stream_selftest.sh — v5.5 §18.4 bus-streaming OTA host selftest
# (no ESP headers):
#   1. python3-cryptography generates a 4219-byte image (4 full 1024
#      blocks + a 123-byte tail) with detached Ed25519 signatures from
#      TWO keypairs over the SAME image: key A (installed at stream 1's
#      BEGIN) and key B (the v5.5.1 mid-stream rotation key).
#   2. gcc host compile of the REAL protocol code (main/include/
#      bus_proto.h + main/bus_proto.c) + the vendored orlp/ed25519
#      verify subset + the test (-Werror).
#   3. The test drives the P4 admission gates (seq/len/completion/ver),
#      the MAC message builders (OpenSSL HMAC standing in for PSA), the
#      end-to-end Ed25519 verify over the reassembled slot and the
#      v5.5.1 session verify-key snapshot model (mid-stream rotation
#      must not kill the running stream).
#
# Also re-runs scripts/ota_epoch_host_test.c (the v5.5 epoch/avail
# regression) the same way.
#
# Usage: scripts/ota_stream_selftest.sh
# Exit: 0 = all green, nonzero = a check failed.

set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
BP="$REPO/main"
ED="$BP/third_party/ed25519/src"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

echo "== fixture: 4219-byte image + 2x detached Ed25519 signature =="
python3 - "$WORK" <<'PY'
import os
import sys
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

work = sys.argv[1]
img = os.urandom(4219)   # 4 * 1024 + 123: exercises the short tail block
sk = Ed25519PrivateKey.generate()
sig = sk.sign(img)       # detached Ed25519 signature over the raw image
pub = sk.public_key().public_bytes(serialization.Encoding.Raw,
                                   serialization.PublicFormat.Raw)
assert len(sig) == 64 and len(pub) == 32
# v5.5.1 rotation model: key B signs the SAME image, so the key is the
# only variable between stream 1 (signed by A, installed at BEGIN) and
# the next stream after the mid-stream rotation.
sk2 = Ed25519PrivateKey.generate()
sig2 = sk2.sign(img)
pub2 = sk2.public_key().public_bytes(serialization.Encoding.Raw,
                                    serialization.PublicFormat.Raw)
assert len(sig2) == 64 and len(pub2) == 32
with open(os.path.join(work, "img.bin"), "wb") as f:
    f.write(img)
with open(os.path.join(work, "pub.hex"), "w") as f:
    f.write(pub.hex())
with open(os.path.join(work, "sig.hex"), "w") as f:
    f.write(sig.hex())
with open(os.path.join(work, "pub2.hex"), "w") as f:
    f.write(pub2.hex())
with open(os.path.join(work, "sig2.hex"), "w") as f:
    f.write(sig2.hex())
print("signed 4219-byte image with Ed25519 x2 (key A + rotation key B)")
PY

echo
echo "== gcc host compile (bus_proto.c + vendored ed25519 + test, -Werror) =="
gcc -O2 -std=gnu99 -Wall -Wextra -Werror -I"$BP/include" -I"$ED" \
    "$REPO/scripts/ota_stream_host_test.c" \
    "$BP/bus_proto.c" \
    "$ED/fe.c" "$ED/ge.c" "$ED/sc.c" "$ED/sha512.c" "$ED/verify.c" \
    -o "$WORK/ota_stream_host_test" -lcrypto
echo "compiled clean (rc=0)"

echo
echo "== v5.5 §18.4 streaming rules (gates + MAC layouts + reassembly) =="
"$WORK/ota_stream_host_test" "$WORK/img.bin" "$WORK/pub.hex" \
    "$WORK/sig.hex" "$WORK/pub2.hex" "$WORK/sig2.hex"

echo
echo "== same suite under ASan + UBSan (s31: closed the sanitizer gap —
every other C suite in this chain already ran plain+ASan/UBSan) =="
# -fno-sanitize=shift-base: vendored orlp/ed25519 (ref10) deliberately
# left-shifts negative int64 (two's-complement idiom, benign UB class);
# only that check class is suppressed — ASan + all other UBSan stay on.
gcc -O1 -g -std=gnu99 -Wall -Wextra -Werror -I"$BP/include" -I"$ED" \
    -fsanitize=address,undefined -fno-sanitize=shift-base \
    -fno-sanitize-recover=all \
    -fno-omit-frame-pointer \
    "$REPO/scripts/ota_stream_host_test.c" \
    "$BP/bus_proto.c" \
    "$ED/fe.c" "$ED/ge.c" "$ED/sc.c" "$ED/sha512.c" "$ED/verify.c" \
    -o "$WORK/ota_stream_host_test_asan" -lcrypto
"$WORK/ota_stream_host_test_asan" "$WORK/img.bin" "$WORK/pub.hex" \
    "$WORK/sig.hex" "$WORK/pub2.hex" "$WORK/sig2.hex"

echo
echo "== regression: v5.5 key-epoch / offer MAC host test =="
gcc -O2 -std=gnu99 -Wall -Wextra -Werror -I"$BP/include" \
    "$REPO/scripts/ota_epoch_host_test.c" -o "$WORK/ota_epoch_host_test" \
    -lcrypto
"$WORK/ota_epoch_host_test"
gcc -O1 -g -std=gnu99 -Wall -Wextra -Werror -I"$BP/include" \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -fno-omit-frame-pointer \
    "$REPO/scripts/ota_epoch_host_test.c" -o "$WORK/ota_epoch_host_test_asan" \
    -lcrypto
"$WORK/ota_epoch_host_test_asan"

echo
echo "OTA STREAM HOST SELFTEST PASSED"
