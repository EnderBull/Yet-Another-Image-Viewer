// SPDX-License-Identifier: GPL-3.0-or-later
// Never invoke the former uninstaller for a move within one scope.
// Its AppId, ProgIDs and shared owner are also used by the replacement.
const
  ViewerKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{8C9E5A34-5D4F-4E9B-9A2E-7C6B4D1E9F20}_is1';
  Inventory = 'Yaiv.Files.sha256';
  PersonalInventory = 'Yaiv.Personal.sha256';

var
  OldFolder, OldUninstaller, OldExeHash, OldDataHash, OldInventoryHash: String;
  OldFiles, NewFiles: TArrayOfString;
  MoveIncomplete: Boolean;

function IncludeLocalFiles(): Boolean;
begin
  Result := PersonalThumbnails and WizardIsTaskSelected('assoc');
end;

function InstalledInventoryHash(Param: String): String;
begin
  if IncludeLocalFiles then Result := '{#GetSHA256OfFile(PersonalManifest)}'
  else Result := '{#GetSHA256OfFile(ViewerManifest)}';
end;

function DriveKind(Root: String): Cardinal;
  external 'GetDriveTypeW@kernel32.dll stdcall';
function VolumeName(Root, Buffer: String; Size: Cardinal): Boolean;
  external 'GetVolumeNameForVolumeMountPointW@kernel32.dll stdcall';

function LocalVolume(const Path: String): String;
var
  Root: String;
begin
  Root := Copy(Path, 1, 3);
  SetLength(Result, 64);
  if (DriveKind(Root) <> 3) or not VolumeName(Root, Result, 64) then Result := ''
  else SetLength(Result, Pos(#0, Result) - 1);
end;

function Disjoint(const A, B: String): Boolean;
var
  Volume: String;
begin
  Result := False;
  Volume := LocalVolume(A);
  if (Volume = '') or (LocalVolume(B) = '') then Exit;
  if CompareText(Volume, LocalVolume(B)) = 0 then
    Result := (CompareText(Copy(A, 1, 3), Copy(B, 1, 3)) = 0) and not Overlap(A, B)
  else Result := True;
end;

function PlainFolder(const Path: String): Boolean;
begin
  Result := IsPlainPath(Path) and (LocalVolume(Path) <> '') and
    Disjoint(Path, SharedDir) and
    Disjoint(Path, ExpandConstant('{localappdata}\YetAnotherImageViewer')) and
    Disjoint(Path, ExpandConstant('{win}'));
end;

function ViewerValue(Root: Cardinal; const Name: String): String;
begin
  if not RegQueryStringValue(Root, ViewerKey, Name, Result) then Result := '';
end;

function ScopeFolder(Root: Cardinal): String;
begin
  Result := RemoveBackslashUnlessRoot(ViewerValue(Root, 'InstallLocation'));
end;

function CheckDirectory(const Folder: String): String;
var
  Other, Previous: String;
begin
  Result := CustomMessage('UnsafeDestination');
  if not PlainFolder(Folder) then Exit;
  if IsAdminInstallMode then Other := ScopeFolder(HKCU64)
  else Other := ScopeFolder(HKLM64);
  if (Other <> '') and not Disjoint(Folder, Other) then Exit;
  if Migrating and not Disjoint(Folder, ExpandConstant('{param:YAIVPREVIOUS|}')) then Exit;
  if (ExpandConstant('{param:YAIVSETTINGS|}') <> '') and
    not Disjoint(Folder, ExpandConstant('{param:YAIVSETTINGS|}')) then Exit;
  Previous := ScopeFolder(ViewerScope);
  if CompareText(Previous, Folder) <> 0 then
  begin
    if (Previous <> '') and not Disjoint(Folder, Previous) then Exit;
    if FileExists(Folder + '\Yaiv.exe') or FileExists(Folder + '\unins000.dat') then Exit;
  end;
  Result := '';
end;

function NextButtonClick(CurPageID: Integer): Boolean;
var
  Problem: String;
begin
  Result := True;
  if CurPageID <> wpSelectDir then Exit;
  Problem := CheckDirectory(WizardDirValue);
  Result := Problem = '';
  if not Result and not WizardSilent then MsgBox(Problem, mbError, MB_OK);
end;

#include "retire-files.iss"

{ In-place upgrades keep the old, content-named thumbnail DLLs because
  Explorer may still have them loaded. The latest personal manifest only
  lists the current generation. Do not enumerate or adopt arbitrary files. }
function IncludePreviousProviders(const Folder: String; var Files: TArrayOfString): Boolean;
var
  Known: TArrayOfString;
  I, N: Integer;
  Path, Name, Digest, Suffix: String;
  Local: Boolean;
  Listed: TStringList;
begin
  Result := True;
  if IsAdminInstallMode then Exit;
  Listed := TStringList.Create;
  try
    Local := False;
    for I := 0 to GetArrayLength(Files) - 1 do
    begin
      Name := Copy(Files[I], 66, Length(Files[I]));
      if Pos('shell\Yaiv.', Name) = 1 then Local := True;
      Listed.Add(Name);
    end;
    if not Local then Exit;
    Path := ExpandConstant('{tmp}\') + KnownTable;
    if not FileExists(Path) then ExtractTemporaryFile(KnownTable);
    Result := LoadInventory(Path, KnownHash, Known);
    if not Result then Exit;
    for I := 0 to GetArrayLength(Known) - 1 do
    begin
      Name := Copy(Known[I], 66, Length(Known[I]));
      if (Pos('shell\Yaiv.', Name) <> 1) or (Listed.IndexOf(Name) >= 0) then Continue;
      Digest := Copy(Known[I], 1, 64);
      Suffix := 'Thumbnail-' + Lowercase(Copy(Digest, 1, 16)) + '.dll';
      if (ExtractFileDir(Name) <> 'shell') or (Length(Name) <= Length(Suffix)) or
         (Pos(Suffix, Name) <> Length(Name) - Length(Suffix) + 1) then Continue;
      if not CheckedFile(Folder + '\' + Name, Digest) then Continue;
      N := GetArrayLength(Files);
      SetArrayLength(Files, N + 1);
      Files[N] := Known[I];
      Listed.Add(Name);
    end;
  finally
    Listed.Free;
  end;
end;

function ReadUninstaller(const Folder: String; var ProgramPath: String): Boolean;
var
  Name, Data: String;
  Header: AnsiString;
begin
  Result := False;
  ProgramPath := RemoveQuotes(ViewerValue(ViewerScope, 'UninstallString'));
  Name := ExtractFileName(ProgramPath);
  Data := ChangeFileExt(ProgramPath, '.dat');
  if (CompareText(Folder, ScopeFolder(ViewerScope)) <> 0) or
    (CompareText(Folder, ViewerValue(ViewerScope, 'Inno Setup: App Path')) <> 0) or
    (CompareText(Folder, ExtractFileDir(ProgramPath)) <> 0) or
    (CompareText(Name, Format('unins%.3d.exe', [StrToIntDef(Copy(Name, 6, 3), -1)])) <> 0) or
    not IsPlainPath(ProgramPath) or not IsPlainPath(Data) or not FileExists(ProgramPath) then Exit;
  Result := LoadStringFromFile(Data, Header) and (Length(Header) >= 448) and
    (Copy(Header, 1, 35) = 'Inno Setup Uninstall Log (b) 64-bit') and
    (Copy(Header, 65, 38) = '{8C9E5A34-5D4F-4E9B-9A2E-7C6B4D1E9F20}') and
    (((Ord(Header[333]) and $80) <> 0) = IsAdminInstallMode);
end;

function PrepareMove(): String;
var
  Previous, Folder, Path, Version: String;
  I: Integer;
begin
  OldFolder := '';
  Folder := WizardDirValue;
  Result := CheckDirectory(Folder);
  if Result <> '' then Exit;
  Previous := ScopeFolder(ViewerScope);
  if CompareText(Previous, Folder) = 0 then
  begin
    { Never adopt a user's pre-existing file as our first inventory. }
    Path := Folder + '\' + Inventory;
    if DirExists(Path) or (FileExists(Path) and
      (not RegQueryStringValue(ViewerScope, 'Software\YetAnotherImageViewer\Installation',
        'YaivManifest', OldInventoryHash) or not CheckedFile(Path, OldInventoryHash))) then
      Result := CustomMessage('DestinationConflict');
    Exit;
  end;

  { Check the first installation too. Inventory is not listed in itself. }
  Result := CustomMessage('DestinationConflict');
  if FileExists(Folder + '\' + Inventory) or DirExists(Folder + '\' + Inventory) or
     not IsPlainPath(Folder + '\' + Inventory) then Exit;
  if IncludeLocalFiles then Path := PersonalInventory else Path := Inventory;
  if not FileExists(ExpandConstant('{tmp}\') + Path) then ExtractTemporaryFile(Path);
  if not LoadInventory(ExpandConstant('{tmp}\') + Path, InstalledInventoryHash(''), NewFiles) then Exit;
  for I := 0 to GetArrayLength(NewFiles) - 1 do
  begin
    Path := Folder + '\' + Copy(NewFiles[I], 66, Length(NewFiles[I]));
    if not IsPlainPath(Path) or FileExists(Path) or DirExists(Path) then Exit;
  end;
  if Previous = '' then begin Result := ''; Exit; end;
  Result := CustomMessage('MoveCheck');
  if not WizardIsTaskSelected('assoc') or IsArm64 or not PlainFolder(Previous) or
     not ReadUninstaller(Previous, OldUninstaller) or
     not GetVersionNumbersString(Previous + '\Yaiv.exe', Version) or
     (CompareBuildVersions(Version, ViewerValue(ViewerScope, 'DisplayVersion')) <> 0) or
     (CompareBuildVersions(Version, '{#MyAppVersion}') > 0) then Exit;
  if not RegQueryStringValue(ViewerScope, 'Software\YetAnotherImageViewer\Installation',
    'YaivManifest', OldInventoryHash) then OldInventoryHash := '';
  if OldInventoryHash <> '' then
  begin
    if not LoadInventory(Previous + '\' + Inventory, OldInventoryHash, OldFiles) then Exit;
    { An administrator must not use paths supplied by HKCU as a deletion list. }
    if IsAdmin and not IsAdminInstallMode then
    begin
      if not SelectOldFiles(Previous, OldFiles) then Exit;
    end
    else if not IncludePreviousProviders(Previous, OldFiles) then Exit;
  end
  else if not SelectOldFiles(Previous, OldFiles) then Exit;
  if not PayloadIntact(Previous, OldFiles) then Exit;
  OldExeHash := GetSHA256OfFile(OldUninstaller);
  OldDataHash := GetSHA256OfFile(ChangeFileExt(OldUninstaller, '.dat'));
  OldFolder := Previous;
  Log('Verified previous viewer at ' + OldFolder);
  Result := '';
end;

procedure RegisterExtraCloseApplicationsResources();
begin
  if OldFolder <> '' then RegisterExtraCloseApplicationsResource(False, OldFolder + '\Yaiv.exe');
end;

function OpenCommandMatches(const Prog, Folder: String): Boolean;
var
  Cmd: String;
begin
  Result := RegQueryStringValue(ViewerScope, 'Software\Classes\' + Prog +
    '\shell\open\command', '', Cmd) and (CompareText(Cmd, '"' + Folder + '\Yaiv.exe" "%1"') = 0);
end;

function CanRetire(const Folder: String): Boolean;
var
  ProgramPath, Prog, Key: String;
  Exts: TArrayOfString;
  I: Integer;
begin
  Result := False;
  if not RegQueryStringValue(ViewerScope, 'Software\YetAnotherImageViewer\Installation',
    'YaivManifest', ProgramPath) or (CompareText(ProgramPath, InstalledInventoryHash('')) <> 0) then Exit;
  if not MigrationReady or not PlainFolder(Folder) or not PlainFolder(OldFolder) or
    not Disjoint(Folder, OldFolder) or not ReadUninstaller(Folder, ProgramPath) or
    not CheckedFile(OldUninstaller, OldExeHash) or
    not CheckedFile(ChangeFileExt(OldUninstaller, '.dat'), OldDataHash) or
    not CheckedFile(Folder + '\' + Inventory, InstalledInventoryHash('')) or
    not OpenCommandMatches('Applications\Yaiv.exe', Folder) or
    not OpenCommandMatches('Yaiv.Image', Folder) then Exit;
  Key := 'Software\YetAnotherImageViewer\Capabilities\FileAssociations';
  if not RegGetValueNames(ViewerScope, Key, Exts) or (GetArrayLength(Exts) = 0) then Exit;
  for I := 0 to GetArrayLength(Exts) - 1 do
    if not RegQueryStringValue(ViewerScope, Key, Exts[I], Prog) or
      not OpenCommandMatches(Prog, Folder) then Exit;
  for I := 0 to GetArrayLength(NewFiles) - 1 do
    if not CheckedFile(Folder + '\' + Copy(NewFiles[I], 66, Length(NewFiles[I])),
      Copy(NewFiles[I], 1, 64)) then Exit;
  Result := True;
end;

procedure FinishMove();
var
  Leftovers: Boolean;
begin
  if OldFolder = '' then Exit;
  MoveIncomplete := True;
  try
    if CanRetire(ExpandConstant('{app}')) and
      RetirePayload(OldFolder, OldUninstaller, OldExeHash, OldDataHash, OldInventoryHash,
        OldFiles, Leftovers) then MoveIncomplete := Leftovers;
  except
    MoveIncomplete := True;
    Log(GetExceptionMessage);
  end;
  if MoveIncomplete then
    SuppressibleMsgBox(FmtMessage(CustomMessage('MovePartial'), [OldFolder]), mbInformation, MB_OK, IDOK)
  else Log('Viewer relocation completed.');
end;
