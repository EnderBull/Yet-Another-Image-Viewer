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


def decode(dll, path, width, height, preview=True, flags=0, index=-1):
    options = Options(size=c.sizeof(Options), format=1, mw=width, mh=height, orient=1,
                      preview=int(preview), sub=index, flags=flags)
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
                   "fits.gz fit.gz fts.gz svgz jif jfi pbm pgm ppm pnm qoi cur pcx ai pdf eps emf wmf".split())
    assert expected <= formats and "gz" not in formats
    installer = (ROOT / "installer/yaiv.iss").read_text(encoding="utf-8-sig")
    table = installer.split("#dim Formats[", 1)[1].split("#define FormatName", 1)[0]
    groups = re.findall(r'"([^"|]+)\|(\.[^"]+)"', table)
    assert len(groups) == int(table.split("]", 1)[0])
    suffixes = []
    for label, entries in groups:
        key = "SVG" if label == "SVGZ" else label.replace(" ", "")
        icon = ROOT / "installer/format-icons" / (key + ".ico")
        data = icon.read_bytes()
        reserved, kind, n = struct.unpack_from("<HHH", data)
        assert (reserved, kind) == (0, 1) and n >= 1, icon
        for i in range(n):
            size, offset = struct.unpack_from("<II", data, 14 + i * 16)
            assert size and offset >= 6 + 16 * n and size + offset <= len(data), icon
        suffixes.extend(s.lstrip(".") for s in entries.split())
    assert len(suffixes) == len(set(suffixes))
    assert set(suffixes) == {s for s in formats if "." not in s}
    assert 'StringChange(FormatKey(Index), "SVGZ", "SVG")' in installer
    assert dict(groups)["SVG"] == ".svg" and dict(groups)["SVGZ"] == ".svgz"
    assert {".jif", ".jfi"} <= set(dict(groups)["JPEG"].split())
    extra = installer.split("#dim ExtendedTypes[", 1)[1].split("#define ExtendedProgId", 1)[0]
    providers = re.findall(r'"(\w+)\|([0-9A-F]{2})"', extra)
    assert len(providers) == len(set(s for _, s in providers)) == int(extra.split("]", 1)[0])
    source = (ROOT / "src/Yaiv.Native/src/shell/extended_thumbnail_provider.cpp").read_text(encoding="utf-8")
    classes = dict(re.findall(r'ClassId\(0x(\w+)\).*?"(\w+)"', source))
    assert len(classes) == len(providers)
    keys = {name.replace(" ", ""): suffix.split() for name, suffix in groups}
    optimized = set()
    for key, suffix in providers:
        assert "." + classes[suffix.lower()] in keys[key]
        optimized.update(keys[key])
    assert optimized == set(".nrw .gpr .sr2 .x3f .dcr .kdc .tga .targa .dds .pcx .qoi .pbm .pgm .ppm .pnm .svgz .ai .pdf .eps .emf .wmf .exr .jp2 .j2k .j2c .jpc .hdr".split())
    print(len(formats), "suffixes,", len(suffixes), "associations,", len(groups), "ProgIDs,", len(providers), "new Shell classes")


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


def check_dds_views(dll, folder):
    def header(count=1, depth=1, cube=False, fmt=28, mips=1, legacy=False):
        flags = 0x100f | (0x800000 if depth > 1 else 0) | (0x20000 if mips > 1 else 0)
        base = [124, flags, 4, 4, 16, depth if depth > 1 else 0, mips] + [0] * 11
        pf = [32, 4, 0x30315844] + [0] * 5
        if legacy:
            pf = [32, 65, 0, 32, 255, 65280, 16711680, 4278190080]
        caps = [0x1008, 0xfe00 if cube else (0x200000 if depth > 1 else 0), 0, 0, 0]
        extra = [] if legacy else [fmt, 4 if depth > 1 else 3, 4 if cube else 0, count, 0]
        values = base + pf + caps + extra
        return b"DDS " + struct.pack("<" + "I" * len(values), *values)

    def pick(index, fail=False, edge=0):
        status, handle, info = decode(dll, path, edge, edge, edge > 0, index=index)
        try:
            if fail:
                assert status != 0 and not handle, index
                return
            assert status == 0 and handle, (path.name, index, status)
            return info, c.string_at(dll.yaiv_image_get_pixels(handle), info.bytes)
        finally:
            if handle:
                dll.yaiv_image_release(handle)

    planes = [bytes([10 * i, 0, 255, 255]) * 16 for i in range(12)]
    for legacy in [False, True]:
        path = folder / ("legacy.dds" if legacy else "array.dds")
        n = 6 if legacy else 12
        path.write_bytes(header(n // 6, cube=True, legacy=legacy) + b"".join(planes[:n]))
        assert pick(-1)[1][:4] == bytes([255, 0, 0, 255])
        for i in range(n):
            info, pixels = pick(i)
            assert info.frames == n and info.flags & 4096
            assert pixels == bytes([255, 0, 10 * i, 255]) * 16
        for k in range(n // 6):
            info, cross = pick(65536 + k)
            assert (info.width, info.height) == (16, 12) and cross[:4] == bytes(4)
            for j, (x, y) in enumerate([(2, 1), (0, 1), (1, 0), (1, 2), (1, 1), (3, 1)]):
                offset = 4 * (y * info.stride + x * 4)
                assert cross[offset:offset+4] == bytes([255, 0, 10 * (6 * k + j), 255])
        pick(n, True)
        pick(65536 + n // 6, True)
    path = folder / "layers.dds"
    path.write_bytes(header(3, mips=2) + b"".join(planes[i] + planes[i+1][:16] for i in range(3)))
    assert pick(2)[1][:4] == bytes([255, 0, 20, 255])
    assert pick(2, edge=2)[1][:4] == bytes([255, 0, 30, 255])
    pick(65536, True)
    path.write_bytes(header(depth=4) + b"".join(planes[:4]))
    info, raw = pick(3)
    assert info.flags & 8192 and info.frames == 4 and raw[:4] == bytes([255, 0, 30, 255])
    path.write_bytes(header(cube=True, fmt=2) + struct.pack("<4f", 2, 1, 0.25, 1) * 96)
    info, cross = pick(65536)
    assert info.flags & 2 and struct.pack("<4e", 2, 1, 0.25, 1) in cross
    path.write_bytes(header(cube=True, fmt=71) + bytes(48))
    assert pick(5)[0].width == 4
    path.write_bytes(header(cube=True) + planes[0])
    pick(5, True)
    print("DDS face, cross, cube array, mip, volume and HDR checks passed")


if __name__ == "__main__":
    native = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / ".cache/windows-build/Release/bin/Yaiv.Native.dll"
    lib = bind(native)
    check_registry(lib)
    with tempfile.TemporaryDirectory(dir=ROOT / ".cache") as directory:
        check_images(lib, Path(directory))
        check_dds_views(lib, Path(directory))
