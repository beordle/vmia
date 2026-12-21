#!/usr/bin/env python3
"""Checks a frame `vmia run --debug gui-dump-png` wrote of tests/android/screen.c's screen: an RGB
PNG of W x H whose left half is red and right half blue (the colours the guest painted into
/dev/fb0, R,G,B,X, as the host shows them).

    screen_png.py FILE W H
"""
import struct
import sys
import zlib


def main() -> int:
    path, width, height = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    data = open(path, "rb").read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        print(f"{path}: not a PNG")
        return 1
    at, idat, size = 8, b"", None
    while at < len(data):
        length, kind = struct.unpack(">I4s", data[at:at + 8])
        body = data[at + 8:at + 8 + length]
        if kind == b"IHDR":
            size = struct.unpack(">II", body[:8]) + (body[8], body[9])
        elif kind == b"IDAT":
            idat += body
        at += 12 + length
    if size != (width, height, 8, 2):
        print(f"{path}: {size}, not {width}x{height} RGB")
        return 1
    rows = zlib.decompress(idat)
    stride = 1 + 3 * width

    def pixel(x: int, y: int) -> tuple:
        o = y * stride + 1 + 3 * x
        return tuple(rows[o:o + 3])

    left, right = pixel(width // 4, height // 2), pixel(3 * width // 4, height // 2)
    if left != (255, 0, 0) or right != (0, 0, 255):
        print(f"{path}: left {left}, right {right}: not red and blue")
        return 1
    print("PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
