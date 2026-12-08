// SPDX-License-Identifier: GPL-3.0-or-later
#define MyAppName "盯帧 (Yet Another Image Viewer)"
#define MyAppExe "Yaiv.exe"
#define PublisherUrl "https://github.com/EnderBull/Yet-Another-Image-Viewer"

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

[Icons]
Name: "{group}\盯帧"; Filename: "{app}\{#MyAppExe}"; WorkingDir: "{app}"
Name: "{autodesktop}\盯帧"; Filename: "{app}\{#MyAppExe}"; WorkingDir: "{app}"; Tasks: desktopicon

[Registry]
Root: HKA; Subkey: "Software\Microsoft\Windows\CurrentVersion\App Paths\Yaiv.exe"; ValueType: string; ValueData: "{app}\Yaiv.exe"; Tasks: assoc; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Microsoft\Windows\CurrentVersion\App Paths\Yaiv.exe"; ValueType: string; ValueName: "Path"; ValueData: "{app}"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Applications\Yaiv.exe"; ValueType: string; ValueName: "FriendlyAppName"; ValueData: "盯帧"; Tasks: assoc; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\Applications\Yaiv.exe\DefaultIcon"; ValueType: string; ValueData: "{app}\Yaiv.exe,0"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Applications\Yaiv.exe\shell\open\command"; ValueType: string; ValueData: """{app}\Yaiv.exe"" ""%1"""; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Yaiv.Image"; ValueType: string; ValueData: "盯帧 图像"; Tasks: assoc; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\Yaiv.Image\DefaultIcon"; ValueType: string; ValueData: "{app}\Yaiv.exe,0"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\Yaiv.Image\shell\open\command"; ValueType: string; ValueData: """{app}\Yaiv.exe"" ""%1"""; Tasks: assoc
Root: HKA; Subkey: "Software\YetAnotherImageViewer"; Tasks: assoc; Flags: uninsdeletekeyifempty
Root: HKA; Subkey: "Software\YetAnotherImageViewer\Capabilities"; ValueType: string; ValueName: "ApplicationName"; ValueData: "盯帧"; Tasks: assoc; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\YetAnotherImageViewer\Capabilities"; ValueType: string; ValueName: "ApplicationDescription"; ValueData: "极速、全格式、真 HDR Windows 11 看图软件"; Tasks: assoc
Root: HKA; Subkey: "Software\RegisteredApplications"; ValueType: string; ValueName: "YetAnotherImageViewer"; ValueData: "Software\YetAnotherImageViewer\Capabilities"; Tasks: assoc; Flags: uninsdeletevalue

; Keep this list in sync with src/Yaiv.Core/src/extension_filter.cpp.
#dim Extensions[39] { \
  ".jpg", ".jpeg", ".jpe", ".jfif", ".png", ".apng", ".webp", ".bmp", ".dib", ".gif", ".tif", ".tiff", ".ico", ".jxr", ".wdp", ".hdp", \
  ".dng", ".arw", ".nef", ".cr2", ".cr3", ".orf", ".rw2", ".raf", ".pef", ".srw", ".3fr", ".iiq", ".svg", ".jxl", ".avif", ".heic", ".heif", ".hif", \
  ".fit", ".fits", ".fts", ".psd", ".psb" }
#define Index
#sub RegisterExt
Root: HKA; Subkey: "Software\Classes\Applications\Yaiv.exe\SupportedTypes"; ValueType: string; ValueName: "{#Extensions[Index]}"; ValueData: ""; Tasks: assoc
Root: HKA; Subkey: "Software\YetAnotherImageViewer\Capabilities\FileAssociations"; ValueType: string; ValueName: "{#Extensions[Index]}"; ValueData: "Yaiv.Image"; Tasks: assoc
Root: HKA; Subkey: "Software\Classes\{#Extensions[Index]}\OpenWithProgids"; ValueType: string; ValueName: "Yaiv.Image"; ValueData: ""; Tasks: assoc; Flags: uninsdeletevalue uninsdeletekeyifempty
#endsub
#for {Index = 0; Index < DimOf(Extensions); Index++} RegisterExt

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
begin
  Result := False;
  if FindFirst(SharedDir + '\10.*', FindRec) then
  begin
    try
      repeat
        if ((FindRec.Attributes and FILE_ATTRIBUTE_DIRECTORY) <> 0) and
           FileExists(SharedDir + '\' + FindRec.Name + '\coreclr.dll') then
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
  Names: TArrayOfString;
  Index: Integer;
  InstallLocation: String;
begin
  Result := False;
  if RegGetValueNames(HKLM32, DotNetX64Key + '\sharedfx\Microsoft.NETCore.App', Names) then
    for Index := 0 to GetArrayLength(Names) - 1 do
      if Copy(Names[Index], 1, 3) = '10.' then
        Exit;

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
