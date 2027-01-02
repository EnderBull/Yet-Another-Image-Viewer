# SPDX-License-Identifier: GPL-3.0-or-later
"""Check preview and full X3F decoding and optionally compare with an older build."""
from argparse import ArgumentParser
import ctypes as ct
from hashlib import sha256
from pathlib import Path
from statistics import median
from time import perf_counter

from test_jxl_dng import Info, Options, load


def decode(lib, path, preview, pixel_format, compare_pixels, camera=False):
    options = Options(ct.sizeof(Options), pixel_format, 160 if preview else 0,
                      160 if preview else 0, 1, preview, None, -1, 5 if camera else 1, 1)
    image = ct.c_void_p()
    start = perf_counter()
    status = lib.yaiv_decode_file(str(path).encode("utf-8"), ct.byref(options), ct.byref(image))
    elapsed_ms = (perf_counter() - start) * 1000
    if status != 0 or not image.value:
        raise ValueError(f"{path}: decode failed with status {status}")
    try:
        info = Info()
        assert lib.yaiv_image_get_info(image, ct.byref(info)) == 0
        pixels = lib.yaiv_image_get_pixels(image)
        assert pixels and info.width > 0 and info.height > 0
        if preview:
            assert info.flags & 16, "expected a camera preview"
            assert max(info.width, info.height) <= 160
        elif camera and info.flags & (1 << 14):
            with path.open("rb") as file:
                header = file.read(52)
            pos = 28 if int.from_bytes(header[4:8], "little") < 0x40000 else 40
            canvas = [int.from_bytes(header[i:i+4], "little") for i in (pos, pos+4)]
            assert sorted((info.width, info.height)) == sorted(canvas)
            assert not info.flags & (8 | 16 | 64)
        else:
            assert info.flags & 64 and not info.flags & (8 | 16), "expected full high-bit-depth RAW"
            assert (info.width, info.height) == (info.full_w, info.full_h)
            assert info.format == pixel_format
        digest = sha256()
        if compare_pixels:
            row_bytes = info.width * (8 if info.format == 2 else 4)
            assert info.stride >= row_bytes
            for row in range(info.height):
                digest.update((ct.c_ubyte * row_bytes).from_address(pixels + row * info.stride))
        return elapsed_ms, (info.width, info.height, info.format, digest.hexdigest())
    finally:
        lib.yaiv_image_release(image)


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("dll", type=Path)
    parser.add_argument("files", type=Path, nargs="+")
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--repeat", type=int, default=3)
    args = parser.parse_args()
    if args.repeat < 1:
        parser.error("--repeat must be at least 1")
    lib = load(args.dll)
    baseline = load(args.baseline) if args.baseline else None
    for path in args.files:
        path = path.resolve(strict=True)
        for preview, fmt, label in ((True, 1, "preview"), (False, 1, "display"), (False, 2, "full"), (False, 1, "SDR")):
            count = 1 if label == "SDR" else args.repeat
            times, old_times = [], []
            for _ in range(count):
                elapsed, signature = decode(lib, path, preview, fmt, not preview, label == "display")
                times.append(elapsed)
                if baseline and label != "display":
                    old_ms, old_signature = decode(baseline, path, preview, fmt, not preview)
                    old_times.append(old_ms)
                    if not preview:
                        assert signature == old_signature, f"{path.name}: {label} pixels differ"
            comparison = f" (was {median(old_times):.1f} ms)" if old_times else ""
            width, height, _, digest = signature
            print(f"{path.name} {label} {width}x{height} {median(times):.1f} ms{comparison} {digest if not preview else ''}",
                  flush=True)


if __name__ == "__main__":
    main()
