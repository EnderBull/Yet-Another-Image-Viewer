# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify the three unpacked Inno archives without running Setup.

Use innounp -x on the final package, its {tmp}/Yaiv.ViewerSetup.exe and
the viewer's {tmp}/Yaiv.ShellSetup.exe. Pass those directories in order.
Extract install_script.iss, the two SHA-256 tables, Yaiv.exe, Yaiv.dll and the
embedded shared installer from the viewer. Extract the other two in full.
"""
import hashlib
from pathlib import Path, PureWindowsPath
import re
import sys


def read_archive(root):
    raw = (root / "install_script.iss").read_bytes()
    return raw.decode("utf-16" if raw.startswith(b"\xff\xfe") else "utf-8-sig")


def registrations(script, scope):
    result = {}
    for line in script.splitlines():
        if "\\InprocServer32\"" not in line or "ValueName:" in line:
            continue
        assert line.startswith(f"Root: {scope};"), line
        clsid = re.search(r"CLSID\\\{\{([0-9A-F-]{36})\}", line)[1]
        path = PureWindowsPath(re.search(r'ValueData: "([^"]+)"', line)[1])
        assert clsid not in result and path.parts[0] == "{app}" and len(path.parts) == 3
        assert re.fullmatch(r"Yaiv\.\w+Thumbnail-[a-f0-9]{16}\.dll", path.name)
        result[clsid] = path
    return result


def verify(launcher, viewer, shared):
    entry = read_archive(launcher)
    assert "PrivilegesRequired=lowest" in entry
    assert "CreateAppDir=no" in entry and "Uninstallable=no" in entry
    assert "[Registry]" not in entry and "[Icons]" not in entry
    sources = [line for line in entry.splitlines() if line.startswith("Source:")]
    assert len(sources) == 2
    assert any(r"{tmp}\Yaiv.ViewerSetup.exe" in line and "deleteafterinstall" in line for line in sources)
    assert any(r"{tmp}\Yaiv.Known.sha256" in line and "dontcopy" in line for line in sources)
    known = (launcher / "{tmp}" / "Yaiv.Known.sha256").read_bytes()
    assert known == (viewer / "{tmp}" / "Yaiv.Known.sha256").read_bytes()
    published = set(known.decode("utf-8-sig").splitlines())
    legacy = Path(__file__).resolve().parents[1] / "installer" / "legacy-files.sha256"
    assert set(legacy.read_text("utf-8-sig").splitlines()) <= published
    for row in published:
        digest, name = row.split("|")
        assert re.fullmatch("[A-F0-9]{64}", digest)
        path = PureWindowsPath(name)
        assert name and not path.anchor and ".." not in path.parts
        assert not path.name.lower().startswith("unins")
    assert len([r for r in published if r.endswith("|Yaiv.exe")]) >= 2
    assert (launcher / "{tmp}" / "Yaiv.ViewerSetup.exe").is_file()
    main = read_archive(viewer)
    machine = read_archive(shared)
    assert "UserChoice" not in (main + machine)
    assert "MigrationBlocked=" in entry and "Migrated=" in entry
    assert "MigrationCheck=" in main and "MovePartial=" in main
    assert "DisableDirPage=yes" not in main and "UsePreviousAppDir=no" not in main
    assert "DestinationConflict=" in main and "YaivManifest" in main
    manifest = viewer / "{app}" / "Yaiv.Files.sha256"
    assert hashlib.sha256(manifest.read_bytes()).hexdigest() in main.lower()
    files = {}
    for row in manifest.read_text("utf-8-sig").splitlines():
        assert row in published
        digest, relative = row.split("|")
        path = PureWindowsPath(relative)
        assert re.fullmatch("[A-Fa-f0-9]{64}", digest)
        assert not path.anchor and ".." not in path.parts and path not in files
        files[path] = digest.lower()
    for name in ["Yaiv.exe", "Yaiv.dll"]:
        binary = (viewer / "{app}" / name).read_bytes()
        assert hashlib.sha256(binary).hexdigest() == files[PureWindowsPath(name)]
    assert PureWindowsPath("LICENSE") in files
    assert PureWindowsPath("format-icons/TIFF.ico") in files
    assert not any(p.parts[0] == "shell" for p in files)
    assert "not Migrating" in main
    assert "[UninstallDelete]" not in main
    assert r"Software\Classes\Yaiv.Image.TIFF\shell\open\command" in main
    assert "PrivilegesRequiredOverridesAllowed=commandline" in main
    assert "PrivilegesRequired=lowest" in main
    assert r"DefaultDirName={commonpf64}\YetAnotherImageViewer.Shell" in machine
    assert "PrivilegesRequired=lowest" not in machine
    assert "\\ShellEx\\" not in machine
    assert "Yaiv.ShellSetup.exe" in main
    local = registrations(main, "HKCU64")
    protected = registrations(machine, "HKLM64")
    bindings = {}
    extensions = {}
    for line in main.splitlines():
        if "\\ShellEx\\" in line:
            assert line.startswith("Root: HKA;") and 'Tasks: assoc;' in line
            assert "E357FCCD-A995-4576-B01F-234630154E96" in line
            progid = re.search(r"Classes\\(Yaiv\.Image\.\w+)\\ShellEx", line)[1]
            assert progid not in bindings
            bindings[progid] = re.search(r'ValueData: "\{\{([0-9A-F-]{36})\}"', line)[1]
        if "\\Capabilities\\FileAssociations\"" in line:
            ext = re.search(r'ValueName: "([^"]+)"', line)[1]
            extensions[ext] = re.search(r'ValueData: "([^"]+)"', line)[1]
    assert not local and len(bindings) == 40
    assert set(bindings.values()) == protected.keys()
    assert extensions[".tif"] == extensions[".tiff"] == "Yaiv.Image.TIFF"
    assert bindings["Yaiv.Image.TIFF"] == "117F847C-3D88-4610-B3E8-EDA83192BD02"
    assert "Thumbnail-" not in main
    build, = {path.parts[1] for path in protected.values()}
    assert re.fullmatch("[0-9a-f]{16}", build)
    folder = shared / "{app}" / build
    names = {path.name for path in protected.values()}
    assert len(names) == 7
    for name in names:
        binary = (folder / name).read_bytes()
        assert name.endswith("-" + hashlib.sha256(binary).hexdigest()[:16] + ".dll")
    for name in ["Yaiv.Gpr.exe", "Yaiv.Svg.exe", "Yaiv.Vector.exe"]:
        assert (folder / name).is_file()
    covered = sorted(ext for ext, progid in extensions.items() if progid in bindings)
    assert len(covered) == 53
    print(f"{len(bindings)} Yaiv classes, build {build}, {len(covered)} extensions")
    print(" ".join(covered))


if __name__ == "__main__":
    if len(sys.argv) != 4 or not __debug__:
        raise SystemExit("Usage: python windows_thumbnail_package.py LAUNCHER_DIR VIEWER_DIR SHARED_DIR")
    verify(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]))
