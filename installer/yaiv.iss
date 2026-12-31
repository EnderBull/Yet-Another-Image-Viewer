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

#define SharedKey "Software\YetAnotherImageViewer\SharedThumbnails"
#ifdef SharedThumbnailSetup
#define ProviderRoot "HKLM64"
#define ProviderDir "{app}\" + BuildId
#define ProviderCheck "Check: not ReusePayload"
#include "shared-thumbnails.iss"
#else
#define ProviderRoot "HKCU64"
#define ProviderDir "{app}\shell"
#define ProviderCheck "Tasks: assoc; Check: PersonalThumbnails"
[Setup]
DisableFinishedPage=yes
AppId={{8C9E5A34-5D4F-4E9B-9A2E-7C6B4D1E9F20}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName=盯帧 {#MyAppVersion}
AppPublisher=Yet Another Image Viewer Contributors
AppPublisherURL={#PublisherUrl}
DefaultDirName={autopf}\YetAnotherImageViewer
SetupMutex=Global\Yaiv.Viewer.Setup.1
DisableDirPage=no
UsePreviousAppDir=yes
DefaultGroupName=盯帧
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=commandline
UsePreviousPrivileges=no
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
chinesesimplified.RegisterAssociations=注册图片打开方式和盯帧缩略图
english.DesktopShortcut=Create a desktop shortcut
english.RegisterAssociations=Register Open with and Yaiv thumbnails
chinesesimplified.AssociatedImageType=%1 图像
english.AssociatedImageType=%1 image
english.InstallingDotNet10=Installing .NET 10 x64 Runtime...
english.DotNet10InstallFailed=Unable to install the .NET 10 x64 Runtime (code %1).
english.DotNet10RuntimeMissing=The .NET 10 x64 Runtime was still missing after installation (code %1).

chinesesimplified.ThumbnailLimited=盯帧主程序已安装。共享缩略图组件未能安装或更新，资源管理器中部分图片可能只显示图标。可重新运行安装程序并允许管理员授权。
english.ThumbnailLimited=Yaiv is installed. Shared thumbnail support could not be installed or updated. Some images may show only icons. Run Setup again and approve elevation to retry.
chinesesimplified.ThumbnailRetained=未能释放共享缩略图组件，本次保留其安装记录。
english.ThumbnailRetained=The shared thumbnail components could not be released. Their installation record was kept.
chinesesimplified.MigrationCheck=迁移个人版需要注册图片打开方式和盯帧缩略图。请选择此任务，并确保新版安装目录与旧版分开。
english.MigrationCheck=To migrate, select Open with and Yaiv thumbnails and use a separate installation directory.

chinesesimplified.UnsafeDestination=请在本地固定磁盘选择独立的程序文件夹。请避开系统、设置、共享组件和其他安装目录，迁移时也不能选择原目录的上级或子目录。
english.UnsafeDestination=Choose a separate folder on a local fixed drive. Avoid system, settings, shared component and other installation directories, including their parents and subfolders.
chinesesimplified.DestinationConflict=所选文件夹已有同名文件。为避免覆盖，请返回并选择一个空文件夹。
english.DestinationConflict=The selected folder contains a conflicting file. Go back and choose an empty folder.
chinesesimplified.MoveCheck=无法安全迁移。请勾选注册图片打开方式和缩略图，选择空的新目录，并确认原安装和卸载文件完整。也可以返回原路径就地升级。
english.MoveCheck=To relocate, select Open with and thumbnails, choose an empty destination and check that the previous installation is intact. You can also upgrade in place.
chinesesimplified.MovePartial=新版已安装。迁移检查未通过，或部分旧文件被占用或已修改，已保留相关文件。请勿运行旧卸载程序。原目录为 %1
english.MovePartial=The new viewer is installed. Checks failed or some old files were locked or modified. Retained files are in %1. Do not run the old uninstaller.

chinesesimplified.SharedRepair=同时安装或修复系统级缩略图组件（管理员授权，仅在个人版缩略图异常时选择）
english.SharedRepair=Install or repair system thumbnails too (administrator access, only for missing thumbnails)
chinesesimplified.LegacyShell=此电脑还有旧版全用户安装。请先升级全用户版，再修复系统级缩略图。个人版仍保留当前用户组件。
english.LegacyShell=Upgrade the existing all-users installation before repairing system thumbnails. Per-user components were kept.

[Tasks]
Name: "desktopicon"; Description: "{cm:DesktopShortcut}"; Flags: unchecked
Name: "assoc"; Description: "{cm:RegisterAssociations}"; Flags: checkablealone

Name: "assoc\shared"; Description: "{cm:SharedRepair}"; Flags: unchecked dontinheritcheck checkedonce; Check: PersonalThumbnails

[Files]
#include "thumbnail-files.iss"
Source: "{#DotNetRuntimeInstaller}"; DestName: "dotnet-runtime-10-win-x64.exe"; Flags: dontcopy
Source: "{#StageDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "..\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SharedInstaller}"; DestName: "Yaiv.ShellSetup.exe"; Flags: dontcopy
Source: "{#ViewerManifest}"; DestDir: "{app}"; Flags: ignoreversion; Check: not IncludeLocalFiles
Source: "{#PersonalManifest}"; DestDir: "{app}"; DestName: "Yaiv.Files.sha256"; Flags: ignoreversion; Check: IncludeLocalFiles
Source: "{#PersonalManifest}"; Flags: dontcopy
Source: "{#ViewerManifest}"; Flags: dontcopy
Source: "{#KnownManifest}"; Flags: dontcopy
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
Root: HKA; Subkey: "Software\YetAnotherImageViewer\Installation"; ValueType: string; ValueName: "YaivManifest"; ValueData: "{code:InstalledInventoryHash}"; Flags: uninsdeletekey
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

; TypeOverlay is applied by Explorer, not burned into the cached thumbnail.
; Keep the resource IDs in sync with Yaiv.Native.rc. Never modify Adobe's ProgIDs.
Root: HKA; Subkey: "Software\Classes\Yaiv.Image.PSD"; ValueType: string; ValueName: "TypeOverlay"; ValueData: """{app}\Yaiv.Native.dll"",-201"; Tasks: assoc; Flags: uninsdeletevalue
Root: HKA; Subkey: "Software\Classes\Yaiv.Image.PSB"; ValueType: string; ValueName: "TypeOverlay"; ValueData: """{app}\Yaiv.Native.dll"",-202"; Tasks: assoc; Flags: uninsdeletevalue
Root: HKA; Subkey: "Software\Classes\Yaiv.Image.AI"; ValueType: string; ValueName: "TypeOverlay"; ValueData: """{app}\Yaiv.Native.dll"",-203"; Tasks: assoc; Flags: uninsdeletevalue
Root: HKA; Subkey: "Software\Classes\Yaiv.Image.EPS"; ValueType: string; ValueName: "TypeOverlay"; ValueData: """{app}\Yaiv.Native.dll"",-204"; Tasks: assoc; Flags: uninsdeletevalue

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

#include "thumbnail-classes.iss"

[Code]
const
  DotNetX64Key = 'SOFTWARE\dotnet\Setup\InstalledVersions\x64';
  RuntimeName = 'dotnet-runtime-10-win-x64.exe';

var
  RuntimeNeedsRestart: Boolean;

  MigrationReady: Boolean;

#include "migration-paths.iss"

function Migrating(): Boolean;
begin
  Result := IsAdminInstallMode and (ExpandConstant('{param:YAIVPREVIOUS|}') <> '');
end;

function PersonalThumbnails(): Boolean;
begin
  Result := not IsAdminInstallMode and not IsArm64;
end;

#include "thumbnail-client.iss"

function GetCustomSetupExitCode(): Integer;
begin
  Result := 0;
  if Migrating and not MigrationReady then Result := 20;
  if MoveIncomplete then Result := 23;
end;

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
  Result := PrepareMove;
  if Result <> '' then Exit;
  if Migrating and (not WizardIsTaskSelected('assoc') or IsArm64 or
     not IsPlainPath(WizardDirValue) or Overlap(WizardDirValue, ExpandConstant('{param:YAIVPREVIOUS|}'))) then
  begin
    Result := CustomMessage('MigrationCheck');
    Exit;
  end;
  if not WizardSilent then
    Result := InstallDotNet10();
end;

function NeedRestart(): Boolean;
begin
  Result := RuntimeNeedsRestart;
end;
#endif
