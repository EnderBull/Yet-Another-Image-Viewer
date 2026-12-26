# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the Release Shell DLL directly. Requires no installation, registration or external images."""
import ctypes as c
import gzip
import re
import struct
import sys
from pathlib import Path
from uuid import UUID

ROOT = Path(__file__).resolve().parents[1]
PTR = c.c_void_p
OUT = c.POINTER(PTR)
HR = c.c_long


def guid(value):
    return c.create_string_buffer(UUID(value).bytes_le)


def call(obj, slot, types, *args):
    address = c.cast(obj, c.POINTER(c.POINTER(PTR)))[0][slot]
    return c.WINFUNCTYPE(HR, PTR, *types)(address)(obj, *args)


def check(factory, clsid, payload, valid):
    cls, provider, init, stream, bitmap = (PTR() for _ in range(5))
    alpha = c.c_uint32()
    try:
        assert factory(guid(clsid), guid("00000001-0000-0000-c000-000000000046"), c.byref(cls)) == 0, clsid
        assert call(cls, 3, [PTR, PTR, OUT], None, guid("e357fccd-a995-4576-b01f-234630154e96"),
                    c.byref(provider)) == 0
        assert call(provider, 0, [PTR, OUT], guid("b824b49d-22ac-4161-ac8a-9916e8fa3f7f"), c.byref(init)) == 0
        stream = PTR(c.windll.shlwapi.SHCreateMemStream(payload, len(payload)))
        assert stream and call(init, 3, [PTR, c.c_uint32], stream, 0) == 0
        result = call(provider, 3, [c.c_uint32, OUT, c.POINTER(c.c_uint32)],
                      96, c.byref(bitmap), c.byref(alpha))
        if valid:
            assert result == 0 and bitmap and alpha.value in (1, 2), (clsid, result)
        else:
            assert result < 0 and not bitmap, (clsid, result)
    finally:
        if bitmap:
            c.windll.gdi32.DeleteObject(bitmap)
        for obj in (init, provider, cls, stream):
            if obj:
                call(obj, 2, [])


def run(directory):
    installer = (ROOT / "installer/yaiv.iss").read_text(encoding="utf-8-sig")
    rows = installer.split("#dim ExtendedTypes[")[1].split("#define ExtendedProgId")[0]
    prefix = re.search(r'#define ExtendedClsid\(int Index\) "([0-9A-F-]+)"', installer)[1]
    factory = c.WinDLL(str(directory / "Yaiv.ExtendedThumbnail.dll")).DllGetClassObject
    factory.argtypes = [PTR, PTR, OUT]
    factory.restype = HR
    c.windll.shlwapi.SHCreateMemStream.argtypes = [c.c_char_p, c.c_uint32]
    c.windll.shlwapi.SHCreateMemStream.restype = PTR
    svg = b'<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8"><rect width="8" height="8"/></svg>'
    pcx = bytearray(128)
    pcx[:4] = bytes([10, 5, 1, 8])
    pcx[65:68] = bytes([3, 2, 0])
    dds = [124, 0x100f, 4, 4, 16, 0, 1] + [0] * 11 + [32, 4, 0x30315844] + [0] * 5 + [0x1008, 0xfe00, 0, 0, 0]
    samples = {
        "TGA": struct.pack("<BBB9xHHBB", 0, 0, 2, 1, 2, 32, 8) + b"\0\0\xff\x80" * 2,
        "DDS": b"DDS " + struct.pack("<36I", *dds, 28, 3, 4, 1, 0) + bytes([255, 0, 0, 128]) * 96,
        "QOI": struct.pack(">4sIIBB", b"qoif", 1, 1, 4, 0) + b"\xff\xff\0\0\x80" + bytes(7) + b"\1",
        "PCX": bytes(pcx) + b"\xc1\xff" + bytes(5),
        "PBM": b"P1 2 1 01", "PGM": b"P2 2 1 255 0 255",
        "PPM": b"P3 1 1 255 255 0 0", "PNM": b"P6 1 1 255\n\0\0\0",
        "SVGZ": gzip.compress(svg),
    }
    rows = re.findall(r'"(\w+)\|([0-9A-F]{2})"', rows)
    from windows_vector_documents import samples as documents
    samples.update({Path(k).suffix[1:].upper(): v for k, v in documents().items()})
    assert len(rows) == 20
    for key, suffix in rows:
        if key in samples:
            data = samples[key]
            check(factory, prefix + suffix, data, True)
            check(factory, prefix + suffix, data[:8] if key in {"PDF","AI","EPS","EMF","WMF"} else data[:len(data) // 2], False)
        else:
            check(factory, prefix + suffix, b"broken", False)
    print("20 Shell classes, 14 image streams and 20 invalid inputs passed")


if __name__ == "__main__":
    folder = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / ".cache/windows-build/Release/bin"
    assert c.windll.ole32.CoInitializeEx(None, 2) >= 0
    try:
        run(folder)
    finally:
        c.windll.ole32.CoUninitialize()
