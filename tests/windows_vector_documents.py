# SPDX-License-Identifier: GPL-3.0-or-later
"""Phase 24 self-contained Windows document fixtures and native regression checks."""
import ctypes as c
from pathlib import Path
import struct
import sys
import tempfile
import threading
import time
import zlib
from windows_extended_formats import Options, Info, ROOT, bind


def pdf(warning=False, transparent=False):
    objects = [b"<</Type/Catalog/Pages 2 0 R>>", b"<</Type/Pages/Kids[3 0 R 5 0 R]/Count 2>>"]
    for w, h, color in [(300, 150, "1 0 0"), (120, 240, "0 0 1")]:
        objects.append(f"<</Type/Page/Parent 2 0 R/MediaBox[0 0 {w} {h}]/Resources<<>>/Contents {len(objects)+2} 0 R>>".encode())
        page = f"{color} rg 0 0 {w} {h} re f 0 1 0 rg 0 0 {w//4} {h} re f".encode()
        if transparent:
            page = b"1 0 0 rg 0 0 24 24 re f"
        if warning:
            page += b"\nBT [(Illustrator sa)3(ved without PDF C)6(ontent)] TJ ET"
        data = zlib.compress(page)
        objects.append(b"<</Filter/FlateDecode/Length %d>>\nstream\n" % len(data) + data + b"\nendstream")
    out = b"%PDF-1.5\n"
    xref = b"xref\n0 %d\n0000000000 65535 f \n" % (len(objects) + 1)
    for n, obj in enumerate(objects, 1):
        xref += b"%010d 00000 n \n" % len(out)
        out += b"%d 0 obj\n" % n + obj + b"\nendobj\n"
    return out + xref + b"trailer\n<</Root 1 0 R/Size %d>>\nstartxref\n%d\n%%%%EOF\n" % (len(objects)+1, len(out))


def meta(enhanced):
    g = c.windll.gdi32
    ptr = c.c_void_p
    create, close, bits, release = ((g.CreateEnhMetaFileW, g.CloseEnhMetaFile, g.GetEnhMetaFileBits, g.DeleteEnhMetaFile)
                                    if enhanced else (g.CreateMetaFileW, g.CloseMetaFile, g.GetMetaFileBitsEx, g.DeleteMetaFile))
    create.restype = close.restype = g.CreateSolidBrush.restype = g.SelectObject.restype = ptr
    h = ptr(create(None, None, None, None) if enhanced else create(None))
    assert h
    g.SetMapMode(h, 8)
    g.SetWindowExtEx(h, 200, 100, None)
    g.SetViewportExtEx(h, 200, 100, None)
    brush = ptr(g.CreateSolidBrush(255))
    old = ptr(g.SelectObject(h, brush))
    assert g.Rectangle(h, 0, 0, 200, 100)
    g.SelectObject(h, old)
    g.DeleteObject(brush)
    handle = ptr(close(h))
    buf = c.create_string_buffer(bits(handle, 0, None))
    assert bits(handle, len(buf), buf)
    release(handle)
    if enhanced:
        return buf.raw
    header = struct.pack("<IHhhhhHI", 0x9ac6cdd7, 0, 0, 0, 200, 100, 96, 0)
    checksum = 0
    for x in struct.unpack("<10H", header):
        checksum ^= x
    return header + struct.pack("<H", checksum) + buf.raw


def samples():
    header = b"%!PS-Adobe-3.0 EPSF-3.0\n%%Creator: Adobe Illustrator\n%%BoundingBox: 10 20 310 170\n%%EndComments\n"
    return {"two.pdf": pdf(), "two.ai": pdf(),
            "legacy.ai": header + b"0 1 1 0 k 10 20 m 310 20 L 310 170 L 10 170 L f\n%%EOF\n",
            "shape.eps": header + b"1 0 0 setrgbcolor 10 20 300 150 rectfill showpage\n%%EOF\n",
            "shape.emf": meta(True), "shape.wmf": meta(False)}


def run(lib, folder):
    def check(path, index=-1, region=None, expect=0, thumb=False, cancel=None):
        h = c.c_void_p()
        opt = Options(size=c.sizeof(Options), format=1, orient=1, sub=index)
        if region:
            opt.scale = 3
            opt.region[:] = region
        if cancel is not None:
            opt.cancel = c.addressof(cancel)
        name = str(path.resolve()).encode()
        if thumb:
            status = lib.yaiv_decode_thumbnail(name, 96, 0, None, c.byref(h))
        else:
            status = lib.yaiv_decode_file(name, c.byref(opt), c.byref(h))
        try:
            assert status == expect, (path.name, status, expect)
            if status:
                return
            info = Info()
            assert lib.yaiv_image_get_info(h, c.byref(info)) == 0
            if not thumb:
                assert info.flags & 32
            center = lib.yaiv_image_get_pixels(h) + info.stride * (info.height // 2) + info.width // 2 * 4
            pixel = tuple(c.string_at(center, 4))
            target = (0, 255, 0, 255) if region else (255, 0, 0, 255) if index == 1 else (0, 0, 255, 255)
            tolerance = 48 if path.name == "legacy.ai" else 6  # CMYK red converted via the stock ICC profile
            assert all(abs(x-y)<tolerance for x, y in zip(pixel, target)), (path.name, pixel, target, thumb)
            return info
        finally:
            if h:
                lib.yaiv_image_release(h)

    for name, data in samples().items():
        path = folder / name
        path.write_bytes(data)
        info = check(path)
        print(name, info.width, info.height, info.frames)
        thumb = check(path, thumb=True)
        assert max(thumb.width, thumb.height) <= 96
        if name.startswith("two."):
            assert info.frames == 2 and (info.width, info.height) == (400, 200)
            second = check(path, 1)
            assert (second.width, second.height) == (160, 320)
            crop = check(path, 1, (4, 30, 20, 20))
            assert (crop.width, crop.height) == (60, 60)
            check(path, 2, expect=3)
        path.write_bytes(b"broken")
        check(path, expect=3)
    path = folder / "warning.ai"
    path.write_bytes(pdf(True))
    check(path, expect=3)
    # Tiny grayscale JPEGs, a black square on white paper and a blank sheet.
    square = b"/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAgGBgcGBQgHBwcJCQgKDBQNDAsLDBkSEw8UHRofHh0aHBwgJC4nICIsIxwcKDcpLDAxNDQ0Hyc5PTgyPC4zNDL/wAALCAAYABgBAREA/8QAFgABAQEAAAAAAAAAAAAAAAAAAAgH/8QAFBABAAAAAAAAAAAAAAAAAAAAAP/aAAgBAQAAPwDfwEAL/Af/2Q=="
    white = b"/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAgGBgcGBQgHBwcJCQgKDBQNDAsLDBkSEw8UHRofHh0aHBwgJC4nICIsIxwcKDcpLDAxNDQ0Hyc5PTgyPC4zNDL/wAALCAAYABgBAREA/8QAFQABAQAAAAAAAAAAAAAAAAAAAAf/xAAUEAEAAAAAAAAAAAAAAAAAAAAA/9oACAEBAAA/AL+AAD//2Q=="
    xmp = b"<xmpGImg:image>%s</xmpGImg:image>"
    path.write_bytes(pdf(True) + xmp % white)
    check(path, expect=3)
    path.write_bytes(pdf(True) + xmp % (square[:48] + b"&#xA;" + square[48:]))
    from windows_extended_formats import decode
    status, image, info = decode(lib, path, 0, 0)
    assert status == 0 and info.flags & 1024 and not info.flags & 32 and info.width == 24
    lib.yaiv_image_release(image)
    path.write_bytes(pdf() + xmp % square)
    assert check(path).frames == 2  # Actual PDF content takes precedence.
    path.write_bytes(pdf(transparent=True))
    status, image, info = decode(lib, path, 0, 0)
    assert status == 0
    try:
        rgba = c.string_at(lib.yaiv_image_get_pixels(image), info.bytes)
        assert rgba[3] == 0 and 255 in rgba[3::4], ("AI transparency", rgba[:4])
    finally:
        lib.yaiv_image_release(image)
    path = folder / "loop.eps"
    path.write_bytes(b"%!PS-Adobe-3.0 EPSF-3.0\n%%BoundingBox: 0 0 100 100\n{} loop\n")
    flag = c.c_int32(0)
    start = time.monotonic()
    threading.Timer(0.15, lambda: setattr(flag, "value", 1)).start()
    check(path, expect=5, cancel=flag)
    assert time.monotonic() - start < 2
    print("Vector documents, pages, zoom regions, thumbnails, invalid files and cancellation passed")


if __name__ == "__main__":
    native = Path(sys.argv[1]) if len(sys.argv)>1 else ROOT / ".cache/windows-build/Release/bin/Yaiv.Native.dll"
    with tempfile.TemporaryDirectory(dir=ROOT / ".cache") as tmp:
        run(bind(native), Path(tmp))
