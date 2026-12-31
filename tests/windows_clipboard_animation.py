# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline GIF clipboard tests. Pass the DLL, optionally followed by looping
HDR APNG/AVIF paths. Never opens or modifies the system clipboard."""
import ctypes as c
import io
from pathlib import Path
import sys
import tempfile
import time
import random

from PIL import Image, ImageChops, ImageDraw, ImageSequence, features

kernel = c.WinDLL("kernel32", use_last_error=True)
for name, result in (("GlobalLock", c.c_void_p), ("GlobalUnlock", c.c_int),
                     ("GlobalSize", c.c_size_t), ("GlobalFree", c.c_void_p)):
    fn = getattr(kernel, name)
    fn.argtypes = [c.c_void_p]
    fn.restype = result


def encode(dll, source, turns, cancel=0, snapshot=None):
    fn = dll.yaiv_clipboard_gif
    fn.argtypes = [c.c_char_p, c.c_int, c.POINTER(c.c_int), c.c_void_p]
    fn.restype = c.c_void_p
    handle = fn(str(source.resolve()).encode(), turns, c.byref(c.c_int(cancel)), snapshot)
    if not handle:
        return None
    try:
        ptr = kernel.GlobalLock(handle)
        assert ptr
        try:
            return c.string_at(ptr, kernel.GlobalSize(handle))
        finally:
            kernel.GlobalUnlock(handle)
    finally:
        assert not kernel.GlobalFree(handle)


def fixtures(folder):
    frames = []
    for i in range(4):
        image = Image.new('RGBA', (112, 72))
        draw = ImageDraw.Draw(image)
        draw.rectangle((i * 22, 12, i * 22 + 20, 48), fill=['red', 'blue', 'green', 'orange'][i])
        frames.append(image)
    for ext in ['gif', 'apng', 'webp'] + (['avif'] if features.check('avif') else []):
        path = folder / ('动画.' + ext)
        frames[0].save(path, save_all=True, append_images=frames[1:], loop=2,
                       duration=[30, 60, 100, 80], disposal=2 if ext == 'gif' else 0, lossless=True)
    frames[0].save(folder / 'transparent.webp', lossless=True)
    frames[0].save(folder / 'transparent.png')
    Image.new('RGBA', (80, 50), (150, 34, 15, 255)).save(folder / 'opaque-alpha.webp', lossless=True)
    texture = Image.new('RGBA', (220, 180))
    texture.putdata([(x, y, (x + y) % 255, 0 if y < 10 else 255)
                     for y in range(180) for x in range(220)])
    texture.save(folder / 'gradient.apng', save_all=True, append_images=[texture.transpose(
        Image.Transpose.FLIP_TOP_BOTTOM)], loop=0, duration=[33, 33])
    return frames


def test(dll, folder):
    frames = fixtures(folder)
    for path in sorted(folder.glob('动画.*')):
        for turns in range(4):
            data = encode(dll, path, turns)
            assert data, (path, turns)
            output = Image.open(io.BytesIO(data))
            assert output.n_frames == 4
            # Pillow AVIF writes an indefinite sequence (no loop argument).
            loops = {'.gif': 2, '.avif': 0, '.webp': 1, '.apng': 1}
            assert output.info.get('loop') == loops[path.suffix], (path, output.info)
            delays = []
            for idx, frame in enumerate(ImageSequence.Iterator(output)):
                expected = frames[idx].rotate(-90 * turns, expand=True)
                assert frame.size == expected.size
                rgba = frame.convert('RGBA')
                assert rgba.getchannel('A').tobytes() == expected.getchannel('A').tobytes(), (path, idx)
                # AVIF is normally lossy. Check the dominant sample, not edge chroma.
                if path.suffix != '.avif':
                    assert rgba.convert('RGB').tobytes() == expected.convert('RGB').tobytes(), (path, idx)
                else:
                    actual = rgba.rotate(90 * turns, expand=True).getpixel((idx * 22 + 10, 30))
                    assert max(abs(x-y) for x, y in zip(actual, frames[idx].getpixel((idx*22+10,30)))) < 15
                delays.append(frame.info['duration'])
            assert delays == [30, 60, 100, 80], (path, delays)
        assert not encode(dll, path, 0, 1)
        print('PASS', path.suffix, 'rotations, frame order, transparency, timing, loops, cancellation')
    gif = Image.open(io.BytesIO(encode(dll, folder / 'gradient.apng', 0)))
    assert gif.info.get('loop') == 0
    assert [f.info['duration'] for f in ImageSequence.Iterator(gif)] == [30, 40]
    gif.seek(0)
    assert gif.convert('RGBA').getpixel((50, 2))[3] == 0
    assert gif.convert('RGBA').getpixel((50, 75))[3] == 255
    assert not encode(dll, folder / 'transparent.png', 0)
    print('PASS adaptive palette, transparent row, cumulative delay, still image rejection')
    # Cross many code-width changes and resets, including long runs
    # spanning scanlines, in a palette that must be preserved exactly.
    rng = random.Random(1770)
    large = []
    for _ in range(3):
        raw = bytearray()
        while len(raw) < 1201 * 785:
            raw.extend(bytes([rng.randrange(256)]) * rng.randrange(1, 36))
        large.append(Image.frombytes('L', (1201, 785), bytes(raw[:1201 * 785])).convert('RGB'))
    path = folder / 'runs.apng'
    large[0].save(path, save_all=True, append_images=large[1:], loop=0, duration=40)
    output = Image.open(io.BytesIO(encode(dll, path, 0)))
    assert output.n_frames == len(large)
    for index, frame in enumerate(ImageSequence.Iterator(output)):
        assert frame.convert('RGB').tobytes() == large[index].tobytes()
    print('PASS 256 colors, odd rows, LZW run chains, width changes and dictionary resets')

    # Each pair differs by one level and fits one histogram bin. Exercise
    # both halves of a long run (>65535), local palettes and partial frames
    # passed to asynchronous compression by the WebP rectangle decoder.
    art = []
    for offset in range(4):
        canvas = Image.new('RGB', (1024, 384), (0, 0, 0))
        draw = ImageDraw.Draw(canvas)
        for i in range(256):
            color = (i % 16 * 16, i // 16 * 16, offset * 32 if i else 0)
            x, y = i % 16 * 64, 128 + i // 16 * 16
            draw.rectangle((x, y, x + 63, y + 7), fill=color)
            draw.rectangle((x, y + 8, x + 63, y + 15), fill=(color[0] + 1, *color[1:]))
        art.append(canvas)
    path = folder / 'palette.webp'
    art[0].save(path, save_all=True, append_images=art[1:], lossless=True, loop=0, duration=40)
    output = Image.open(io.BytesIO(encode(dll, path, 0)))
    # 512 source colors force MapFlat. Its optimized encoder consumes the
    # indexed runs directly, but a quarter turn must expand them before
    # transposing. Both paths must use precisely the same quantized colors.
    rotated = Image.open(io.BytesIO(encode(dll, path, 1)))
    assert output.n_frames == rotated.n_frames == len(art)
    assert rotated.size == (384, 1024)
    assert rotated.info.get('loop') == output.info.get('loop') == 0
    for index, frame in enumerate(ImageSequence.Iterator(output)):
        diff = ImageChops.difference(frame.convert('RGB'), art[index])
        assert max(hi for _, hi in diff.getextrema()) <= 1, (index, diff.getextrema())
        rotated.seek(index)
        expected = frame.convert('RGBA').transpose(Image.Transpose.ROTATE_270)
        assert rotated.convert('RGBA').tobytes() == expected.tobytes(), index
        assert rotated.info['duration'] == frame.info['duration'] == 40
    print('PASS long color runs, weighted palette, parallel WebP frame composition and 90-degree rotation')


def test_replay(lib, source):
    from windows_hdr_animation import Player, P
    fn = lib.yaiv_anim_capture_copy
    fn.argtypes = [P, c.POINTER(P)]
    start = time.perf_counter()
    baseline = encode(lib, source, 0)
    cold = time.perf_counter() - start
    assert baseline
    before = Image.open(io.BytesIO(baseline))
    player = Player(lib, source)
    snapshot = P()
    try:
        info = player.info()
        assert (info.width, info.height) == before.size and info.count == before.n_frames
        for _ in range(info.count):
            player.advance()
        assert fn(player.handle, c.byref(snapshot)) == 0
    finally:
        player.close()
    try:
        start = time.perf_counter()
        result = encode(lib, source, 0, snapshot=snapshot)
        warm = time.perf_counter() - start
        assert baseline == result
        print(f'PASS {source.name} {before.size} {before.n_frames} frames, cold={cold:.3f}s '
              f'retained={warm:.3f}s, byte-identical after player close', flush=True)
    finally:
        lib.yaiv_image_release(snapshot)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(dir=Path(__file__).resolve().parents[1] / '.cache') as temp:
        test(c.CDLL(str(Path(sys.argv[1]).resolve())), Path(temp))
    if len(sys.argv) > 2:
        from windows_hdr_animation import bind
        for arg in sys.argv[2:]:
            test_replay(bind(Path(sys.argv[1])), Path(arg))
