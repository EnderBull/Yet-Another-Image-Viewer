# SPDX-License-Identifier: GPL-3.0-or-later
"""Smoke test Yaiv.Native against local JXL DNGs. No test images are bundled."""
from argparse import ArgumentParser
import ctypes as ct
import hashlib
from pathlib import Path
from time import perf_counter

class Options(ct.Structure):
    _fields_ = [(name, ct.c_int32) for name in ("size", "format", "max_w", "max_h", "orient", "preview")] + [
        ("cancel", ct.POINTER(ct.c_int32)), ("index", ct.c_int32), ("flags", ct.c_int32),
        ("scale", ct.c_float), ("region", ct.c_float*4), ("reserved", ct.c_int32)]

class Info(ct.Structure):
    _fields_ = [(name,ct.c_uint32) for name in ("width","height","stride","format","full_w","full_h","count","flags",
                                                "orientation")] + [("peak",ct.c_float),("size",ct.c_uint64)]

def load(dll):
    lib = ct.CDLL(str(dll.resolve(strict=True)))
    lib.yaiv_decode_file.argtypes = [ct.c_char_p,ct.POINTER(Options),ct.POINTER(ct.c_void_p)]
    lib.yaiv_image_get_info.argtypes = [ct.c_void_p,ct.POINTER(Info)]
    lib.yaiv_image_get_pixels.argtypes = [ct.c_void_p]
    lib.yaiv_image_get_pixels.restype = ct.c_void_p
    lib.yaiv_image_release.argtypes = [ct.c_void_p]
    lib.yaiv_image_release.restype = None
    return lib

def decode(lib, path, preview=False, raw=True, orientation=True, *, adobe_snow=False, pixel_format=1, digest=False):
    encoded = str(path.resolve(strict=True)).encode("utf-8")
    handle, info = ct.c_void_p(), Info()
    options = Options(ct.sizeof(Options),pixel_format,0,0,orientation,preview,None,-1,1,1)
    start = perf_counter()
    status = lib.yaiv_decode_file(encoded,ct.byref(options),ct.byref(handle))
    elapsed = perf_counter() - start
    if status or not handle.value:
        raise ValueError(f"{path.name} preview={preview} failed with status {status}")
    try:
        assert lib.yaiv_image_get_info(handle,ct.byref(info)) == 0
        ptr = lib.yaiv_image_get_pixels(handle)
        assert ptr and info.width and info.height and info.format == pixel_format
        row_bytes = (4 if pixel_format == 1 else 8) * info.width
        assert info.stride >= row_bytes and info.size >= info.height*info.stride
        print(path.name, "preview" if preview else "full", f"{info.width}x{info.height}",
              f"source {info.full_w}x{info.full_h}", f"flags {info.flags:#x}",
              f"{elapsed:.4f}s",flush=True)
        if digest:
            # Compare actual pixels, excluding any stride padding. The native
            # buffer stays alive until the finally block, no second full copy.
            checksum = hashlib.sha256()
            row = ct.c_uint8 * row_bytes
            for y in range(info.height):
                checksum.update(row.from_address(ptr + y * info.stride))
            print("SHA256", path.name, info.width, info.height, info.format, checksum.hexdigest(), flush=True)
        if adobe_snow and pixel_format == 1:
            # Pinned SDK sample 01. A missing OpcodeList2 can produce a
            # correctly sized high-depth frame with a strong magenta cast.
            if preview:
                if not info.flags & 16 or (info.width, info.height) != (256, 160):
                    raise ValueError("expected the fast embedded TIFF preview")
            else:
                if (info.width, info.height) != (9504, 6336) or not info.flags & 64 or info.flags & 24:
                    raise ValueError("expected the full 9504 x 6336 RAW")
                pixels = (ct.c_uint8 * info.size).from_address(ptr)
                offsets = [y * info.stride + 4*x for y in range(32, info.height, 64)
                           for x in range(32, info.width, 64)]
                blue, green, red = [sum(pixels[i+c] for i in offsets) / len(offsets) for c in range(3)]
                if not (blue > green > red and 70 < green < 200):
                    raise ValueError(f"check DNG linearization: RGB means {red}, {green}, {blue}")
        if raw and not preview:
            assert info.flags & 64 and not (info.flags & (8 | 16)), "expected high-bit-depth RAW, not a preview"
            assert (info.width,info.height) == (info.full_w,info.full_h)
        if hasattr(lib,'yaiv_image_get_source_version'):
            version1, version2 = (ct.c_uint64*6)(), (ct.c_uint64*6)()
            assert lib.yaiv_image_get_source_version(handle,ct.byref(version1))
            assert lib.yaiv_get_file_version(encoded,ct.byref(version2))
            assert bytes(version1)==bytes(version2), "clipboard/display source identity mismatch"
        return (info.width,info.height,info.full_w,info.full_h,info.flags)
    finally:
        lib.yaiv_image_release(handle)

if __name__ == "__main__":
    parser=ArgumentParser(description=__doc__)
    parser.add_argument("dll",type=Path)
    parser.add_argument("files",type=Path,nargs="+")
    parser.add_argument("--adobe-snow", action="store_true", help="require Adobe SDK sample 01 and check color")
    parser.add_argument("--full-hashes", action="store_true", help="hash full BGRA8 and RGBA16F pixels for regression comparisons")
    args=parser.parse_args()
    if not __debug__:
        parser.error("do not disable test assertions")
    lib=load(args.dll)
    for path in args.files:
        decode(lib,path,True,adobe_snow=args.adobe_snow)
        decode(lib,path,adobe_snow=args.adobe_snow,digest=args.full_hashes)
        if args.full_hashes:
            decode(lib,path,pixel_format=2,digest=True)
