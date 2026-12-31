# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline RAW copy regression. Pass a Windows Release DLL and one or more
full-resolution camera RAW samples (1 to 128 MP) with memory for both paths.
This test never opens the system clipboard or writes out the photos.
"""
from contextlib import ExitStack
import ctypes as c
from pathlib import Path
import struct
import sys
import time

from windows_clipboard_animation import kernel
from windows_extended_formats import bind, Info, Options


def library(path):
    dll = bind(path)
    for name in ('yaiv_clipboard_pixels', 'yaiv_clipboard_jpeg', 'yaiv_clipboard_raw'):
        fn = getattr(dll, name)
        fn.argtypes = [c.c_void_p]
        fn.restype = c.c_void_p
    dll.yaiv_clipboard_raw.argtypes = [c.c_void_p, c.POINTER(c.c_void_p)]
    return dll


def rejected(dll, image):
    # Even an ineligible source must clear the caller's out parameter.
    dib = c.c_void_p(1)
    jpeg = dll.yaiv_clipboard_raw(image, c.byref(dib))
    try:
        assert not jpeg and not dib.value, 'partial result on fallback'
    finally:
        if jpeg:
            kernel.GlobalFree(jpeg)
        if dib.value and dib.value != 1:
            kernel.GlobalFree(dib)


def lock(stack, handle):
    ptr = kernel.GlobalLock(handle)
    assert ptr
    stack.callback(kernel.GlobalUnlock, handle)
    return ptr, kernel.GlobalSize(handle)


def check(dll, path):
    # Request the full FP16 viewer frame. The ordinary clipboard conversion
    # then reconstructs the exact SDR pixels including RAW rounding bits.
    options = Options(size=c.sizeof(Options), format=2, orient=1, preview=0, sub=-1)
    image = c.c_void_p()
    with ExitStack() as stack:
        status = dll.yaiv_decode_file(str(path.resolve()).encode(), c.byref(options), c.byref(image))
        assert status == 0 and image, (path, status)
        stack.callback(dll.yaiv_image_release, image)
        info = Info()
        assert dll.yaiv_image_get_info(image, c.byref(info)) == 0
        assert info.format == 2 and not info.flags & (8 | 16), (path, info.format, info.flags)
        w, h = info.width, info.height
        assert not dll.yaiv_clipboard_raw(image, None)
        dib = c.c_void_p()
        start = time.perf_counter()
        jpeg = dll.yaiv_clipboard_raw(image, c.byref(dib))
        elapsed = (time.perf_counter() - start) * 1000
        if jpeg:
            stack.callback(kernel.GlobalFree, jpeg)
        if dib:
            stack.callback(kernel.GlobalFree, dib)
        assert jpeg and dib, (path, 'RAW fast path unavailable', w, h)

        pixels = dll.yaiv_clipboard_pixels(image)
        assert pixels
        stack.callback(dll.yaiv_image_release, pixels)
        rejected(dll, pixels)  # Plain BGRA must still use the regular encoder.
        reference = dll.yaiv_clipboard_jpeg(pixels)
        assert reference
        stack.callback(kernel.GlobalFree, reference)
        actual, size = lock(stack, jpeg)
        expected, reference_size = lock(stack, reference)
        assert size == reference_size and c.string_at(actual, 2) == b'\xff\xd8'
        # Bound Python's scratch space even for a 100 MP photo.
        for i in range(0, size, 1 << 20):
            n = min(1 << 20, size - i)
            assert c.string_at(actual + i, n) == c.string_at(expected + i, n), (path, 'JPEG', i)

        ptr, size = lock(stack, dib)
        row = 4 * w
        assert size >= 40 + row * h
        header = struct.unpack('<IiiHHIIiiII', c.string_at(ptr, 40))
        assert header == (40, w, h, 1, 32, 0, row * h, 0, 0, 0, 0), header
        bgra = Info()
        assert dll.yaiv_image_get_info(pixels, c.byref(bgra)) == 0
        assert (bgra.width, bgra.height, bgra.format) == (w, h, 1) and bgra.stride >= row
        src = dll.yaiv_image_get_pixels(pixels)
        assert src
        for y in range(h):
            bottom_up = ptr + 40 + (h - 1 - y) * row
            assert c.string_at(bottom_up, row) == c.string_at(src + y * bgra.stride, row), (path, 'DIB', y)
    print(f'PASS {path.name} {w}x{h} JPEG bytes and DIB rows identical, '
          f'fallback OK, RAW copy {elapsed:.1f} ms', flush=True)


if __name__ == '__main__':
    if len(sys.argv) < 3:
        sys.exit('Usage: windows_clipboard_raw.py Yaiv.Native.dll camera.raw [...]')
    lib = library(Path(sys.argv[1]))
    rejected(lib, None)
    for sample in sys.argv[2:]:
        check(lib, Path(sample))
