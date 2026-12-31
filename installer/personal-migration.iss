// SPDX-License-Identifier: GPL-3.0-or-later
// Run in the original user's scope, never in the elevated viewer setup.
// Only retire validated published files. Never execute a personal uninstaller.
#include "migration-paths.iss"
#include "retire-files.iss"

const
  CapRoot = 'Software\YetAnotherImageViewer\Capabilities';
  InstallKey = 'Software\YetAnotherImageViewer\Installation';
  AppPathKey = 'Software\Microsoft\Windows\CurrentVersion\App Paths\Yaiv.exe';
  Capabilities = 'Software\YetAnotherImageViewer\Capabilities\FileAssociations';
  SharedRoot = 'Software\YetAnotherImageViewer\SharedThumbnails';
  Classes = 'Software\Classes\';
  ThumbIID = '{E357FCCD-A995-4576-B01F-234630154E96}';

var
  LegacyDir, LegacyProgram, LegacyDigest, LegacyLogDigest: String;
  LegacyFiles: TArrayOfString;
  LegacyList: String;
  Extensions, ProgIds, Defaults, Choices, Servers: TArrayOfString;

function QueryAssociation(Flags, Kind: Cardinal; Ext: String; Extra: Integer;
  Buffer: String; var Size: Cardinal): Integer;
  external 'AssocQueryStringW@shlwapi.dll stdcall';

procedure AssociationsChanged(Event, Flags, Item1, Item2: Integer);
  external 'SHChangeNotify@shell32.dll stdcall';

function Association(const Ext: String; Kind: Cardinal): String;
var
  N: Cardinal;
begin
  N := 2048;
  SetLength(Result, N);
  if QueryAssociation(0, Kind, Ext, 0, Result, N) = 0 then
    SetLength(Result, N - 1)
  else Result := '';
end;

function ReadValue(Root: Cardinal; const Key, Name: String): String;
begin
  if not RegQueryStringValue(Root, Key, Name, Result) then Result := '';
end;

function UserChoice(const Ext: String): String;
begin
  Result := ReadValue(HKCU64, 'Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\' +
    Ext + '\UserChoice', 'ProgId');
end;

function SettingsPath(): String;
begin
  Result := ExpandConstant('{localappdata}\YetAnotherImageViewer');
end;

function DetectPersonal(): Boolean;
var
  Folder, ProgramPath, Name, Data, Version, Installed: String;
  Header: AnsiString;
  OldVersion, NewVersion: Int64;
begin
  Result := False;
  Folder := RemoveBackslashUnlessRoot(ReadValue(HKCU64, AppUninstallKey, 'InstallLocation'));
  ProgramPath := RemoveQuotes(ReadValue(HKCU64, AppUninstallKey, 'UninstallString'));
  Name := ExtractFileName(ProgramPath);
  Data := ChangeFileExt(ProgramPath, '.dat');
  if not IsPlainPath(Folder) or not IsPlainPath(ProgramPath) or not IsPlainPath(Data) or
    Overlap(Folder, SettingsPath) or
    Overlap(Folder, ExpandConstant('{commonpf64}\YetAnotherImageViewer.Shell')) or
    (CompareText(Folder, ReadValue(HKCU64, AppUninstallKey, 'Inno Setup: App Path')) <> 0) or
    (CompareText(Folder, ExtractFileDir(ProgramPath)) <> 0) or
    (CompareText(Name, Format('unins%.3d.exe', [StrToIntDef(Copy(Name, 6, 3), -1)])) <> 0) or
    not FileExists(ProgramPath) or not FileExists(Folder + '\Yaiv.dll') then Exit;
  { Inno 6 x64 uninstall log (b) has a 64-byte signature followed by
    AppId. Flags at offset 332 distinguish per-user and machine installs
    independently of whether the old installer ran as an administrator. }
  if not LoadStringFromFile(Data, Header) or (Length(Header) < 448) or
    (Copy(Header, 1, 35) <> 'Inno Setup Uninstall Log (b) 64-bit') or
    (Copy(Header, 65, 38) <> '{8C9E5A34-5D4F-4E9B-9A2E-7C6B4D1E9F20}') or
    ((Ord(Header[333]) and $80) <> 0) then Exit;
  Installed := ReadValue(HKCU64, AppUninstallKey, 'DisplayVersion');
  if Pos('-', Installed) > 0 then Delete(Installed, Pos('-', Installed), Length(Installed));
  if not GetVersionNumbersString(Folder + '\Yaiv.exe', Version) or
    not StrToVersion(Version, OldVersion) or not StrToVersion(Installed, NewVersion) or
    (ComparePackedVersion(OldVersion, NewVersion) <> 0) or
    not StrToVersion('{#ViewerVersion}', NewVersion) or
    (ComparePackedVersion(OldVersion, NewVersion) > 0) then Exit;

  LegacyDir := Folder;
  LegacyProgram := ProgramPath;
  LegacyDigest := GetSHA256OfFile(ProgramPath);
  LegacyLogDigest := GetSHA256OfFile(Data);
  Result := True;
end;

function CaptureAssociations(): Boolean;
var
  I, Count: Integer;
begin
  Result := False;
  if not RegGetValueNames(HKCU64, Capabilities, Extensions) then
    if not RegGetValueNames(HKLM64, Capabilities, Extensions) then SetArrayLength(Extensions, 0);
  Count := GetArrayLength(Extensions);
  SetArrayLength(ProgIds, Count);
  SetArrayLength(Defaults, Count);
  SetArrayLength(Choices, Count);
  for I := 0 to Count - 1 do
  begin
    if (Copy(Extensions[I], 1, 1) <> '.') or (Pos('\', Extensions[I]) <> 0) then Exit;
    ProgIds[I] := ReadValue(HKCU64, Capabilities, Extensions[I]);
    Defaults[I] := Association(Extensions[I], 20);
    Choices[I] := UserChoice(Extensions[I]);
  end;
  Result := True;
end;

function MachineReady(const Folder: String): Boolean;
var
  I: Integer;
  Prog, Command, FileName, SharedDir, Build, Server: String;
begin
  Result := False;
  if not IsPlainPath(Folder) or Overlap(Folder, LegacyDir) or Overlap(Folder, SettingsPath) or
    (ReadValue(HKLM64, AppUninstallKey, 'DisplayVersion') <> '{#MyAppVersion}') or
    not FileExists(Folder + '\Yaiv.exe') or not FileExists(Folder + '\Yaiv.dll') or
    (CompareText(GetSHA256OfFile(Folder + '\Yaiv.exe'), '{#ViewerExeHash}') <> 0) or
    (CompareText(GetSHA256OfFile(Folder + '\Yaiv.dll'), '{#ViewerDllHash}') <> 0) then Exit;
  Command := '"' + Folder + '\Yaiv.exe" "%1"';
  for I := 0 to GetArrayLength(Extensions) - 1 do
  begin
    Prog := ReadValue(HKLM64, Capabilities, Extensions[I]);
    if (Prog = '') or ((ProgIds[I] <> '') and (CompareText(Prog, ProgIds[I]) <> 0)) or
      (CompareText(ReadValue(HKLM64, Classes + Prog + '\shell\open\command', ''), Command) <> 0) then Exit;
  end;
  Build := ReadValue(HKLM64, SharedRoot, 'Build');
  if (Length(Build) <> 16) or not RegGetValueNames(HKLM64, SharedRoot + '\Servers', Servers) or
    (GetArrayLength(Servers) < 40) then Exit;
  SharedDir := ExpandConstant('{commonpf64}\YetAnotherImageViewer.Shell\') + Build + '\';
  for I := 0 to GetArrayLength(Servers) - 1 do
  begin
    FileName := ReadValue(HKLM64, SharedRoot + '\Servers', Servers[I]);
    Server := ReadValue(HKLM64, Classes + 'CLSID\{' + Servers[I] + '}\InprocServer32', '');
    if (ExtractFileName(FileName) <> FileName) or (Pos('Yaiv.', FileName) <> 1) or
      (CompareText(Server, SharedDir + FileName) <> 0) or not FileExists(Server) then Exit;
  end;
  Result := True;
end;

function VerifyHandoff(const Folder: String): Boolean;
var
  I: Integer;
  Key, Prog, Command: String;
begin
  Result := False;
  Command := '"' + Folder + '\Yaiv.exe" "%1"';
  for I := 0 to GetArrayLength(Extensions) - 1 do
  begin
    Prog := ReadValue(HKLM64, Capabilities, Extensions[I]);
    Key := Prog + '\ShellEx\' + ThumbIID;
    if (CompareText(ReadValue(HKCR64, Prog + '\shell\open\command', ''), Command) <> 0) or
      (CompareText(ReadValue(HKCR64, Key, ''), ReadValue(HKLM64, Classes + Key, '')) <> 0) or
      (CompareText(Choices[I], UserChoice(Extensions[I])) <> 0) then Exit;
    if (CompareText(Defaults[I], Prog) = 0) or (CompareText(Defaults[I], 'Yaiv.Image') = 0) or
      (CompareText(Defaults[I], 'Applications\Yaiv.exe') = 0) then
      if (CompareText(Association(Extensions[I], 20), Defaults[I]) <> 0) or
        (CompareText(Association(Extensions[I], 2), Folder + '\Yaiv.exe') <> 0) then Exit;
  end;
  for I := 0 to GetArrayLength(Servers) - 1 do
  begin
    Key := 'CLSID\{' + Servers[I] + '}\InprocServer32';
    if CompareText(ReadValue(HKCR64, Key, ''), ReadValue(HKLM64, Classes + Key, '')) <> 0 then Exit;
  end;
  Result := True;
end;

function PreparePersonal(): Boolean;
begin
  Result := False;
  if not SelectOldFiles(LegacyDir, LegacyFiles) then Exit;
  LegacyList := ReadValue(HKCU64, InstallKey, 'YaivManifest');
  if (LegacyList <> '') and not CheckedFile(LegacyDir + '\Yaiv.Files.sha256', LegacyList) then Exit;
  Result := True;
end;

#include "migration-transaction.iss"

procedure RemoveValue(const Key, Name, Expected: String);
var
  Actual: String;
begin
  if RegQueryStringValue(HKCU64, Key, Name, Actual) and
    (CompareText(Actual, Expected) = 0) then RecordRemoval(Key, Name, Actual);
  RegDeleteKeyIfEmpty(HKCU64, Key);
end;

procedure RemoveOldClass(const Prog: String);
var
  Key, Icon, Id: String;
begin
  Key := Classes + Prog;
  if CompareText(ReadValue(HKCU64, Key + '\shell\open\command', ''),
    '"' + LegacyDir + '\Yaiv.exe" "%1"') <> 0 then Exit;
  if ReadValue(HKLM64, Key + '\shell\open\command', '') = '' then Exit;
  RemoveValue(Key + '\shell\open\command', '', '"' + LegacyDir + '\Yaiv.exe" "%1"');
  RegDeleteKeyIfEmpty(HKCU64, Key + '\shell\open');
  RegDeleteKeyIfEmpty(HKCU64, Key + '\shell');
  Icon := ReadValue(HKCU64, Key + '\DefaultIcon', '');
  if (Pos(Lowercase(LegacyDir + '\'), Lowercase(RemoveQuotes(Icon))) = 1) or
    (Pos(Lowercase('"' + LegacyDir + '\'), Lowercase(Icon)) = 1) then
    RemoveValue(Key + '\DefaultIcon', '', Icon);
  Icon := ReadValue(HKCU64, Key, 'TypeOverlay');
  if Pos(Lowercase('"' + LegacyDir + '\Yaiv.Native.dll",-'), Lowercase(Icon)) = 1 then
    RemoveValue(Key, 'TypeOverlay', Icon);
  Id := ReadValue(HKLM64, Key + '\ShellEx\' + ThumbIID, '');
  if Id <> '' then RemoveValue(Key + '\ShellEx\' + ThumbIID, '', Id);
  RegDeleteKeyIfEmpty(HKCU64, Key + '\ShellEx');
  if Prog = 'Applications\Yaiv.exe' then RemoveValue(Key, 'FriendlyAppName', '盯帧')
  else RemoveValue(Key, '', ReadValue(HKLM64, Key, ''));
end;

procedure RemoveOldRegistrations();
var
  I: Integer;
  Prog, Key, Server, Name: String;
begin
  for I := 0 to GetArrayLength(Extensions) - 1 do
  begin
    Prog := ReadValue(HKLM64, Capabilities, Extensions[I]);
    if (Pos('Yaiv.Image.', Prog) <> 1) and (Pos('Yaiv.Comic.', Prog) <> 1) then Continue;
    RemoveOldClass(Prog);
    RemoveValue(Classes + Extensions[I] + '\OpenWithProgids', Prog, '');
    RemoveValue(Classes + 'Applications\Yaiv.exe\SupportedTypes', Extensions[I], '');
    RemoveValue(Capabilities, Extensions[I], Prog);
  end;
  RemoveOldClass('Applications\Yaiv.exe');
  RemoveOldClass('Yaiv.Image');
  RemoveValue(AppPathKey, '', LegacyDir + '\Yaiv.exe');
  RemoveValue(AppPathKey, 'Path', LegacyDir);
  RemoveValue('Software\RegisteredApplications', 'YetAnotherImageViewer', CapRoot);
  RemoveValue(CapRoot, 'ApplicationDescription', ReadValue(HKLM64, CapRoot, 'ApplicationDescription'));
  RemoveValue(CapRoot, 'ApplicationName', '盯帧');
  for I := 0 to GetArrayLength(Servers) - 1 do
  begin
    Key := Classes + 'CLSID\{' + Servers[I] + '}';
    Server := ReadValue(HKCU64, Key + '\InprocServer32', '');
    Name := ExtractFileName(Server);
    if (CompareText(ExtractFileDir(Server), LegacyDir + '\shell') <> 0) or
       (Pos('Yaiv.', Name) <> 1) or (Pos('Thumbnail-', Name) = 0) or
       (CompareText(ExtractFileExt(Name), '.dll') <> 0) then Continue;
    RemoveValue(Key + '\InprocServer32', '', Server);
    RemoveValue(Key + '\InprocServer32', 'ThreadingModel', 'Apartment');
    RemoveValue(Key, '', ReadValue(HKLM64, Key, ''));
  end;
end;

procedure RemoveOldShortcut(const Link: String);
var
  Shell, Shortcut: Variant;
begin
  if not FileExists(Link) or not IsPlainPath(Link) then Exit;
  try
    Shell := CreateOleObject('WScript.Shell');
    Shortcut := Shell.CreateShortcut(Link);
    if (CompareText(Shortcut.TargetPath, LegacyDir + '\Yaiv.exe') = 0) and
       (Shortcut.Arguments = '') then DeleteFile(Link);
  except
    Log('Could not verify old shortcut: ' + Link);
  end;
end;

function ReleasePersonalOwner(): Boolean;
var
  Token, Owners, MachineToken, Release, Params: String;
  Code: Integer;
begin
  Token := GetSHA256OfString('Yaiv.CurrentUser:' + Lowercase(ExpandConstant('{localappdata}')));
  MachineToken := GetSHA256OfString('Yaiv.AllUsers');
  Owners := SharedRoot + '\Owners';
  Result := RegValueExists(HKLM64, Owners, MachineToken);
  if not Result or not RegValueExists(HKLM64, Owners, Token) then Exit;
  Release := ExpandConstant('{commonpf64}\YetAnotherImageViewer.Shell\unins000.exe');
  if not IsPlainPath(Release) or not FileExists(Release) then begin Result := False; Exit; end;
  Params := '/RELEASE=' + Token + ' /MIGRATION=1 /VERYSILENT /NORESTART /SUPPRESSMSGBOXES';
  if IsAdmin then Exec(Release, Params, '', SW_HIDE, ewWaitUntilTerminated, Code)
  else ShellExec('runas', Release, Params, '', SW_HIDE, ewWaitUntilTerminated, Code);
  Result := RegValueExists(HKLM64, Owners, MachineToken) and not RegValueExists(HKLM64, Owners, Token);
end;

function SamePersonalEntry(): Boolean;
begin
  Result := (CompareText(RemoveQuotes(ReadValue(HKCU64, AppUninstallKey, 'UninstallString')), LegacyProgram) = 0) and
    (CompareText(RemoveBackslashUnlessRoot(ReadValue(HKCU64, AppUninstallKey, 'InstallLocation')), LegacyDir) = 0) and
    (CompareText(ReadValue(HKCU64, AppUninstallKey, 'Inno Setup: App Path'), LegacyDir) = 0);
end;

function PersonalToken(): String;
begin
  Result := GetSHA256OfString('Yaiv.CurrentUser:' + Lowercase(ExpandConstant('{localappdata}')));
end;

function MachineOwnerPresent(): Boolean;
begin
  Result := RegValueExists(HKLM64, SharedRoot + '\Owners', GetSHA256OfString('Yaiv.AllUsers'));
end;

procedure FinishOwnerRelease();
begin
  { Cleanup after commit. A new personal installation owns the token again. }
  if ReadValue(HKCU64, InstallKey, 'PendingRelease') <> PersonalToken then Exit;
  if RegKeyExists(HKCU64, AppUninstallKey) then Exit;
  if MachineOwnerPresent and ReleasePersonalOwner then
  begin
    RegDeleteValue(HKCU64, InstallKey, 'PendingRelease');
    RegDeleteKeyIfEmpty(HKCU64, InstallKey);
  end
  else
    SuppressibleMsgBox(CustomMessage('ReleasePending'), mbInformation, MB_OK, IDOK);
end;

function PersonalFileBusy(): Boolean;
var
  Folder, ProgramPath: String;
  I, Error: Integer;
  Handle: THandle;
  Paths: TArrayOfString;
begin
  Result := False;
  Folder := RemoveBackslashUnlessRoot(ReadValue(HKCU64, AppUninstallKey, 'InstallLocation'));
  ProgramPath := RemoveQuotes(ReadValue(HKCU64, AppUninstallKey, 'UninstallString'));
  if not IsPlainPath(Folder) or (CompareText(ExtractFileDir(ProgramPath), Folder) <> 0) then Exit;
  SetArrayLength(Paths, 4);
  Paths[0] := ProgramPath;
  Paths[1] := ChangeFileExt(ProgramPath, '.dat');
  Paths[2] := Folder + '\Yaiv.exe';
  Paths[3] := Folder + '\Yaiv.dll';
  for I := 0 to 3 do
  begin
    if not IsPlainPath(Paths[I]) then Exit;
    Handle := OpenOldFile(Paths[I], $80000000, 7, 0, 3, $00200000, 0);
    if Handle = THandle(-1) then
    begin
      Error := DLLGetLastError;
      if (Error = 32) or (Error = 33) then begin Result := True; Exit; end;
    end
    else CloseOldFile(Handle);
  end;
end;

function PrepareMigration(): Boolean;
var
  Attempt: Integer;
begin
  Attempt := 0;
  repeat
    Attempt := Attempt + 1;
    try
      Result := DetectPersonal and CaptureAssociations and PreparePersonal;
      if Result then Exit;
    except
      Log(GetExceptionMessage);
      Result := False;
    end;
    { Exclusive locks may prevent even reading the old uninstall log. }
    if not PersonalFileBusy or not RetryBusy(Attempt) then Exit;
    if Attempt >= 4 then Attempt := 0;
  until False;
end;

function TryHandoff(const Folder, Settings, Preferences: String; var Leftovers: Boolean): Boolean;
var
  I: Integer;
  Queued: Boolean;
begin
  Result := False;
  Queued := False;
  BusyFiles := False;
  try
    if not SamePersonalEntry or not MachineOwnerPresent or not MachineReady(Folder) or
      not ReservePersonal(Leftovers) then Exit;
    RemoveOldRegistrations;
    if LegacyList <> '' then RemoveValue(InstallKey, 'YaivManifest', LegacyList);
    AssociationsChanged($08000000, 0, 0, 0);
    for I := 1 to 10 do
    begin
      if VerifyHandoff(Folder) then Break;
      Sleep(200);
    end;
    if not VerifyHandoff(Folder) or not MachineReady(Folder) or
      not SamePersonalEntry or not MachineOwnerPresent or
      ((Settings <> '') and not CheckedFile(SettingsPath + '\settings.json', Settings)) or
      ((Preferences <> '') and not CheckedFile(SettingsPath + '\preferences.json', Preferences)) then Exit;
    if RegValueExists(HKLM64, SharedRoot + '\Owners', PersonalToken) then
    begin
      if not RegWriteStringValue(HKCU64, InstallKey, 'PendingRelease', PersonalToken) then Exit;
      Queued := True;
    end;
    if not MarkReserved(Leftovers) or not SamePersonalEntry or not MachineOwnerPresent then Exit;
    { Atomic commit: the Inno entry has values only. Never recursively
      remove unknown subkeys. HKCU, 64-bit registry view. }
    Result := DeletePersonalEntry($80000001, AppUninstallKey, $0100, 0) = 0;
  finally
    CloseReservations(Result);
    if not Result then
    begin
      if Queued then RegDeleteValue(HKCU64, InstallKey, 'PendingRelease');
      RestoreRegistrations;
      if not SamePersonalEntry then RollbackIncomplete := True;
    end;
  end;
end;

function RemovePersonal(): Boolean;
var
  Folder, Settings, Preferences, Programs, Group: String;
  Leftovers: Boolean;
  Attempt: Integer;
begin
  Result := False;
  Folder := RemoveBackslashUnlessRoot(ReadValue(HKLM64, AppUninstallKey, 'InstallLocation'));
  Settings := SettingsPath + '\settings.json';
  Preferences := SettingsPath + '\preferences.json';
  if FileExists(Settings) then Settings := GetSHA256OfFile(Settings) else Settings := '';
  if FileExists(Preferences) then Preferences := GetSHA256OfFile(Preferences) else Preferences := '';
  Group := ReadValue(HKCU64, AppUninstallKey, 'Inno Setup: Icon Group');
  Programs := ExpandConstant('{userprograms}\');
  Attempt := 0;
  repeat
    Attempt := Attempt + 1;
    if TryHandoff(Folder, Settings, Preferences, Leftovers) then Break;
    if not BusyFiles or not RetryBusy(Attempt) then Exit;
    if Attempt >= 4 then Attempt := 0;
  until False;
  Result := True;
  SetArrayLength(RemovedValues, 0);
  if IsPlainPath(LegacyDir) then RemoveDir(LegacyDir);
  if (Group <> '') and IsPlainPath(Programs + Group) then
    RemoveOldShortcut(Programs + Group + '\盯帧.lnk');
  RemoveOldShortcut(ExpandConstant('{userdesktop}\盯帧.lnk'));
  if Leftovers then SuppressibleMsgBox(CustomMessage('OldFilesKept'), mbInformation, MB_OK, IDOK);
end;
