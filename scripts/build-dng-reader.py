# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the optional DNG reader with MinGW-w64 and a JXL-enabled Adobe DNG SDK."""
import argparse
import os
import re
import shutil
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--libraw", type=Path, required=True, help="LibRaw 0.22.3 source root")
    parser.add_argument("--sdk", type=Path, required=True, help="DNG SDK 1.7.1 root containing dng_sdk/source")
    parser.add_argument("--lib", type=Path, nargs="+", required=True, help="SDK static archives and dependencies")
    parser.add_argument("-I", "--include", type=Path, action="append", default=[], help="Additional include directory")
    parser.add_argument("--out", type=Path, required=True, help="Build directory")
    parser.add_argument("--cxx", default="g++")
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    compiler = shutil.which(args.cxx)
    if not compiler:
        parser.error("MinGW-w64 g++ not found")
    env = dict(os.environ, PATH=str(Path(compiler).parent) + os.pathsep + os.environ["PATH"])
    sdk = args.sdk.resolve(strict=True)
    libs = [lib.resolve(strict=True) for lib in args.lib]
    reader = Path(__file__).resolve().parents[1] / "src/Yaiv.Native/src/raw/dng_sdk_reader.cpp"
    out = args.out.resolve()
    raw = out / "libraw-src"
    if raw == args.libraw.resolve():
        parser.error("Choose a build directory separate from the LibRaw checkout")

    # Use the upstream library source list. The stock datastream header forces
    # Adobe's Windows pthread emulation. Match the serialized SDK build instead.
    makefile = (args.libraw / "Makefile.dist").read_text(encoding="utf-8")
    objects = makefile.partition("LIB_OBJECTS=")[2].partition("LIB_MT_OBJECTS=")[0]
    names = re.findall(r"object/(\w+)\.o", objects)
    if "dngsdk_glue" not in names:
        parser.error("Expected the LibRaw 0.22.3 Makefile.dist")
    for folder in ("libraw", "internal", "src"):
        shutil.copytree(args.libraw / folder, raw / folder, dirs_exist_ok=True)
    header = raw / "libraw/libraw_datastream.h"
    text = header.read_text(encoding="utf-8")
    if "#define qDNGThreadSafe 1" not in text:
        parser.error("Expected the LibRaw 0.22.3 datastream header")
    header.write_text(text.replace("#define qDNGThreadSafe 1", "#define qDNGThreadSafe 0"), encoding="utf-8")

    includes = [
        raw, sdk / "dng_sdk/source", sdk / "libjpeg", sdk / "xmp/toolkit/third-party/zlib",
        sdk / "libjxl/libjxl/lib/include", sdk / "libjxl/client_projects/include",
    ]
    includes.extend(path.resolve(strict=True) for path in args.include)
    flags = [
        compiler, "-std=gnu++17", "-O2", "-fno-strict-aliasing", "-ffunction-sections", "-fdata-sections",
        "-DNDEBUG", "-DWIN32", "-DqWinOS=1", "-DqMacOS=0", "-DqVisualC=0",
        "-DqDNGThreadSafe=0", "-DqDNGUseLibJPEG=1", "-DqDNGUseLibJXL=1", "-DqDNGUseXMP=1",
        "-DUSE_DNGSDK", "-DUSE_JPEG", "-DUSE_JPEG8", "-DUSE_ZLIB", "-DLIBRAW_NODLL",
        *("-I" + str(path) for path in includes),
    ]

    def compile_one(src):
        obj = out / (src.stem + ".o")
        subprocess.run([*flags, "-c", src, "-o", obj], cwd=out, env=env, check=True)
        return obj

    sources = {p.stem: p for p in (raw / "src").rglob("*.cpp")}
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        objects = list(pool.map(compile_one, [sources[name] for name in names] + [reader]))
    subprocess.run([
        compiler, "-shared", *objects, "-static", "-static-libgcc", "-static-libstdc++",
        "-Wl,--gc-sections", "-s", "-Wl,--start-group", *libs, "-Wl,--end-group",
        "-lws2_32", "-lole32", "-luuid", "-lshlwapi", "-lz", "-o", out / "Yaiv.Dng.dll",
    ], cwd=out, env=env, check=True)


if __name__ == "__main__":
    main()
