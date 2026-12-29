# SPDX-License-Identifier: GPL-3.0-or-later
"""Smoke test Yaiv.Native against local JXL DNGs. No test images are bundled."""
from argparse import ArgumentParser
import ctypes as ct
from pathlib import Path
from time import monotonic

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

def decode(lib, path, preview=False, raw=True, orientation=True):
    start = monotonic()
    encoded = str(path.resolve(strict=True)).encode("utf-8")
    handle, info = ct.c_void_p(), Info()
    options = Options(ct.sizeof(Options),1,0,0,orientation,preview,None,-1,1,1)
    status = lib.yaiv_decode_file(encoded,ct.byref(options),ct.byref(handle))
    if status or not handle.value:
        raise ValueError(f"{path.name} preview={preview} failed with status {status}")
    try:
        assert lib.yaiv_image_get_info(handle,ct.byref(info)) == 0
        ptr = lib.yaiv_image_get_pixels(handle)
        assert ptr and info.width and info.height and info.format == 1
        assert info.stride >= 4*info.width and info.size >= info.height*info.stride
        print(path.name, "preview" if preview else "full", f"{info.width}x{info.height}",
              f"source {info.full_w}x{info.full_h}", f"flags {info.flags:#x}",
              f"{monotonic()-start:.2f}s",flush=True)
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
    args=parser.parse_args()
    lib=load(args.dll)
    for path in args.files:
        decode(lib,path,True)
        decode(lib,path)
