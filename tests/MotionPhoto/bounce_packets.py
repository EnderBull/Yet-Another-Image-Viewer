# SPDX-License-Identifier: GPL-3.0-or-later
"""Run with python bounce_packets.py Yaiv.Native.dll one.bounce.mp4 [more ...].
Compare every decoded pixel across two consecutive compressed cycles, including
the transition from the end of one GOP to the next keyframe. Requires OpenCV.
"""
import ctypes as c
import hashlib
from pathlib import Path
import sys
import tempfile
import uuid

import cv2

configure = c.CFUNCTYPE(c.c_int, *([c.c_uint] * 4))
attribute = c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_uint)
packet = c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_uint, c.c_longlong, c.c_longlong,
                     c.c_longlong, c.c_uint)
read = c.CDLL(str(Path(sys.argv[1]).resolve())).yaiv_live_packets
read.argtypes = (c.c_wchar_p, configure, attribute, packet)
read.restype = c.c_int32


def decode(path):
    cap = cv2.VideoCapture(str(path))
    rotation = int(cap.get(cv2.CAP_PROP_ORIENTATION_META))
    cap.set(cv2.CAP_PROP_ORIENTATION_AUTO, 0)
    images, times = [], []
    while True:
        ok, frame = cap.read()
        if not ok:
            break
        times.append(cap.get(cv2.CAP_PROP_POS_MSEC))
        images.append(hashlib.sha256(frame).digest())
    cap.release()
    assert images
    return images, times, rotation


def verify(movie, raw):
    pts, lengths, keys, attributes = [], [], [], {}
    with raw.open('wb') as f:
        def metadata(guid, value):
            attributes[str(uuid.UUID(bytes_le=c.string_at(guid, 16)))] = value
            return 1

        def emit(data, size, time, dts, duration, key):
            if time != dts or duration <= 0:
                return 0
            pts.append(time)
            lengths.append(duration)
            keys.append(key)
            f.write(c.string_at(data, size))
            return 1

        for _ in range(2):
            hr = read(str(movie), configure(lambda w, h, n, d: int(min(w, h, n, d) > 0)),
                      attribute(metadata), packet(emit))
            assert hr == 0, hex(hr & 0xffffffff)
    ref, times, rotation = decode(movie)
    n = len(ref)
    assert len(pts) == n * 2 and keys[0] and keys[n]
    assert pts[:n] == pts[n:] and pts[0] == 0
    assert all(a < b for a, b in zip(pts[:n], pts[1:n]))
    assert max(abs(t / 10000 - ms) for t, ms in zip(pts, times)) < .2
    assert abs(lengths[n - 1] - pts[1]) < 2000
    assert rotation % 360 == attributes.get('c380465d-2271-428c-9b83-ecea3b4a85c1', 0) % 360
    assert decode(raw)[0] == ref * 2
    print(f'PASS {movie.name} {n} x 2, seam {lengths[n - 1] / 10000:.3f} ms', flush=True)


with tempfile.TemporaryDirectory() as tmp:
    for name in sys.argv[2:]:
        verify(Path(name).resolve(), Path(tmp) / 'two-cycles.h264')
