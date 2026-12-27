# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the Release Shell DLL directly. Requires no installation, registration or external images."""
import ctypes as c
import base64
import gzip
import zlib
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
            pixel = (c.c_ubyte * 4)()
            assert c.windll.gdi32.GetBitmapBits(bitmap, 4, pixel) == 4
            return bytes(pixel)
        else:
            assert result < 0 and not bitmap, (clsid, result)
    finally:
        if bitmap:
            c.windll.gdi32.DeleteObject(bitmap)
        for obj in (init, provider, cls, stream):
            if obj:
                call(obj, 2, [])


def tiny_exr():
    # Two uncompressed half-float luminance scanlines.
    def attribute(name, kind, data):
        return name + b"\0" + kind + b"\0" + struct.pack("<I", len(data)) + data

    header = struct.pack("<II", 20000630, 2)
    header += attribute(b"channels", b"chlist", b"Y\0" + struct.pack("<iB3xii", 1, 0, 1, 1) + b"\0")
    header += attribute(b"compression", b"compression", b"\0")
    for window in (b"displayWindow", b"dataWindow"):
        header += attribute(window, b"box2i", struct.pack("<iiii", 0, 0, 1, 1))
    header += attribute(b"lineOrder", b"lineOrder", b"\0")
    header += attribute(b"pixelAspectRatio", b"float", struct.pack("<f", 1))
    header += attribute(b"screenWindowCenter", b"v2f", bytes(8))
    header += attribute(b"screenWindowWidth", b"float", struct.pack("<f", 1)) + b"\0"
    offsets = struct.pack("<QQ", len(header) + 16, len(header) + 28)
    return header + offsets + b"".join(struct.pack("<ii2e", y, 4, .5, 1) for y in range(2))


def check_xisf(directory):
    factory = c.WinDLL(str(directory / "Yaiv.AstroRawThumbnail.dll")).DllGetClassObject
    factory.argtypes = [PTR, PTR, OUT]
    factory.restype = HR
    clsid = "38f2f303-57d7-40fa-9889-16da87451b12"

    def image(thumb):
        data = bytes(192 * 192 * 3)
        xml = (f'<xisf><Image geometry="192:192:3" colorSpace="RGB" sampleFormat="UInt8" '
               f'location="attachment:4096:{len(data)}">{thumb}</Image></xisf>').encode()
        assert len(xml) < 4080
        return (b"XISF0100" + struct.pack("<II", len(xml), 0) + xml).ljust(4096, b"\0") + data

    baseline = check(factory, clsid, image(""), True)
    expected = bytes((32, 64, 128, 255))
    assert baseline != expected
    for layout in ("Planar", "Normal"):
        rgb = (128, 64, 32)
        raw = b"".join(bytes([v]) * 96**2 for v in rgb) if layout == "Planar" else bytes(rgb) * 96**2
        packed = base64.b64encode(zlib.compress(raw)).decode()
        thumb = (f'<Thumbnail geometry="96:96:3" colorSpace="RGB" pixelStorage="{layout}" '
                 f'location="inline:base64" compression="zlib:{len(raw)}">{packed}</Thumbnail>')
        assert check(factory, clsid, image(thumb), True) == expected
        for bad in (thumb.replace(packed, "AAAA"), thumb.replace("96:96", "48:192"),
                    thumb.replace("96:96", "32:32"), thumb.replace("zlib", "other")):
            assert check(factory, clsid, image(bad), True) == baseline
    print("XISF preview colour and fallback passed")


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
        "OpenEXR": tiny_exr(),
        "RadianceHDR": b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 2 +X 3\n" + bytes([128, 64, 32, 129]) * 6,
        # OpenJPEG lossless codestream of a solid 4x3 RGB (128,64,32) bitmap.
        "JPEG2000": bytes.fromhex(
            "ff4fff51002f00000000000400000003000000000000000000000004000000030000000000000000"
            "0003070101070101070101ff52000c00000001000104040001ff5c00074040484850ff6400250001"
            "43726561746564206279204f70656e4a5045472076657273696f6e20322e352e34ff90000a00000000"
            "001c0001ff9380cfb4080890cfb4080885808080ffd9"),
    }
    rows = re.findall(r'"(\w+)\|([0-9A-F]{2})"', rows)
    from windows_vector_documents import samples as documents
    samples.update({Path(k).suffix[1:].upper(): v for k, v in documents().items()})
    assert len(rows) == 23 and samples.keys() <= dict(rows).keys()
    for key, suffix in rows:
        if key in samples:
            data = samples[key]
            check(factory, prefix + suffix, data, True)
            check(factory, prefix + suffix, data[:8] if key in {"PDF","AI","EPS","EMF","WMF"} else data[:len(data) // 2], False)
        else:
            check(factory, prefix + suffix, b"broken", False)
    check_xisf(directory)
    print(f"{len(rows)} Shell classes, {len(samples)} image streams and {len(rows)} invalid inputs passed")


if __name__ == "__main__":
    folder = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / ".cache/windows-build/Release/bin"
    assert c.windll.ole32.CoInitializeEx(None, 2) >= 0
    try:
        run(folder)
    finally:
        c.windll.ole32.CoUninitialize()
