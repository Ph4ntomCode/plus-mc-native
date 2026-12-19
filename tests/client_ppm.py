# SPDX-License-Identifier: GPL-3.0-or-later
"""PPM and pixel helpers shared by native client mod tests."""
OVERLAY = (255, 0, 255)
BACKGROUND = (32, 40, 48)
RUST_MARKER = (0, 255, 255)
CPP_MARKER = (0, 255, 0)


def read_ppm(path):
    data = path.read_bytes()
    if not data.startswith(b"P6\n"):
        raise AssertionError("not a P6 PPM")
    pos = data.index(b"\n") + 1
    second = data.index(b"\n", pos)
    width, height = map(int, data[pos:second].split())
    if data[second + 1:second + 4] != b"255" or data[second + 4:second + 5] != b"\n":
        raise AssertionError("unexpected PPM max value")
    start = second + 5
    pixels = data[start:]
    if len(pixels) != width * height * 3:
        raise AssertionError("truncated PPM pixel data")
    return width, height, pixels


def pixel(pixels, width, x, y):
    at = (y * width + x) * 3
    return tuple(pixels[at:at + 3])
