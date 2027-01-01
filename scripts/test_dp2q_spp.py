# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare a configured dp2 Quattro decoder with its independently exported SPP TIFF."""

from argparse import ArgumentParser
import ctypes as ct
from hashlib import sha256
from pathlib import Path
from time import perf_counter

from test_jxl_dng import Info, Options, load


SPP_DEVELOPED = 1 << 14
HIGH_BIT_DEPTH = 1 << 6
EMBEDDED_PREVIEW = 1 << 4


def decode(lib, path, pixel_format, preview=False):
    limit = 160 if preview else 0
    options = Options(ct.sizeof(Options), pixel_format, limit, limit, 1, preview, None, -1, 1, 1)
    image = ct.c_void_p()
    start = perf_counter()
    status = lib.yaiv_decode_file(str(path).encode("utf-8"), ct.byref(options), ct.byref(image))
    elapsed = (perf_counter() - start) * 1000
    if status != 0 or not image.value:
        raise RuntimeError(f"{path}: decode failed with status {status}")
    try:
        info = Info()
        assert lib.yaiv_image_get_info(image, ct.byref(info)) == 0
        assert info.format == pixel_format
        pixels = lib.yaiv_image_get_pixels(image)
        digest = sha256()
        row_bytes = info.width * (8 if pixel_format == 2 else 4)
        assert pixels and info.stride >= row_bytes
        for row in range(info.height):
            digest.update((ct.c_ubyte * row_bytes).from_address(pixels + row * info.stride))
        return info, digest.hexdigest(), elapsed
    finally:
        lib.yaiv_image_release(image)


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("dll", type=Path)
    parser.add_argument("x3f", type=Path)
    parser.add_argument("official_tiff", type=Path)
    args = parser.parse_args()
    lib = load(args.dll)
    x3f = args.x3f.resolve(strict=True)
    tiff = args.official_tiff.resolve(strict=True)

    preview, _, elapsed = decode(lib, x3f, 1, preview=True)
    assert preview.flags & EMBEDDED_PREVIEW and not preview.flags & SPP_DEVELOPED
    assert max(preview.width, preview.height) <= 160
    print(f"Camera preview: {preview.width}×{preview.height}, {elapsed:.1f} ms", flush=True)
    for pixel_format, label in ((2, "scRGB half-float"), (1, "SDR")):
        actual, pixels, elapsed = decode(lib, x3f, pixel_format)
        reference, reference_pixels, _ = decode(lib, tiff, pixel_format)
        assert actual.flags & SPP_DEVELOPED and actual.flags & HIGH_BIT_DEPTH, hex(actual.flags)
        assert not reference.flags & SPP_DEVELOPED and reference.flags & HIGH_BIT_DEPTH
        assert (actual.width, actual.height) == (reference.width, reference.height)
        assert (actual.full_w, actual.full_h) == (reference.full_w, reference.full_h)
        assert pixels == reference_pixels, f"{label}: viewer pixel buffers differ"
        print(f"{label}: {actual.width}×{actual.height}, {elapsed:.1f} ms, SHA-256 {pixels}", flush=True)


if __name__ == "__main__":
    main()
