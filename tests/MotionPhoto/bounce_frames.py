# SPDX-License-Identifier: GPL-3.0-or-later
"""Windows integration check. Run with python bounce_frames.py path/to/Yaiv.Native.dll [clips ...].
Requires opencv-python and numpy. Clips must be short, standalone, unmodified video tracks.
"""
import ctypes as c
import sys
import tempfile
from pathlib import Path

import cv2
import numpy as np

render = c.CDLL(str(Path(sys.argv[1]).resolve())).yaiv_live_bounce
callback = c.CFUNCTYPE(c.c_int, c.c_int)
render.argtypes = [c.c_wchar_p, c.c_wchar_p, callback]
render.restype = c.c_int32


def frames(path):
    cap = cv2.VideoCapture(str(path))
    pictures, times = [], []
    while True:
        ok, frame = cap.read()
        if not ok:
            break
        pictures.append(cv2.resize(cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY),
                                   (80, 60), interpolation=cv2.INTER_AREA))
        times.append(cap.get(cv2.CAP_PROP_POS_MSEC))
    cap.release()
    assert len(times) >= 2, path.name
    return np.array(pictures, dtype=np.float32), np.array(times), frame_shape(path)


def frame_shape(path):
    cap = cv2.VideoCapture(str(path))
    shape = cap.get(cv2.CAP_PROP_FRAME_WIDTH), cap.get(cv2.CAP_PROP_FRAME_HEIGHT)
    cap.release()
    return shape


def verify(path, out, numbered):
    hr = render(str(path), str(out), callback(lambda _: 1))
    assert hr == 0, hex(hr & 0xffffffff)
    source, t, shape = frames(path)
    result, pts, displayed = frames(out)
    n = len(t)
    assert len(result) == 2 * n - 2, (n, len(result))
    assert abs(shape[0] / shape[1] - displayed[0] / displayed[1]) < .005, (shape, displayed)
    expected = np.r_[t - t[0], 2 * t[-1] - t[-2:0:-1] - t[0]]
    drift = np.max(abs(pts - pts[0] - expected))
    assert drift < 1 and np.all(np.diff(pts) > 0), drift
    forward = result[1:n - 1]
    reverse = result[n:][::-1]
    error = np.max(abs(forward - reverse).mean((1, 2)))
    assert error < 3, error
    # Full-range samples decoded as limited range produce a systematic
    # brightness shift on both legs, invisible to mirror comparisons.
    brightness_error = np.abs(source - result[:n]).mean()
    assert brightness_error < 3, brightness_error
    if numbered:
        order = [abs(source - image).mean((1, 2)).argmin() for image in result]
        assert order == list(range(n)) + list(range(n - 2, 0, -1)), order
    print(f'PASS {n} -> {len(result)} frames, {displayed}, max drift {drift:.3f} ms, mirror MAE {error:.2f}')


with tempfile.TemporaryDirectory() as tmp:
    folder = Path(tmp)
    sample = folder / 'numbers.mp4'
    writer = cv2.VideoWriter(str(sample), cv2.VideoWriter_fourcc(*'mp4v'), 29.97, (320, 240))
    for i in range(90):
        image = np.zeros((240, 320, 3), np.uint8)
        for bit in range(7):
            if i & (1 << bit):
                image[:, bit * 40:(bit + 1) * 40] = 240
        writer.write(image)
    writer.release()
    verify(sample, folder / 'coded.mp4', True)
    assert render(str(sample), str(folder / 'cancel.mp4'), callback(lambda p: int(p < 50))) == -2147467260
    for index, movie in enumerate(sys.argv[2:]):
        verify(Path(movie).resolve(), folder / f'{index}.mp4', False)
