# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare two Windows builds on supplied looping HDR APNG/AVIF samples.

python tests/windows_hdr_animation.py reference.dll candidate.dll clip.apng clip.avif
Add --replay before the DLLs on a high-memory machine with short, infinite 4K loops
to force decode pressure, compare two complete cycles and check pause reclamation.
Append --planes to --replay to require compact caching for the supplied PQ 4:2:0 AVIFs.
Each clip must have at least three frames. No settings, display or files are changed.
"""
import ctypes as c
from contextlib import contextmanager
from pathlib import Path
import sys
import time


class AnimationInfo(c.Structure):
    _fields_ = [(s, c.c_uint32) for s in ("size", "width", "height", "count", "plays", "flags")] + [
        ("duration", c.c_uint64), ("cached", c.c_uint64)]


class State(c.Structure):
    _fields_ = [(s, c.c_uint32) for s in ("size", "index", "playing", "finished", "loops", "delay")] + [
        ("elapsed", c.c_double)]


class ImageInfo(c.Structure):
    _fields_ = [(s, c.c_uint32) for s in ("width", "height", "stride", "format", "source_width",
                                        "source_height", "count", "flags", "orientation")] + [
        ("peak", c.c_float), ("bytes", c.c_uint64)]


P, I = c.c_void_p, c.c_int32
memcmp = c.CDLL("msvcrt").memcmp
memcmp.argtypes = (P, P, c.c_size_t)
memcmp.restype = I


def bind(path):
    api = c.CDLL(str(path.resolve()))
    for name, args in {
        "anim_open_buffered": (c.c_char_p, c.POINTER(I), c.POINTER(P)),
        "anim_get_info": (P, c.POINTER(AnimationInfo)), "anim_get_state": (P, c.POINTER(State)),
        "anim_tick": (P, c.c_double, c.POINTER(I)), "anim_render_frame": (P, c.POINTER(P)),
        "anim_set_playing": (P, I), "anim_step": (P, I), "anim_seek": (P, I),
        "anim_has_pending_frame": (P,), "anim_cancel_background": (P,), "anim_destroy": (P,),
        "image_get_info": (P, c.POINTER(ImageInfo)), "image_get_pixels": (P,), "image_release": (P,)
    }.items():
        getattr(api, "yaiv_" + name).argtypes = args
    api.yaiv_image_get_pixels.restype = P
    api.yaiv_image_release.restype = api.yaiv_anim_destroy.restype = None
    return api


class Player:
    def __init__(self, api, path):
        self.api = api
        self.handle = P()
        self.peak = 0
        status = api.yaiv_anim_open_buffered(str(path.resolve()).encode(), None, c.byref(self.handle))
        assert status == 0 and self.handle, (path, status)

    def info(self):
        info = AnimationInfo(c.sizeof(AnimationInfo))
        assert self.api.yaiv_anim_get_info(self.handle, c.byref(info)) == 0
        self.peak = max(self.peak, info.cached)
        return info

    def state(self):
        state = State(c.sizeof(State))
        assert self.api.yaiv_anim_get_state(self.handle, c.byref(state)) == 0
        return state

    def advance(self, seeking=False, elapsed=250):
        deadline = time.monotonic() + 10
        changed = I()
        while not seeking or self.api.yaiv_anim_has_pending_frame(self.handle):
            assert time.monotonic() < deadline, "frame timed out"
            assert self.api.yaiv_anim_tick(self.handle, 0 if seeking else elapsed, c.byref(changed)) == 0
            if changed.value:
                break
            time.sleep(0.001)

    @contextmanager
    def image(self):
        handle = P()
        assert self.api.yaiv_anim_render_frame(self.handle, c.byref(handle)) == 0
        try:
            info = ImageInfo()
            assert self.api.yaiv_image_get_info(handle, c.byref(info)) == 0
            pixels = self.api.yaiv_image_get_pixels(handle)
            assert pixels and info.format == 2 and info.flags & 2 and info.bytes == info.stride * info.height
            yield info, pixels
        finally:
            self.api.yaiv_image_release(handle)

    def close(self):
        if self.handle:
            assert self.api.yaiv_anim_cancel_background(self.handle) == 1
            self.api.yaiv_anim_destroy(self.handle)
            self.handle = P()


def compare(old, new, path, replay=False, planes=False):
    players = []
    try:
        for api in (old, new):
            players.append(Player(api, path))
        a, b = players
        info = a.info()
        assert bytes(info)[:AnimationInfo.cached.offset] == bytes(b.info())[:AnimationInfo.cached.offset]
        assert info.count >= 3 and info.plays != 1
        assert not replay or info.plays == 0
        cached_pixels = {}
        # Opaque 4:2:0 AVIF stores the original 16-bit planes and regenerates
        # the display pixels. Only the rolling window needs full RGBA16F.
        avif = path.suffix.lower() == ".avif"
        compact = avif and planes
        plane_bytes = 2 * (info.width * info.height + 2 * ((info.width + 1) // 2) * ((info.height + 1) // 2))

        def check_frame(expected):
            x, y = a.state(), b.state()
            assert x.index == y.index == expected and x.delay == y.delay and x.loops == y.loops
            assert x.playing == y.playing and x.finished == y.finished
            with a.image() as (i, left), b.image() as (j, right):
                assert bytes(i) == bytes(j), (path, expected, "frame metadata")
                assert memcmp(left, right, i.bytes) == 0, (path, expected, "pixels")
                if replay and y.playing and y.loops <= 2:
                    cached_pixels.setdefault(expected, set()).add(right)
            rolling = max(640 << 20, 2 * i.bytes)
            limit = (8 << 30 if replay else rolling)
            if compact or (avif and not replay):
                limit = min(8 << 30, rolling + info.count * plane_bytes)
            assert b.info().cached <= limit

        # A renderer may retain an old frame even after eviction and stream destruction.
        with a.image() as (original, first), b.image() as (_, held):
            check_frame(0)
            if replay:
                # Drive the candidate faster than real time to starve the queue.
                # Reset both playheads before comparing consecutive presentations.
                cached_pixels.clear()
                for step in range(1, info.count):
                    b.advance(elapsed=33)
                    assert b.state().index == step
                    if b.info().cached > 640 << 20:
                        break
                assert b.peak > 640 << 20, "short replay cache unavailable or insufficient memory"
                for p in players:
                    assert p.api.yaiv_anim_seek(p.handle, 0) == 0
                    p.advance(seeking=True)
                check_frame(0)
            for step in range(1, (2 * info.count if replay else info.count) + min(4, info.count)):
                for p in players:
                    p.advance()
                check_frame(step % info.count)
            for p in players:
                assert p.api.yaiv_anim_set_playing(p.handle, 0) == 0
            if replay:
                assert len(cached_pixels) == info.count
                if compact or (avif and any(len(v) > 1 for v in cached_pixels.values())):
                    assert info.count * plane_bytes <= b.peak <= info.count * plane_bytes + 6 * original.bytes
                else:
                    assert all(len(v) == 1 for v in cached_pixels.values()), (path, "replay storage")
                cached_pixels.clear()
                deadline = time.monotonic() + 3
                while b.info().cached > 640 << 20:
                    assert time.monotonic() < deadline, "pause did not release replay cache"
                    time.sleep(0.01)
            for p in players:
                for dest in (info.count - 1, 0, info.count // 2):
                    assert p.api.yaiv_anim_seek(p.handle, dest) == 0
                p.advance(seeking=True)
            check_frame(info.count // 2)
            for delta in (-1, 1):
                for p in players:
                    assert p.api.yaiv_anim_step(p.handle, delta) == 0
                    p.advance(seeking=True)
                    assert not p.state().playing
                check_frame(info.count // 2 + min(0, delta))
            for p in players:
                assert p.api.yaiv_anim_set_playing(p.handle, 1) == 0
                p.advance()
            check_frame((info.count // 2 + 1) % info.count)
            b.close()
            assert memcmp(first, held, original.bytes) == 0, "retained frame overwritten"
        print(f"PASS {path.name} {info.count} frames + loop, seek/step, resume, retained image, "
              f"peak cache {b.peak / 2**20:.1f} MiB", flush=True)
    finally:
        for p in players:
            p.close()


if __name__ == "__main__":
    args = sys.argv[1:]
    replay = args[:1] == ["--replay"]
    if replay:
        args = args[1:]
    planes = replay and args[:1] == ["--planes"]
    if planes:
        args = args[1:]
    if len(args) < 3 or not __debug__:
        sys.exit(__doc__)
    reference, candidate = map(bind, map(Path, args[:2]))
    assert reference._handle != candidate._handle, "supply distinct reference and candidate DLLs"
    for sample in args[2:]:
        compare(reference, candidate, Path(sample), replay, planes)
