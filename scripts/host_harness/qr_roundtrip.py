#!/usr/bin/env python3
"""qr_roundtrip.py — decode the harness-rendered pairing QR back to the
exact announce payload (B2.2: the S18 session proved this with a one-off
cv2 call, WORKLOG.md:779-781; this persists it as a repeatable check).

The settings-qr harness page (ui_visual_harness.c 4c) renders the REAL
lv_qrcode widget with the REAL announce payload the fake setup channel
builds (ui_model_fake.c harness_setup_fake_announce — byte-identical to
setup_channel.c's on_announce construction):
    "shclock1|" + pass32 + "|" + hex(pub32)
with fixed values (base32-shaped pass + static pubkey) so the snap is
reproducible. This script decodes the QR out of the rendered PPM with
opencv and compares it to that exact 106-char string: what the user's
phone would scan on the device must round-trip through the whole
LVGL-canvas pipeline (qrcodegen bytes -> lv_qrcode I1 canvas -> 16-bit
RGB565 panel path -> camera).

Usage: python3 qr_roundtrip.py <snap_settings_qr.ppm> [--expect STR]
Exit 0 iff the decode matches.
"""
import argparse
import sys

import cv2
import numpy as np

# The fake announce's fixed material — same constants as
# scripts/host_harness/ui_model_fake.c (harness_setup_fake_announce);
# BUS_SETUP_QR_PREFIX is "shclock1" (main/bus_proto.h).
FAKE_PASS = "JBSWY3DPEHPK3PXPJBSWY3DPEHPK3PXP"
FAKE_PUB = bytes([
    0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0xf6, 0x07, 0x18,
    0x29, 0x3a, 0x4b, 0x5c, 0x6d, 0x7e, 0x8f, 0x90,
    0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
    0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00,
])
EXPECTED = "shclock1|" + FAKE_PASS + "|" + FAKE_PUB.hex()


def read_ppm_rgb(path):
    raw = open(path, "rb").read()
    parts = raw.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    assert parts[2] == b"255", parts[2]
    img = np.frombuffer(parts[3], dtype=np.uint8).reshape(h, w, 3)
    return img


def _parse(out):
    """cv2's detectAndDecode return tuple varies across 4.x versions
    (retval / decoded str / points / straight_qrcode, different orders);
    pick the parts by type."""
    info = next((x for x in out if isinstance(x, str)), "")
    pts = next((x for x in out if hasattr(x, "shape")
                and x.ndim == 3 and x.size >= 8), None)  # (1,4,2) corners
    ok = any(isinstance(x, (bool, np.bool_)) and x for x in out) or bool(info)
    return ok, info, pts


def try_decode(img):
    """decodeAndDecode on full frame; on failure retry on 4x upscale
    (small 100x100 QRs decode more reliably upscaled)."""
    det = cv2.QRCodeDetector()
    ok, info, pts = _parse(det.detectAndDecode(img))
    if ok and info:
        return info, pts, "full-frame"
    big = cv2.resize(img, None, fx=4, fy=4,
                     interpolation=cv2.INTER_NEAREST)
    ok, info, pts = _parse(det.detectAndDecode(big))
    if ok and info:
        return info, pts, "4x-upscaled"
    return None, None, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ppm", help="snap_settings_qr.ppm (the QR page)")
    ap.add_argument("--expect", default=EXPECTED,
                    help="expected payload (default: the fake announce)")
    args = ap.parse_args()

    img = read_ppm_rgb(args.ppm)
    print(f"{args.ppm}: {img.shape[1]}x{img.shape[0]}")
    # cv2 wants BGR
    decoded, pts, mode = try_decode(cv2.cvtColor(img, cv2.COLOR_RGB2BGR))

    if decoded is None:
        print("RESULT: DECODE FAILED — no QR found in the render")
        return 1

    box = np.round(pts).astype(int).reshape(-1, 2) if pts is not None else None
    print(f"QR found ({mode}) at {box.tolist() if box is not None else '?'}")
    print(f"decoded  ({len(decoded)} chars): {decoded}")
    print(f"expected ({len(args.expect)} chars): {args.expect}")
    if decoded == args.expect:
        print("RESULT: PASS — exact payload round-trip")
        return 0
    print("RESULT: FAIL — decoded != expected")
    return 1


if __name__ == "__main__":
    sys.exit(main())
