# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline native clipboard PNG check. Pass the Release DLL and optional files to time."""
import ctypes as c
import io
from pathlib import Path
import sys
import tempfile
import time

from PIL import Image

from windows_clipboard_animation import kernel
from windows_extended_formats import ROOT, bind, decode


def encode(dll, source):
    status, image, info = decode(dll, source, 0, 0, preview=False, flags=1)
    assert status == 0 and info.format == 1
    try:
        start = time.perf_counter()
        handle = dll.yaiv_clipboard_png(image)
        elapsed = time.perf_counter() - start
        assert handle
        try:
            ptr = kernel.GlobalLock(handle)
            assert ptr
            try:
                data = c.string_at(ptr, kernel.GlobalSize(handle))
            finally:
                kernel.GlobalUnlock(handle)
        finally:
            assert not kernel.GlobalFree(handle)
        with Image.open(io.BytesIO(data)) as png:
            assert png.size == (info.width, info.height) and png.mode == "RGBA"
            assert png.info["srgb"] == 0 and png.info["gamma"] == 0.45455
            assert tuple(map(round, png.info["dpi"])) == (96, 96)
            png.verify()
        out = Image.open(io.BytesIO(data)).tobytes()
        raw = c.string_at(dll.yaiv_image_get_pixels(image), info.bytes)
        print(f"{source.name} {info.width}x{info.height} {len(data)} bytes, encode {elapsed * 1000:.1f} ms")
        return out, raw
    finally:
        dll.yaiv_image_release(image)


def winrt_rgba(premultiplied):
    # WinRT BitmapEncoder truncates twice (including the reciprocal).
    pixels = bytearray()
    for b, g, r, a in zip(*[iter(premultiplied)] * 4):
        scale = (255 << 16) // a if a else 1 << 16
        pixels.extend(min(255, v * scale >> 16) for v in (r, g, b))
        pixels.append(a)
    return bytes(pixels)


def check(dll, folder):
    assert not dll.yaiv_clipboard_png(None)
    # All alpha levels, color ramps, asymmetric red/blue. Repeat across
    # independent DEFLATE block boundaries and a partial final strip.
    ramp = bytes(v for a in range(256) for x in range(257)
                 for v in (x % 256, (x * 137) % 256, 255 - x % 256, a))
    for width, height in [(1, 1), (257, 256), (257, 2311)]:
        source = folder / "透明.png"
        size = width * height * 4
        Image.frombytes("RGBA", (width, height), (ramp * 10)[:size]).save(source)
        out, raw = encode(dll, source)
        expected = winrt_rgba(raw[:len(ramp)])
        assert out == (expected * 10)[:size]
    print("PASS single pixel, alpha and color ramps, multiple strips, WinRT color metadata")


if __name__ == "__main__":
    lib = bind(Path(sys.argv[1]))
    lib.yaiv_clipboard_png.argtypes = [c.c_void_p]
    lib.yaiv_clipboard_png.restype = c.c_void_p
    with tempfile.TemporaryDirectory(dir=ROOT / ".cache") as temp:
        check(lib, Path(temp))
    for path in sys.argv[2:]:
        encode(lib, Path(path))
