// SPDX-License-Identifier: GPL-3.0-or-later
#define MyAppName "盯帧 (Yet Another Image Viewer)"
#define MyAppExe "Yaiv.exe"
#define PublisherUrl "https://github.com/EnderBull/Yet-Another-Image-Viewer"
#define JpegThumbnailClsid "ED79935B-11D5-46EB-BB3C-65C707820086"
#define PngThumbnailClsid "117F847C-3D88-4610-B3E8-EDA83192BD01"
#define TiffThumbnailClsid "117F847C-3D88-4610-B3E8-EDA83192BD02"
#define ThumbnailProviderIid "E357FCCD-A995-4576-B01F-234630154E96"

; ProgID suffix and last two digits of the class ID in the native provider.
#dim AstroRawTypes[10] { "FITS|11", "XISF|12", "ARWRAW|13", "NEFRAW|14", "PEFRAW|15", \
  "RW2RAW|16", "CR3RAW|17", "3FRRAW|18", "RAFRAW|19", "RWLRAW|1A" }
#define AstroRawProgId(int Index) "Yaiv.Image." + Copy(AstroRawTypes[Index], 1, Pos("|", AstroRawTypes[Index]) - 1)
#define AstroRawClsid(int Index) "38F2F303-57D7-40FA-9889-16DA87451B" + Copy(AstroRawTypes[Index], Pos("|", AstroRawTypes[Index]) + 1, 2)
#define AstroRawIndex

#dim AvifWebpTypes[2] { "AVIF|01", "WebP|02" }
#define AvifWebpProgId(int Index) "Yaiv.Image." + Copy(AvifWebpTypes[Index], 1, Pos("|", AvifWebpTypes[Index]) - 1)
#define AvifWebpClsid(int Index) "C8DDCE8A-0667-4802-9A15-7F6B43179A" + Copy(AvifWebpTypes[Index], Pos("|", AvifWebpTypes[Index]) + 1, 2)
#define AvifWebpIndex

#dim PhotoshopTypes[2] { "PSD|01", "PSB|02" }
#define PhotoshopProgId(int Index) "Yaiv.Image." + Copy(PhotoshopTypes[Index], 1, Pos("|", PhotoshopTypes[Index]) - 1)
#define PhotoshopClsid(int Index) "F0B8E0D3-7202-4D80-9AFF-00A9C4C3EB" + Copy(PhotoshopTypes[Index], Pos("|", PhotoshopTypes[Index]) + 1, 2)
#define PhotoshopIndex

#dim ExtendedTypes[23] { "NRWRAW|01", "GPRRAW|02", "SR2RAW|03", "X3FRAW|04", "DCRRAW|05", "KDCRAW|06", "TGA|07", "DDS|08", "PCX|09", "QOI|0A", "PBM|0B", "PGM|0C", "PPM|0D", "PNM|0E", "SVGZ|0F", "AI|10", "PDF|11", "EPS|12", "EMF|13", "WMF|14", "OpenEXR|15", "JPEG2000|16", "RadianceHDR|17" }
#define ExtendedProgId(int Index) "Yaiv.Image." + Copy(ExtendedTypes[Index], 1, Pos("|", ExtendedTypes[Index]) - 1)
#define ExtendedClsid(int Index) "62CD719D-78E5-4FEB-B329-AAE0BC0BE1" + Copy(ExtendedTypes[Index], Pos("|", ExtendedTypes[Index]) + 1, 2)
#define ExtendedIndex

; The format name identifies its stable ProgID and its icon file. Keep the
; suffixes in sync with the native decoder registry.
#dim Formats[59] { \
  "JPEG|.jpg .jpeg .jpe .jfif .jif .jfi", "PNG|.png", "APNG|.apng", "WebP|.webp", "BMP|.bmp .dib", \
  "GIF|.gif", "TIFF|.tif .tiff", "ICO|.ico", "JPEG XR|.jxr .wdp .hdp", \
  "DNG RAW|.dng", "ARW RAW|.arw", "NEF RAW|.nef", "CR2 RAW|.cr2", "CR3 RAW|.cr3", "ORF RAW|.orf", \
  "RW2 RAW|.rw2", "RAF RAW|.raf", "PEF RAW|.pef", "SRW RAW|.srw", "3FR RAW|.3fr", "IIQ RAW|.iiq", "RWL RAW|.rwl", \
  "NRW RAW|.nrw", "FFF RAW|.fff", "GPR RAW|.gpr", "CRW RAW|.crw", "SRF RAW|.srf", "SR2 RAW|.sr2", \
  "MRW RAW|.mrw", "X3F RAW|.x3f", "DCR RAW|.dcr", "KDC RAW|.kdc", "ERF RAW|.erf", \
  "TGA|.tga .targa", "DDS|.dds", "CUR|.cur", "PCX|.pcx", "QOI|.qoi", \
  "PBM|.pbm", "PGM|.pgm", "PPM|.ppm", "PNM|.pnm", \
  "AI|.ai", "PDF|.pdf", "EPS|.eps", "EMF|.emf", "WMF|.wmf", "SVG|.svg", "SVGZ|.svgz", "JPEG XL|.jxl", "AVIF|.avif", "HEIF|.heic .heif .hif", "FITS|.fit .fits .fts .fz", \
  "PSD|.psd", "PSB|.psb", "OpenEXR|.exr", "Radiance HDR|.hdr", "JPEG 2000|.jp2 .j2k .j2c .jpc", "XISF|.xisf" }
#define FormatName(int Index) Copy(Formats[Index], 1, Pos("|", Formats[Index]) - 1)
#define FormatKey(int Index) StringChange(FormatName(Index), " ", "")
#define FormatIcon(int Index) StringChange(FormatKey(Index), "SVGZ", "SVG")
#define FormatIndex
#define RemainingExtensions ""
#define Extension ""
#define FormatProgId(int Index) "Yaiv.Image." + FormatKey(Index)

[Setup]
AppId={{8C9E5A34-5D4F-4E9B-9A2E-7C6B4D1E9F20}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName=盯帧 {#MyAppVersion}
AppPublisher=Yet Another Image Viewer Contributors
AppPublisherURL={#PublisherUrl}
DefaultDirName={autopf}\YetAnotherImageViewer
DefaultGroupName=盯帧
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.22000
LicenseFile=..\LICENSE
SetupIconFile=..\src\Yaiv.App\Assets\app-icon.ico
UninstallDisplayIcon={app}\{#MyAppExe}
UninstallDisplayName={#MyAppName}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
ChangesAssociations=yes
CloseApplications=yes
OutputDir={#OutputDir}
OutputBaseFilename={#OutputBaseFilename}

[Languages]
Name: "chinesesimplified"; MessagesFile: "ChineseSimplified.isl"
Name: "english"; MessagesFile: "compiler:Default.isl"

[CustomMessages]
chinesesimplified.DesktopShortcut=创建桌面快捷方式
chinesesimplified.RegisterAssociations=注册图片右键「打开方式」与 Windows 默认应用候选
english.DesktopShortcut=Create a desktop shortcut
english.RegisterAssociations=List Yaiv in Open with and Windows Default apps for supported images
chinesesimplified.AssociatedImageType=%1 图像
english.AssociatedImageType=%1 image
english.InstallingDotNet10=Installing .NET 10 x64 Runtime...
english.DotNet10InstallFailed=Unable to install the .NET 10 x64 Runtime (code %1).
english.DotNet10RuntimeMissing=The .NET 10 x64 Runtime was still missing after installation (code %1).

[Tasks]
Name: "desktopicon"; Description: "{cm:DesktopShortcut}"; Flags: unchecked
Name: "assoc"; Description: "{cm:RegisterAssociations}"

[Files]
Source: "{#DotNetRuntimeInstaller}"; DestName: "dotnet-runtime-10-win-x64.exe"; Flags: dontcopy
Source: "{#StageDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "..\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
; Explorer can keep an older DLL loaded. Each distinct binary gets its own
; path tracked by the uninstaller.
Source: "{#JpegThumbnailSource}"; DestDir: "{app}\shell"; DestName: "{#JpegThumbnailFileName}"; Flags: onlyifdoesntexist uninsrestartdelete; Tasks: assoc; Check: not IsArm64
Source: "{#AstroRawThumbnailSource}"; DestDir: "{app}\shell"; DestName: "{#AstroRawThumbnailFileName}"; Flags: onlyifdoesntexist uninsrestartdelete; Tasks: assoc; Check: not IsArm64
Source: "{#AvifWebpThumbnailSource}"; DestDir: "{app}\shell"; DestName: "{#AvifWebpThumbnailFileName}"; Flags: onlyifdoesntexist uninsrestartdelete; Tasks: assoc; Check: not IsArm64
Source: "{#PngThumbnailSource}"; DestDir: "{app}\shell"; DestName: "{#PngThumbnailFileName}"; Flags: onlyifdoesntexist uninsrestartdelete; Tasks: assoc; Check: not IsArm64
Source: "{#TiffThumbnailSource}"; DestDir: "{app}\shell"; DestName: "{#TiffThumbnailFileName}"; Flags: onlyifdoesntexist uninsrestartdelete; Tasks: assoc; Check: not IsArm64
Source: "{#ExtendedThumbnailSource}"; DestDir: "{app}\shell"; DestName: "{#ExtendedThumbnailFileName}"; Flags: onlyifdoesntexist uninsrestartdelete; Tasks: assoc; Check: not IsArm64
Source: "{#StageDir}\Yaiv.Gpr.exe"; DestDir: "{app}\shell"; Flags: ignoreversion uninsrestartdelete; Tasks: assoc; Check: not IsArm64
Source: "{#StageDir}\Yaiv.Svg.exe"; DestDir: "{app}\shell"; Flags: ignoreversion uninsrestartdelete; Tasks: assoc; Check: not IsArm64
Source: "{#StageDir}\Yaiv.Vector.exe"; DestDir: "{app}\shell"; Flags: ignoreversion uninsrestartdelete; Tasks: assoc; Check: not IsArm64
Source: "{#PhotoshopThumbnailSource}"; DestDir: "{app}\shell"; DestName: "{#PhotoshopThumbnailFileName}"; Flags: onlyifdoesntexist uninsrestartdelete; Tasks: assoc; Check: not IsArm64
#sub InstallFormatIcon
#if FormatKey(FormatIndex) != "SVGZ"
Source: "format-icons\{#FormatIcon(FormatIndex)}.ico"; DestDir: "{app}\format-icons"; Flags: ignoreversion; Tasks: assoc
#endif
#endsub
#for {FormatIndex = 0; FormatIndex < DimOf(Formats); FormatIndex++} InstallFormatIcon

[Icons]
Name: "{group}\盯帧"; Filename: "{app}\{#MyAppExe}"; WorkingDir: "{app}"
Name: "{autodesktop}\盯帧"; Filename: "{app}\{#MyAppExe}"; WorkingDir: "{app}"; Tasks: desktopicon

[Registry]
Root: HKA; Subkey: "Software\Microsoft\Windows\CurrentVersion\App Paths\Yaiv.exe"; ValueType: string; ValueData: "{app}\Yaiv.exe"; Tasks: assoc; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Microsoft\Windows\CurrentVersion\App Paths\Yaiv.exe"; ValueType: string; ValueName: "Path"; ValueData: "{app}"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Applications\Yaiv.exe"; ValueType: string; ValueName: "FriendlyAppName"; ValueData: "盯帧"; Tasks: assoc; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\Applications\Yaiv.exe\DefaultIcon"; ValueType: string; ValueData: "{app}\Yaiv.exe,0"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Applications\Yaiv.exe\shell\open\command"; ValueType: string; ValueData: """{app}\Yaiv.exe"" ""%1"""; Tasks: assoc
; Existing Windows default choices can still point to this class after an upgrade.
Root: HKA; Subkey: "Software\Classes\Yaiv.Image"; ValueType: string; ValueData: "盯帧 图像"; Tasks: assoc; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\Yaiv.Image\DefaultIcon"; ValueType: string; ValueData: "{app}\Yaiv.exe,0"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Yaiv.Image\shell\open\command"; ValueType: string; ValueData: """{app}\Yaiv.exe"" ""%1"""; Tasks: assoc
Root: HKA; Subkey: "Software\YetAnotherImageViewer"; Tasks: assoc; Flags: uninsdeletekeyifempty
Root: HKA; Subkey: "Software\YetAnotherImageViewer\Capabilities"; ValueType: string; ValueName: "ApplicationName"; ValueData: "盯帧"; Tasks: assoc; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\YetAnotherImageViewer\Capabilities"; ValueType: string; ValueName: "ApplicationDescription"; ValueData: "极速、全格式、真 HDR Windows 11 看图软件"; Tasks: assoc
Root: HKA; Subkey: "Software\RegisteredApplications"; ValueType: string; ValueName: "YetAnotherImageViewer"; ValueData: "Software\YetAnotherImageViewer\Capabilities"; Tasks: assoc; Flags: uninsdeletevalue

#sub RegisterExt
#expr Extension = Copy(RemainingExtensions, 1, Pos(" ", RemainingExtensions) - 1)
Root: HKA; Subkey: "Software\Classes\Applications\Yaiv.exe\SupportedTypes"; ValueType: string; ValueName: "{#Extension}"; ValueData: ""; Tasks: assoc
Root: HKA; Subkey: "Software\YetAnotherImageViewer\Capabilities\FileAssociations"; ValueType: string; ValueName: "{#Extension}"; ValueData: "{#FormatProgId(FormatIndex)}"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\{#Extension}\OpenWithProgids"; ValueType: none; ValueName: "Yaiv.Image"; Tasks: assoc; Flags: deletevalue
Root: HKA; Subkey: "Software\Classes\{#Extension}\OpenWithProgids"; ValueType: string; ValueName: "{#FormatProgId(FormatIndex)}"; ValueData: ""; Tasks: assoc; Flags: uninsdeletevalue uninsdeletekeyifempty
#endsub
#sub RegisterFormat
Root: HKA; Subkey: "Software\Classes\{#FormatProgId(FormatIndex)}"; ValueType: string; ValueData: "{cm:AssociatedImageType,{#FormatName(FormatIndex)}}"; Tasks: assoc; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\{#FormatProgId(FormatIndex)}\DefaultIcon"; ValueType: string; ValueData: """{app}\format-icons\{#FormatIcon(FormatIndex)}.ico"",0"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\{#FormatProgId(FormatIndex)}\shell\open\command"; ValueType: string; ValueData: """{app}\Yaiv.exe"" ""%1"""; Tasks: assoc
#for {RemainingExtensions = Copy(Formats[FormatIndex], Pos("|", Formats[FormatIndex]) + 1, Len(Formats[FormatIndex])) + " "; Len(RemainingExtensions) > 0; RemainingExtensions = Copy(RemainingExtensions, Pos(" ", RemainingExtensions) + 1, Len(RemainingExtensions))} RegisterExt
#endsub
#for {FormatIndex = 0; FormatIndex < DimOf(Formats); FormatIndex++} RegisterFormat

; Comic archives only. General-purpose archives keep their existing handlers.
Root: HKA; Subkey: "Software\Classes\Applications\Yaiv.exe\SupportedTypes"; ValueType: string; ValueName: ".cbz"; ValueData: ""; Tasks: assoc
Root: HKA; Subkey: "Software\YetAnotherImageViewer\Capabilities\FileAssociations"; ValueType: string; ValueName: ".cbz"; ValueData: "Yaiv.Comic.CBZ"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.cbz\OpenWithProgids"; ValueType: string; ValueName: "Yaiv.Comic.CBZ"; ValueData: ""; Tasks: assoc; Flags: uninsdeletevalue uninsdeletekeyifempty
Root: HKA; Subkey: "Software\Classes\Yaiv.Comic.CBZ"; ValueType: string; ValueData: "{cm:AssociatedImageType,CBZ}"; Tasks: assoc; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\Yaiv.Comic.CBZ\DefaultIcon"; ValueType: string; ValueData: """{app}\{#MyAppExe}"",0"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Yaiv.Comic.CBZ\shell\open\command"; ValueType: string; ValueData: """{app}\Yaiv.exe"" ""%1"""; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Applications\Yaiv.exe\SupportedTypes"; ValueType: string; ValueName: ".cbr"; ValueData: ""; Tasks: assoc
Root: HKA; Subkey: "Software\YetAnotherImageViewer\Capabilities\FileAssociations"; ValueType: string; ValueName: ".cbr"; ValueData: "Yaiv.Comic.CBR"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.cbr\OpenWithProgids"; ValueType: string; ValueName: "Yaiv.Comic.CBR"; ValueData: ""; Tasks: assoc; Flags: uninsdeletevalue uninsdeletekeyifempty
Root: HKA; Subkey: "Software\Classes\Yaiv.Comic.CBR"; ValueType: string; ValueData: "{cm:AssociatedImageType,CBR}"; Tasks: assoc; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\Yaiv.Comic.CBR\DefaultIcon"; ValueType: string; ValueData: """{app}\{#MyAppExe}"",0"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Yaiv.Comic.CBR\shell\open\command"; ValueType: string; ValueData: """{app}\Yaiv.exe"" ""%1"""; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Applications\Yaiv.exe\SupportedTypes"; ValueType: string; ValueName: ".cb7"; ValueData: ""; Tasks: assoc
Root: HKA; Subkey: "Software\YetAnotherImageViewer\Capabilities\FileAssociations"; ValueType: string; ValueName: ".cb7"; ValueData: "Yaiv.Comic.CB7"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.cb7\OpenWithProgids"; ValueType: string; ValueName: "Yaiv.Comic.CB7"; ValueData: ""; Tasks: assoc; Flags: uninsdeletevalue uninsdeletekeyifempty
Root: HKA; Subkey: "Software\Classes\Yaiv.Comic.CB7"; ValueType: string; ValueData: "{cm:AssociatedImageType,CB7}"; Tasks: assoc; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\Yaiv.Comic.CB7\DefaultIcon"; ValueType: string; ValueData: """{app}\{#MyAppExe}"",0"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Yaiv.Comic.CB7\shell\open\command"; ValueType: string; ValueData: """{app}\Yaiv.exe"" ""%1"""; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Applications\Yaiv.exe\SupportedTypes"; ValueType: string; ValueName: ".cbt"; ValueData: ""; Tasks: assoc
Root: HKA; Subkey: "Software\YetAnotherImageViewer\Capabilities\FileAssociations"; ValueType: string; ValueName: ".cbt"; ValueData: "Yaiv.Comic.CBT"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\.cbt\OpenWithProgids"; ValueType: string; ValueName: "Yaiv.Comic.CBT"; ValueData: ""; Tasks: assoc; Flags: uninsdeletevalue uninsdeletekeyifempty
Root: HKA; Subkey: "Software\Classes\Yaiv.Comic.CBT"; ValueType: string; ValueData: "{cm:AssociatedImageType,CBT}"; Tasks: assoc; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\Yaiv.Comic.CBT\DefaultIcon"; ValueType: string; ValueData: """{app}\{#MyAppExe}"",0"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Yaiv.Comic.CBT\shell\open\command"; ValueType: string; ValueData: """{app}\Yaiv.exe"" ""%1"""; Tasks: assoc

; Attach handlers to Yaiv's own ProgIDs. ARM64 Explorer keeps the Windows handler.
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#JpegThumbnailClsid}}"; ValueType: string; ValueData: "Yaiv JPEG Thumbnail Provider"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#JpegThumbnailClsid}}\InprocServer32"; ValueType: string; ValueData: "{app}\shell\{#JpegThumbnailFileName}"; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#JpegThumbnailClsid}}\InprocServer32"; ValueType: string; ValueName: "ThreadingModel"; ValueData: "Apartment"; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\Yaiv.Image.JPEG\ShellEx\{{{#ThumbnailProviderIid}}"; ValueType: string; ValueData: "{{{#JpegThumbnailClsid}}"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64

#sub RegisterAstroRawThumbnail
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#AstroRawClsid(AstroRawIndex)}}"; ValueType: string; ValueData: "Yaiv Astronomy and RAW Thumbnail Provider"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#AstroRawClsid(AstroRawIndex)}}\InprocServer32"; ValueType: string; ValueData: "{app}\shell\{#AstroRawThumbnailFileName}"; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#AstroRawClsid(AstroRawIndex)}}\InprocServer32"; ValueType: string; ValueName: "ThreadingModel"; ValueData: "Apartment"; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\{#AstroRawProgId(AstroRawIndex)}\ShellEx\{{{#ThumbnailProviderIid}}"; ValueType: string; ValueData: "{{{#AstroRawClsid(AstroRawIndex)}}"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64
#endsub
#for {AstroRawIndex = 0; AstroRawIndex < DimOf(AstroRawTypes); AstroRawIndex++} RegisterAstroRawThumbnail

#sub RegisterAvifWebpThumbnail
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#AvifWebpClsid(AvifWebpIndex)}}"; ValueType: string; ValueData: "Yaiv AVIF and WebP Thumbnail Provider"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#AvifWebpClsid(AvifWebpIndex)}}\InprocServer32"; ValueType: string; ValueData: "{app}\shell\{#AvifWebpThumbnailFileName}"; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#AvifWebpClsid(AvifWebpIndex)}}\InprocServer32"; ValueType: string; ValueName: "ThreadingModel"; ValueData: "Apartment"; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\{#AvifWebpProgId(AvifWebpIndex)}\ShellEx\{{{#ThumbnailProviderIid}}"; ValueType: string; ValueData: "{{{#AvifWebpClsid(AvifWebpIndex)}}"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64
#endsub
#for {AvifWebpIndex = 0; AvifWebpIndex < DimOf(AvifWebpTypes); AvifWebpIndex++} RegisterAvifWebpThumbnail

Root: HKA; Subkey: "Software\Classes\CLSID\{{{#PngThumbnailClsid}}"; ValueType: string; ValueData: "Yaiv PNG Thumbnail Provider"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#PngThumbnailClsid}}\InprocServer32"; ValueType: string; ValueData: "{app}\shell\{#PngThumbnailFileName}"; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#PngThumbnailClsid}}\InprocServer32"; ValueType: string; ValueName: "ThreadingModel"; ValueData: "Apartment"; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\Yaiv.Image.PNG\ShellEx\{{{#ThumbnailProviderIid}}"; ValueType: string; ValueData: "{{{#PngThumbnailClsid}}"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64

Root: HKA; Subkey: "Software\Classes\CLSID\{{{#TiffThumbnailClsid}}"; ValueType: string; ValueData: "Yaiv TIFF Thumbnail Provider"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#TiffThumbnailClsid}}\InprocServer32"; ValueType: string; ValueData: "{app}\shell\{#TiffThumbnailFileName}"; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#TiffThumbnailClsid}}\InprocServer32"; ValueType: string; ValueName: "ThreadingModel"; ValueData: "Apartment"; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\Yaiv.Image.TIFF\ShellEx\{{{#ThumbnailProviderIid}}"; ValueType: string; ValueData: "{{{#TiffThumbnailClsid}}"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64

#sub RegisterPhotoshopThumbnail
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#PhotoshopClsid(PhotoshopIndex)}}"; ValueType: string; ValueData: "Yaiv Photoshop Thumbnail Provider"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#PhotoshopClsid(PhotoshopIndex)}}\InprocServer32"; ValueType: string; ValueData: "{app}\shell\{#PhotoshopThumbnailFileName}"; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#PhotoshopClsid(PhotoshopIndex)}}\InprocServer32"; ValueType: string; ValueName: "ThreadingModel"; ValueData: "Apartment"; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\{#PhotoshopProgId(PhotoshopIndex)}\ShellEx\{{{#ThumbnailProviderIid}}"; ValueType: string; ValueData: "{{{#PhotoshopClsid(PhotoshopIndex)}}"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64
#endsub
#for {PhotoshopIndex = 0; PhotoshopIndex < DimOf(PhotoshopTypes); PhotoshopIndex++} RegisterPhotoshopThumbnail

#sub RegisterExtendedThumbnail
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#ExtendedClsid(ExtendedIndex)}}"; ValueType: string; ValueData: "Yaiv Extended Thumbnail Provider"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#ExtendedClsid(ExtendedIndex)}}\InprocServer32"; ValueType: string; ValueData: "{app}\shell\{#ExtendedThumbnailFileName}"; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\CLSID\{{{#ExtendedClsid(ExtendedIndex)}}\InprocServer32"; ValueType: string; ValueName: "ThreadingModel"; ValueData: "Apartment"; Tasks: assoc; Check: not IsArm64
Root: HKA; Subkey: "Software\Classes\{#ExtendedProgId(ExtendedIndex)}\ShellEx\{{{#ThumbnailProviderIid}}"; ValueType: string; ValueData: "{{{#ExtendedClsid(ExtendedIndex)}}"; Flags: uninsdeletekey; Tasks: assoc; Check: not IsArm64
#endsub
#for {ExtendedIndex = 0; ExtendedIndex < DimOf(ExtendedTypes); ExtendedIndex++} RegisterExtendedThumbnail

[Run]
Filename: "{app}\{#MyAppExe}"; Description: "{cm:LaunchProgram,盯帧}"; WorkingDir: "{app}"; Flags: nowait postinstall skipifsilent; Check: not NeedsDotNet10Runtime

[Code]
const
  DotNetX64Key = 'SOFTWARE\dotnet\Setup\InstalledVersions\x64';
  RuntimeName = 'dotnet-runtime-10-win-x64.exe';

var
  RuntimeNeedsRestart: Boolean;

function HasDotNet10In(const SharedDir: String): Boolean;
var
  FindRec: TFindRec;
  RuntimeDir: String;
begin
  Result := False;
  if FindFirst(SharedDir + '\10.*', FindRec) then
  begin
    try
      repeat
        RuntimeDir := AddBackslash(SharedDir) + FindRec.Name + '\';
        if ((FindRec.Attributes and FILE_ATTRIBUTE_DIRECTORY) <> 0) and
           (Pos('10.0.', FindRec.Name) = 1) and
           (StrToIntDef(Copy(FindRec.Name, 6, Length(FindRec.Name)), -1) >= 0) and
           FileExists(RuntimeDir + 'coreclr.dll') and
           FileExists(RuntimeDir + 'hostpolicy.dll') and
           FileExists(RuntimeDir + 'System.Private.CoreLib.dll') and
           FileExists(RuntimeDir + 'Microsoft.NETCore.App.deps.json') then
        begin
          Result := True;
          Exit;
        end;
      until not FindNext(FindRec);
    finally
      FindClose(FindRec);
    end;
  end;
end;

function NeedsDotNet10Runtime(): Boolean;
var
  InstallLocation: String;
begin
  Result := False;
  { A removed runtime can leave version names behind. Only trust files in x64 locations. }
  if RegQueryStringValue(HKLM32, DotNetX64Key, 'InstallLocation', InstallLocation) and
     (InstallLocation <> '') then
    if HasDotNet10In(AddBackslash(InstallLocation) + 'shared\Microsoft.NETCore.App') then
      Exit;

  if HasDotNet10In(ExpandConstant('{commonpf64}\dotnet\x64\shared\Microsoft.NETCore.App')) then
    Exit;
  if not IsArm64 then
    if HasDotNet10In(ExpandConstant('{commonpf64}\dotnet\shared\Microsoft.NETCore.App')) then
      Exit;
  Result := True;
end;

function InstallDotNet10(): String;
var
  Code: Integer;
  RuntimePath: String;
  Started: Boolean;
begin
  Result := '';
  if not NeedsDotNet10Runtime then
    Exit;

  Log(CustomMessage('InstallingDotNet10'));
  try
    ExtractTemporaryFile(RuntimeName);
    RuntimePath := ExpandConstant('{tmp}\') + RuntimeName;
    if IsAdmin or WizardSilent then
      Started := Exec(RuntimePath, '/install /quiet /norestart', '', SW_HIDE, ewWaitUntilTerminated, Code)
    else
      Started := ShellExec('runas', RuntimePath, '/install /quiet /norestart', '', SW_HIDE, ewWaitUntilTerminated, Code);
    Log(Format('The .NET 10 x64 runtime installer returned %d (started=%d).', [Code, Ord(Started)]));
    if not Started or ((Code <> 0) and (Code <> 3010) and (Code <> 1641)) then
      Result := FmtMessage(CustomMessage('DotNet10InstallFailed'), [IntToStr(Code)])
    else if NeedsDotNet10Runtime then
      Result := FmtMessage(CustomMessage('DotNet10RuntimeMissing'), [IntToStr(Code)])
    else
      RuntimeNeedsRestart := (Code = 3010) or (Code = 1641);
  except
    Result := FmtMessage(CustomMessage('DotNet10InstallFailed'), [GetExceptionMessage]);
  end;
end;

function InitializeSetup(): Boolean;
var
  RuntimeError: String;
begin
  Result := True;
  if WizardSilent then
  begin
    RuntimeError := InstallDotNet10();
    Result := RuntimeError = '';
    if not Result then
      Log(RuntimeError);
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Result := '';
  if not WizardSilent then
    Result := InstallDotNet10();
end;

function NeedRestart(): Boolean;
begin
  Result := RuntimeNeedsRestart;
end;
