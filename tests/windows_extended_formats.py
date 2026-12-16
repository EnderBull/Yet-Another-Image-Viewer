# SPDX-License-Identifier: GPL-3.0-or-later
"""Run with 64-bit Python after the Windows Release build. No external images needed."""
import gzip
import re
import struct
import tempfile
import ctypes as c
from pathlib import Path
import sys


class Options(c.Structure):
    _fields_ = [(n, c.c_uint32) for n in ('size', 'format', 'mw', 'mh', 'orient', 'preview')] + [
        ('cancel', c.c_void_p), ('sub', c.c_int32), ('flags', c.c_uint32),
        ('scale', c.c_float), ('region', c.c_float * 4), ('reserved', c.c_int32)]


class Info(c.Structure):
    _fields_ = [(n, c.c_uint32) for n in ('width', 'height', 'stride', 'format', 'ow', 'oh', 'frames', 'flags', 'orient')] + [
        ('peak', c.c_float), ('bytes', c.c_uint64)]


def bind(path):
    dll = c.CDLL(str(path.resolve()))
    dll.yaiv_decode_file.argtypes = [c.c_char_p, c.POINTER(Options), c.POINTER(c.c_void_p)]
    dll.yaiv_image_get_info.argtypes = [c.c_void_p, c.POINTER(Info)]
    dll.yaiv_image_release.argtypes = [c.c_void_p]
    dll.yaiv_image_get_pixels.argtypes = [c.c_void_p]
    dll.yaiv_image_get_pixels.restype = c.c_void_p
    return dll


def decode(dll, path, width, height, preview=True, flags=0):
    options = Options(size=c.sizeof(Options), format=1, mw=width, mh=height, orient=1,
                      preview=int(preview), sub=-1, flags=flags)
    image = c.c_void_p()
    status = dll.yaiv_decode_file(str(path.resolve()).encode(), c.byref(options), c.byref(image))
    info = Info()
    if status == 0:
        assert dll.yaiv_image_get_info(image, c.byref(info)) == 0
    return status, image, info

ROOT = Path(__file__).resolve().parents[1]


def check_registry(dll):
    dll.yaiv_supported_extensions.restype = c.c_char_p
    formats = set(dll.yaiv_supported_extensions().decode().split(";"))
    expected = set("nrw fff gpr crw srf sr2 mrw x3f dcr kdc erf tga targa dds "
                   "fits.gz fit.gz fts.gz svgz jif jfi pbm pgm ppm pnm qoi cur pcx".split())
    assert expected <= formats and "gz" not in formats
    installer = (ROOT / "installer/yaiv.iss").read_text(encoding="utf-8-sig")
    table = installer.split("#dim Formats[", 1)[1].split("#define FormatName", 1)[0]
    groups = re.findall(r'"([^"|]+)\|(\.[^"]+)"', table)
    assert len(groups) == int(table.split("]", 1)[0])
    suffixes = []
    for label, entries in groups:
        icon = ROOT / "installer/format-icons" / (label.replace(" ", "") + ".ico")
        data = icon.read_bytes()
        reserved, kind, n = struct.unpack_from("<HHH", data)
        assert (reserved, kind) == (0, 1) and n >= 1, icon
        for i in range(n):
            size, offset = struct.unpack_from("<II", data, 14 + i * 16)
            assert size and offset >= 6 + 16 * n and size + offset <= len(data), icon
        suffixes.extend(s.lstrip(".") for s in entries.split())
    assert len(suffixes) == len(set(suffixes))
    assert set(suffixes) == {s for s in formats if "." not in s}
    print(len(formats), "suffixes,", len(suffixes), "associations,", len(groups), "icons")


def check_images(dll, folder):
    def pixels(name, data, reject=False, flags=0):
        path = folder / name
        path.write_bytes(data)
        status, handle, info = decode(dll, path, 0, 0, False, flags)
        try:
            if reject:
                assert status != 0 and not handle, name
                return
            assert status == 0 and handle, (name, status)
            bpp = {1: 4, 2: 8}[info.format]
            base = dll.yaiv_image_get_pixels(handle)
            return b"".join(c.string_at(base + y * info.stride, info.width * bpp)
                            for y in range(info.height))
        finally:
            if handle:
                dll.yaiv_image_release(handle)

    black = bytes([0, 0, 0, 255])
    white = bytes([255] * 4)
    red = bytes([0, 0, 255, 255])
    assert pixels("a.pbm", b"P1\n# test\n3 1\n010") == white + black + white
    assert pixels("b.pbm", b"P4\n3 2\n\x40\xa0") == (white + black) * 3
    assert pixels("gray.pgm", b"P2\n2 1\n65535\n0 65535") == struct.pack("<8e", 0, 0, 0, 1, 1, 1, 1, 1)
    assert pixels("c.ppm", b"P3 1 1 7\n7 0 0") == red
    assert pixels("d.pgm", b"P5\n2 1\n255\n #") == b"   \xff###\xff"
    assert pixels("e.pnm", b"P6\n1 1\n65535\n\xff\xff\0\0\0\0") == struct.pack("<4e", 1, 0, 0, 1)
    qoi = struct.pack(">4sIIBB", b"qoif", 2, 1, 4, 0)
    end = bytes(7) + b"\1"
    assert pixels("q.qoi", qoi + b"\xff\xff\0\0\x80\xc0" + end) == bytes([0, 0, 128, 128]) * 2
    pcx = bytearray(128)
    pcx[:4] = bytes([10, 5, 1, 8])
    pcx[65:68] = bytes([3, 2, 0])
    assert pixels("p.pcx", pcx + b"\xc1\xff" + bytes(5)) == red
    tga = struct.pack("<BBB9xHHBB", 0, 0, 2, 1, 2, 32, 8)
    assert pixels("a.tga", tga + black + red) == red + black
    dds = [124, 0x100f, 2, 2, 32, 0, 1] + [0] * 11 + [32, 4, 0x30315844] + [0] * 5 + [0x1000] + [0] * 4
    hdr = b"DDS " + struct.pack("<36I", *dds, 2, 3, 0, 1, 0)
    values = (2.0, 1.0, .125, 1.0)
    assert pixels("a.dds", hdr + struct.pack("<4f", *values) * 4) == struct.pack("<4e", *values) * 4
    svg = b'<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8"><rect width="8" height="8" fill="red"/></svg>'
    assert pixels("a.svgz", gzip.compress(svg)) == red * 64
    cards = [f"{k:<8}= {v:>20}" for k, v in (("SIMPLE", "T"), ("BITPIX", 8), ("NAXIS", 2),
                                             ("NAXIS1", 16), ("NAXIS2", 16))]
    fits = "".join(s.ljust(80) for s in cards + ["END"]).ljust(2880).encode() + bytes(range(256)).ljust(2880, b"\0")
    packed = gzip.compress(fits)
    for flags in (0, 2):
        source = pixels("s.fits", fits, flags=flags)
        for suffix in ["fit.gz", "FiTs.GZ", "fts.gz"]:
            assert pixels("s." + suffix, packed, flags=flags) == source
    for name, data in [("s.fit.gz", packed[:-5]), ("c.fts.gz", packed[:-8] + bytes(8)),
                       ("a.svgz", gzip.compress(svg)[:-1]), ("b.fits.gz", gzip.compress(svg)),
                       ("n.pgm", b"P5 100000 100000 255\n "), ("t.pnm", b"P6 1 1 65535\n\0"),
                       ("a.qoi", qoi + b"\xff" + end), ("b.qoi", qoi + b"\xc2" + end),
                       ("r.pcx", pcx + b"\xff\x01"), ("b.dds", hdr), ("b.targa", tga),
                       ("a.cur", bytes(22)), ("g.gpr", bytes(128))]:
        pixels(name, data, reject=True)
    print("Pixel, HDR, GZIP and malformed-input checks passed")


if __name__ == "__main__":
    native = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / ".cache/windows-build/Release/bin/Yaiv.Native.dll"
    lib = bind(native)
    check_registry(lib)
    with tempfile.TemporaryDirectory(dir=ROOT / ".cache") as directory:
        check_images(lib, Path(directory))
