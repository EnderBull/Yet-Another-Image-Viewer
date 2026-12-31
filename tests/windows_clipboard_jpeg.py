# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline JPEG strip regression. Pass the Release DLL then the previous
whole-image DLL. Requires Pillow and at least four logical CPUs.
Never opens or modifies the system clipboard.
"""
import ctypes as c
import io
from pathlib import Path
import random
import re
import sys
import time

from PIL import Image, ImageDraw

from windows_clipboard_animation import kernel
from windows_extended_formats import bind, decode, ROOT


def library(path):
    dll = bind(Path(path))
    dll.yaiv_clipboard_rotate.argtypes = [c.c_void_p, c.c_int]
    dll.yaiv_clipboard_rotate.restype = c.c_void_p
    dll.yaiv_clipboard_jpeg.argtypes = [c.c_void_p]
    dll.yaiv_clipboard_jpeg.restype = c.c_void_p
    return dll


def encode(dll, path, turns):
    status, image, info = decode(dll, path, 0, 0, preview=False, flags=1)
    assert status == 0 and image, (path, status)
    rotated = None
    try:
        assert info.format == 1
        if turns:
            rotated = dll.yaiv_clipboard_rotate(image, turns)
            assert rotated
        start = time.perf_counter()
        handle = dll.yaiv_clipboard_jpeg(rotated or image)
        ms = (time.perf_counter() - start) * 1000
    finally:
        if rotated:
            dll.yaiv_image_release(rotated)
        dll.yaiv_image_release(image)
    assert handle
    try:
        ptr = kernel.GlobalLock(handle)
        assert ptr
        try:
            return c.string_at(ptr, kernel.GlobalSize(handle)), ms
        finally:
            kernel.GlobalUnlock(handle)
    finally:
        assert not kernel.GlobalFree(handle)


def restarts(data, width, height, striped):
    # A baseline 4:4:4 MCU spans 8 x 8 pixels. Match DRI to the number
    # and order of the actual restart markers, including the final short band.
    assert data.startswith(b'\xff\xd8')
    offset, interval = 2, 0
    while True:
        assert data[offset] == 255
        marker = data[offset + 1]
        length = int.from_bytes(data[offset + 2:offset + 4], 'big')
        assert 2 <= length <= len(data) - offset - 2
        if marker == 0xdd:
            assert length == 4 and not interval
            interval = int.from_bytes(data[offset + 4:offset + 6], 'big')
        offset += 2 + length
        if marker == 0xda:
            break
    markers = re.findall(rb'\xff([\xd0-\xd9])', data[offset:])
    assert markers.pop() == b'\xd9'
    if not striped:
        assert not interval and not markers
        return 0
    columns = (width + 7) // 8
    assert interval and interval % columns == 0
    count = (columns * ((height + 7) // 8) - 1) // interval
    assert count and markers == [bytes([0xd0 + i % 8]) for i in range(count)]
    return count


def fixture(folder, width, height):
    path = folder / f'strip-v1-{width}x{height}.png'
    if not path.exists():
        if width * height < 2_000_000:
            data = random.Random(132).randbytes(width * height * 3)
            image = Image.frombytes('RGB', (width, height), data)
        else:
            image = Image.new('RGB', (width, height))
            draw = ImageDraw.Draw(image)
            for y in range(height):
                draw.line((0, y, width - 1, y), (y % 256, (y // 8) % 256, (y // 3) % 256))
            draw.line((0, 0, width - 1, height - 1), 'white', width=7)
        image.save(path, compress_level=1)
    return path


def check(new, old, folder, width, height, striped, turns=0):
    path = fixture(folder, width, height)
    if turns % 2:
        width, height = height, width
    baseline, old_ms = encode(old, path, turns)
    result, new_ms = encode(new, path, turns)
    restarts(baseline, width, height, False)
    count = restarts(result, width, height, striped)
    if width * height > 70_000_000:
        assert count >= 17, count  # RST7 -> RST0 twice
    with Image.open(io.BytesIO(baseline)) as a, Image.open(io.BytesIO(result)) as b:
        assert a.size == b.size == (width, height)
        assert a.mode == b.mode == 'RGB'
        assert a.quantization == b.quantization
        assert all(max(table) == 1 for table in b.quantization.values())
        assert all(h == v == 1 for _, h, v, _ in b.layer)
        for y in range(0, height, 128):
            box = (0, y, width, min(y + 128, height))
            assert a.crop(box).tobytes() == b.crop(box).tobytes(), (path, turns, box)
    print(f'PASS {width}x{height} turns={turns} RST={count} RGB identical, '
          f'encode {old_ms:.1f} -> {new_ms:.1f} ms', flush=True)


if __name__ == '__main__':
    candidate, reference = map(library, sys.argv[1:3])
    folder = ROOT / '.cache' / 'copybatch' / 'jtest'
    folder.mkdir(parents=True, exist_ok=True)
    for w, h in [(1, 1), (999, 1001), (40001, 25)]:
        check(candidate, reference, folder, w, h, False)
    for w, h in [(1000, 1000), (32768, 32), (4000, 3000), (9741, 7345)]:
        check(candidate, reference, folder, w, h, True)
    for turns in range(4):
        check(candidate, reference, folder, 1237, 905, True, turns)
