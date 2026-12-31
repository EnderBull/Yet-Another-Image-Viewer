; SPDX-License-Identifier: GPL-3.0-or-later
; Explorer can keep an older DLL loaded. Each distinct binary gets its own
; path tracked by the uninstaller.
Source: "{#JpegThumbnailSource}"; DestDir: "{#ProviderDir}"; DestName: "{#JpegThumbnailFileName}"; Flags: onlyifdoesntexist uninsrestartdelete; {#ProviderCheck}
Source: "{#AstroRawThumbnailSource}"; DestDir: "{#ProviderDir}"; DestName: "{#AstroRawThumbnailFileName}"; Flags: onlyifdoesntexist uninsrestartdelete; {#ProviderCheck}
Source: "{#AvifWebpThumbnailSource}"; DestDir: "{#ProviderDir}"; DestName: "{#AvifWebpThumbnailFileName}"; Flags: onlyifdoesntexist uninsrestartdelete; {#ProviderCheck}
Source: "{#PngThumbnailSource}"; DestDir: "{#ProviderDir}"; DestName: "{#PngThumbnailFileName}"; Flags: onlyifdoesntexist uninsrestartdelete; {#ProviderCheck}
Source: "{#TiffThumbnailSource}"; DestDir: "{#ProviderDir}"; DestName: "{#TiffThumbnailFileName}"; Flags: onlyifdoesntexist uninsrestartdelete; {#ProviderCheck}
Source: "{#ExtendedThumbnailSource}"; DestDir: "{#ProviderDir}"; DestName: "{#ExtendedThumbnailFileName}"; Flags: onlyifdoesntexist uninsrestartdelete; {#ProviderCheck}
Source: "{#StageDir}\Yaiv.Gpr.exe"; DestDir: "{#ProviderDir}"; Flags: ignoreversion uninsrestartdelete; {#ProviderCheck}
Source: "{#StageDir}\Yaiv.Svg.exe"; DestDir: "{#ProviderDir}"; Flags: ignoreversion uninsrestartdelete; {#ProviderCheck}
Source: "{#StageDir}\Yaiv.Vector.exe"; DestDir: "{#ProviderDir}"; Flags: ignoreversion uninsrestartdelete; {#ProviderCheck}
; Explorer loads the extended provider independently of the viewer. Use the
; same signed x64 OpenMP runtime in both personal and shared provider folders.
Source: "{#StageDir}\vcomp140.dll"; DestDir: "{#ProviderDir}"; Flags: uninsrestartdelete; {#ProviderCheck}
Source: "{#PhotoshopThumbnailSource}"; DestDir: "{#ProviderDir}"; DestName: "{#PhotoshopThumbnailFileName}"; Flags: onlyifdoesntexist uninsrestartdelete; {#ProviderCheck}
