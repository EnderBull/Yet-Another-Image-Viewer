# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify the three unpacked Inno archives without running Setup.

Use innounp -x -m on the final package, its {tmp}/Yaiv.ViewerSetup.exe and
the viewer's {tmp}/Yaiv.ShellSetup.exe. Extract all three archives in full,
including install_script.iss and both copies of Yaiv.Files.sha256.
Pass those directories in order.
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
    assert "InstalledInventoryHash" in main
    assert 'Check: "not IncludeLocalFiles"' in main
    assert 'Check: "IncludeLocalFiles"' in main
    assert r'Name: "assoc\shared";' in main
    assert 'Check: "PersonalThumbnails"' in main
    # Both scopes install the same filename. innounp -m numbers the copies.
    manifest, personal = sorted((viewer / "{app}").glob("Yaiv.Files*.sha256"),
                                key=lambda path: path.stat().st_size)
    viewer_code = (viewer / "embedded" / "CompiledCode.bin").read_bytes().lower()
    scope_code = (launcher / "embedded" / "CompiledCode.bin").read_bytes().lower()
    for data in (known, manifest.read_bytes(), personal.read_bytes()):
        assert hashlib.sha256(data).hexdigest().encode("utf-16-le") in viewer_code
    assert hashlib.sha256(known).hexdigest().encode("utf-16-le") in scope_code
    standard_rows = set(manifest.read_text("utf-8-sig").splitlines())
    personal_rows = set(personal.read_text("utf-8-sig").splitlines())
    assert standard_rows < personal_rows <= published
    assert len(personal_rows - standard_rows) == 11
    files = {}
    for row in manifest.read_text("utf-8-sig").splitlines():
        assert row in published
        digest, relative = row.split("|")
        path = PureWindowsPath(relative)
        assert re.fullmatch("[A-Fa-f0-9]{64}", digest)
        assert not path.anchor and ".." not in path.parts and path not in files
        files[path] = digest.lower()
    helpers = {"Yaiv.Gpr.exe", "Yaiv.Svg.exe", "Yaiv.Vector.exe", "vcomp140.dll"}
    runtime = PureWindowsPath("vcomp140.dll")
    assert runtime in files
    assert any("vcomp140.dll" in line and 'DestDir: "{app}\\shell"' in line for line in main.splitlines())
    assert {PureWindowsPath("Yaiv.exe"), PureWindowsPath("Yaiv.dll")} <= files.keys()
    for path, digest in files.items():
        item = (viewer / "{app}").joinpath(*path.parts)
        if not item.exists() and str(path) in helpers:
            item = viewer / "{app}" / "shell" / path.name
        assert hashlib.sha256(item.read_bytes()).hexdigest() == digest, path
    assert PureWindowsPath("LICENSE") in files
    assert PureWindowsPath("format-icons/TIFF.ico") in files
    assert not any(p.parts[0] == "shell" for p in files)
    assert "postinstall" not in main.lower() and "CanLaunchViewer" in entry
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
    assert set(local) == set(protected) and len(bindings) == 40
    assert set(bindings.values()) == protected.keys()
    assert extensions[".tif"] == extensions[".tiff"] == "Yaiv.Image.TIFF"
    assert bindings["Yaiv.Image.TIFF"] == "117F847C-3D88-4610-B3E8-EDA83192BD02"
    assert all(path.parts[1] == "shell" for path in local.values())
    assert all(path.name == protected[key].name for key, path in local.items())
    build, = {path.parts[1] for path in protected.values()}
    assert re.fullmatch("[0-9a-f]{16}", build)
    folder = shared / "{app}" / build
    assert hashlib.sha256((folder / runtime.name).read_bytes()).hexdigest() == files[runtime]
    names = {path.name for path in protected.values()}
    assert len(names) == 7
    for name in names:
        binary = (folder / name).read_bytes()
        assert name.endswith("-" + hashlib.sha256(binary).hexdigest()[:16] + ".dll")
    expected = set()
    for name in names | helpers:
        data = (folder / name).read_bytes()
        # Inno may store a duplicate local helper only once.
        local_file = viewer / "{app}" / "shell" / name
        if not local_file.exists() and name in helpers:
            local_file = viewer / "{app}" / name
        assert local_file.read_bytes() == data
        expected.add(hashlib.sha256(data).hexdigest().upper() + "|shell\\" + name)
    assert personal_rows - standard_rows == expected
    covered = sorted(ext for ext, progid in extensions.items() if progid in bindings)
    assert len(covered) == 53
    print(f"{len(bindings)} Yaiv classes, build {build}, {len(covered)} extensions")
    print(" ".join(covered))


if __name__ == "__main__":
    if len(sys.argv) != 4 or not __debug__:
        raise SystemExit("Usage: python windows_thumbnail_package.py LAUNCHER_DIR VIEWER_DIR SHARED_DIR")
    verify(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]))
