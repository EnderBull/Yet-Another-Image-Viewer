; SPDX-License-Identifier: GPL-3.0-or-later
; Embedded, non-resident, elevated installer. No user-selectable destinations.
[Setup]
AppId=Yaiv.SharedThumbnails.1
AppName=盯帧缩略图组件
AppVersion={#MyAppVersion}
DefaultDirName={commonpf64}\YetAnotherImageViewer.Shell
UsePreviousAppDir=no
DisableDirPage=yes
DisableProgramGroupPage=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.22000
CreateUninstallRegKey=no
Uninstallable=not ReusePayload
CloseApplications=no
ChangesAssociations=yes
SolidCompression=yes
Compression=lzma2/fast
OutputDir={#OutputDir}
OutputBaseFilename=Yaiv.ShellSetup
SetupIconFile=..\src\Yaiv.App\Assets\app-icon.ico

[Files]
#include "thumbnail-files.iss"

[Registry]
#include "thumbnail-classes.iss"
Root: HKLM64; Subkey: "{#SharedKey}"; ValueType: string; ValueName: "Version"; ValueData: "{#MyAppVersion}"; Flags: uninsdeletekey; Check: not ReusePayload
Root: HKLM64; Subkey: "{#SharedKey}"; ValueType: string; ValueName: "Build"; ValueData: "{#BuildId}"; Check: not ReusePayload

[Code]
#include "thumbnail-state.iss"

var
  Reusing: Boolean;
  Owner: String;
  LockHandle: THandle;

function CreateMutex(Attributes: Integer; Own: Boolean; Name: String): THandle;
  external 'CreateMutexW@kernel32.dll stdcall';

function BeginChange(const Operation: String): Boolean;
var
  I: Integer;
begin
  Result := False;
  Owner := ExpandConstant('{param:' + Operation + '|}');
  if Length(Owner) <> 64 then Exit;
  for I := 1 to Length(Owner) do
    if Pos(Owner[I], '0123456789abcdefABCDEF') = 0 then Exit;
  LockHandle := CreateMutex(0, False, 'Global\Yaiv.SharedThumbnails.Change.1');
  Result := (LockHandle <> 0) and (DLLGetLastError <> 183);
end;

function ReusePayload(): Boolean;
begin
  Result := Reusing;
end;

function InitializeSetup(): Boolean;
var
  OldVersion: String;
  Ordering: Integer;
begin
  Result := BeginChange('JOIN');
  if not Result then Exit;
  if RegQueryStringValue(HKLM64, SharedKey, 'Version', OldVersion) then
  begin
    Ordering := CompareBuildVersions(OldVersion, '{#MyAppVersion}');
    Reusing := CanReuse(OldVersion);
    { Never roll back a newer installation, even when it needs repair. }
    if (Ordering > 0) and not Reusing then Result := False;
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Result := '';
  if CompareText(ExpandConstant('{app}'), SharedDir) <> 0 then
    Result := 'Unexpected component folder.';
end;

procedure CurStepChanged(Step: TSetupStep);
begin
  if Step <> ssPostInstall then Exit;
  if not ValidMachineInstall then RaiseException('Thumbnail registration failed.');
  if not RegWriteStringValue(HKLM64, OwnersKey, Owner, '{#MyAppVersion}') then
    RaiseException('Could not record the thumbnail consumer.');
end;

{ An older all-users viewer may have appended uninsdeletekey for the same
  classes to its own uninstall log. Restore missing entries for survivors. }
function RestoreMissingClasses(): Boolean;
var
  Ids: TArrayOfString;
  I: Integer;
  Build, Name, Key, Server: String;
begin
  Result := False;
  if not RegQueryStringValue(HKLM64, SharedKey, 'Build', Build) or
     not RegGetValueNames(HKLM64, SharedKey + '\Servers', Ids) then Exit;
  for I := 0 to GetArrayLength(Ids) - 1 do
  begin
    Key := ServerKey(Ids[I]);
    if not RegValueExists(HKLM64, Key, '') then
    begin
      if not RegQueryStringValue(HKLM64, SharedKey + '\Servers', Ids[I], Name) or
         (ExtractFileName(Name) <> Name) then Exit;
      Server := SharedDir + '\' + Build + '\' + Name;
      if not FileExists(Server) or not RegWriteStringValue(HKLM64, Key, '', Server) or
         not RegWriteStringValue(HKLM64, Key, 'ThreadingModel', 'Apartment') then Exit;
    end;
  end;
  Result := ValidMachineInstall;
end;

function InitializeUninstall(): Boolean;
var
  Owners: TArrayOfString;
begin
  Result := False;
  if not BeginChange('RELEASE') then Exit;
  if not RegValueExists(HKLM64, OwnersKey, Owner) or
     not RegGetValueNames(HKLM64, OwnersKey, Owners) then Exit;
  { A migration may only release a personal reference, never the final
    consumer. Check this under the same mutex as the release. }
  if ExpandConstant('{param:MIGRATION|0}') = '1' then
    if (Owner = GetSHA256OfString('Yaiv.AllUsers')) or
      not RegValueExists(HKLM64, OwnersKey, GetSHA256OfString('Yaiv.AllUsers')) or
      (GetArrayLength(Owners) < 2) then Exit;
  if GetArrayLength(Owners) > 1 then
  begin
    { A release is complete once the parent's token has gone. The rest of
      this uninstaller must not run while any other consumer remains. }
    if RestoreMissingClasses then RegDeleteValue(HKLM64, OwnersKey, Owner);
    Exit;
  end;
  Result := GetArrayLength(Owners) = 1;
end;
