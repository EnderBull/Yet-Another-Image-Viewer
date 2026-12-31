; SPDX-License-Identifier: GPL-3.0-or-later
; Compile with ISCC /O<test-dir> windows_migration_transaction.iss
; Run YaivMigrationTest.exe /VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG=<file>
; All test files are under Inno's temporary folder. The only registry keys
; touched are unique HKCU test keys. No viewer installation is required.
[Setup]
AppId=Yaiv.Migration.Test
AppName=Yaiv migration regression
AppVersion=1
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
CreateAppDir=no
Uninstallable=no
CreateUninstallRegKey=no
CloseApplications=no
DisableProgramGroupPage=yes
OutputBaseFilename=YaivMigrationTest

[CustomMessages]
MigrationBusy=Test lock

[Code]
var
  LegacyDir, LegacyProgram, LegacyDigest, LegacyLogDigest, LegacyList: String;
  LegacyFiles: TArrayOfString;

#include "..\installer\migration-paths.iss"

function ReadValue(Root: Cardinal; const Key, Name: String): String;
begin
  if not RegQueryStringValue(Root, Key, Name, Result) then Result := '';
end;

procedure AssociationsChanged(Event, Flags, Item1, Item2: Integer);
begin
  { No notification for private test keys. }
end;

#include "..\installer\migration-transaction.iss"

procedure Require(Condition: Boolean; const LabelText: String);
begin
  if not Condition then RaiseException(LabelText);
  Log('Passed: ' + LabelText);
end;

procedure TestMigration();
var
  Key, Child, Viewer, Data, Before: String;
  Lock: THandle;
  Leftovers, Committed: Boolean;
begin
  LegacyDir := ExpandConstant('{tmp}');
  LegacyProgram := LegacyDir + '\unins000.exe';
  Data := ChangeFileExt(LegacyProgram, '.dat');
  Viewer := LegacyDir + '\Yaiv.exe';
  Key := 'Software\YaivMigrationTest-' + GetSHA256OfString(LegacyDir);
  Child := Key + '\keep';
  Require(not RegKeyExists(HKCU64, Key), 'unique fixture');
  Before := 'previous command';
  try
    Require(SaveStringToFile(Viewer, 'viewer'#0'binary', False) and
      SaveStringToFile(LegacyProgram, 'uninstaller', False) and
      SaveStringToFile(Data, 'log', False), 'create test files');
    LegacyDigest := GetSHA256OfFile(LegacyProgram);
    LegacyLogDigest := GetSHA256OfFile(Data);
    SetArrayLength(LegacyFiles, 1);
    LegacyFiles[0] := GetSHA256OfFile(Viewer) + '|Yaiv.exe';
    Require(RegWriteStringValue(HKCU64, Key, 'open', Before) and
      RegWriteStringValue(HKCU64, Child, 'foreign', 'keep'), 'create test registrations');

    Lock := OpenOldFile(Data, $80000000, 1, 0, 3, 0, 0);
    Require(Lock <> THandle(-1), 'hold the old log open');
    try
      Require(not ReservePersonal(Leftovers) and BusyFiles, 'detect a locked log');
    finally
      CloseReservations(False);
      CloseOldFile(Lock);
    end;
    Require(FileExists(Viewer) and FileExists(LegacyProgram) and FileExists(Data),
      'lock failure leaves the entire previous installation intact');

    Committed := False;
    try
      Require(ReservePersonal(Leftovers), 'reserve after lock release');
      RecordRemoval(Key, 'open', Before);
      Require(not RegValueExists(HKCU64, Key, 'open'), 'temporarily remove old command');
      Require(MarkReserved(Leftovers), 'reserve deletion');
      Require(DeletePersonalEntry($80000001, Key, $0100, 0) <> 0,
        'unexpected child key prevents commit');
    finally
      CloseReservations(False);
      RestoreRegistrations;
    end;
    Require(not RollbackIncomplete and (ReadValue(HKCU64, Key, 'open') = Before) and
      (ReadValue(HKCU64, Child, 'foreign') = 'keep'), 'restore only the removed registration');
    Require((GetSHA256OfFile(Viewer) = Copy(LegacyFiles[0], 1, 64)) and
      (GetSHA256OfFile(LegacyProgram) = LegacyDigest) and
      (GetSHA256OfFile(Data) = LegacyLogDigest), 'cancel all file dispositions');

    Require(RegDeleteKeyIncludingSubkeys(HKCU64, Child), 'remove test obstruction');
    try
      Require(ReservePersonal(Leftovers) and MarkReserved(Leftovers), 'retry succeeds');
      Committed := DeletePersonalEntry($80000001, Key, $0100, 0) = 0;
      Require(Committed, 'commit one uninstall entry');
    finally
      CloseReservations(Committed);
    end;
    Require(not FileExists(Viewer) and not FileExists(LegacyProgram) and not FileExists(Data),
      'committed files removed');

    Require(RegWriteStringValue(HKCU64, Key, 'open', Before), 'prepare concurrent change');
    RecordRemoval(Key, 'open', Before);
    Require(RegWriteStringValue(HKCU64, Key, 'open', 'new command'), 'concurrent change');
    RestoreRegistrations;
    Require(RollbackIncomplete and (ReadValue(HKCU64, Key, 'open') = 'new command'),
      'do not overwrite concurrent changes');
  finally
    RegDeleteKeyIncludingSubkeys(HKCU64, Key);
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Result := '';
  try
    TestMigration;
  except
    Result := GetExceptionMessage;
  end;
end;
