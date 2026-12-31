// SPDX-License-Identifier: GPL-3.0-or-later
// Keep the verified file objects open until the personal uninstall entry is
// removed. A failed handoff cancels every pending disposition before close.
type
  TReservedFile = record
    Handle: THandle;
    Name: String;
    Marked: Boolean;
  end;
  TRemovedValue = record
    Key, Name, Value: String;
  end;

var
  ReservedFiles: array of TReservedFile;
  RemovedValues: array of TRemovedValue;
  RollbackIncomplete, BusyFiles: Boolean;

function OpenOldFile(Path: String; Access, Share, Security, Creation, Flags, Template: Cardinal): THandle;
  external 'CreateFileW@kernel32.dll stdcall';
function FinalFileName(Handle: THandle; Buffer: String; Count, Flags: Cardinal): Cardinal;
  external 'GetFinalPathNameByHandleW@kernel32.dll stdcall';
function OldFileSize(Handle: THandle; var Size: Int64): Boolean;
  external 'GetFileSizeEx@kernel32.dll stdcall';
function ReadOldFile(Handle: THandle; Buffer: AnsiString; Count: Cardinal;
  var BytesRead: Cardinal; Overlapped: Cardinal): Boolean;
  external 'ReadFile@kernel32.dll stdcall';
function FileDisposition(Handle: THandle; InfoClass: Cardinal; var Flag: Byte; Size: Cardinal): Boolean;
  external 'SetFileInformationByHandle@kernel32.dll stdcall';
function CloseOldFile(Handle: THandle): Boolean;
  external 'CloseHandle@kernel32.dll stdcall';
function DeletePersonalEntry(Root: Cardinal; Key: String; View, Reserved: Cardinal): Integer;
  external 'RegDeleteKeyExW@advapi32.dll stdcall';

function HandleMatches(Handle: THandle; const Path, Digest: String): Boolean;
var
  Actual: String;
  Data: AnsiString;
  Size: Int64;
  N: Cardinal;
begin
  Result := False;
  SetLength(Actual, 1024);
  N := FinalFileName(Handle, Actual, Length(Actual), 0);
  if (N = 0) or (N >= Length(Actual)) then Exit;
  SetLength(Actual, N);
  if (CompareText(Actual, '\\?\' + Path) <> 0) or
    not OldFileSize(Handle, Size) or (Size < 0) or (Size > 134217728) then Exit;
  SetLength(Data, Size);
  if (Size > 0) and (not ReadOldFile(Handle, Data, Length(Data), N, 0) or (N <> Size)) then Exit;
  Result := CompareText(GetSHA256OfString(Data), Digest) = 0;
end;

function ReserveFile(const Path, Digest: String; OptionalShell: Boolean; var Leftovers: Boolean): Boolean;
var
  Handle: THandle;
  I, Error: Integer;
begin
  Result := False;
  if not IsPlainPath(Path) or (Length(Digest) <> 64) then Exit;
  { GENERIC_READ | DELETE, FILE_SHARE_READ, OPEN_EXISTING, OPEN_REPARSE_POINT }
  Handle := OpenOldFile(Path, $80010000, 1, 0, 3, $00200000, 0);
  if Handle = THandle(-1) then
  begin
    Error := DLLGetLastError;
    Log(Format('Cannot reserve previous file %s (%d).', [Path, Error]));
    BusyFiles := (Error = 32) or (Error = 33) or (Error = 5);
    if BusyFiles and OptionalShell then
    begin
      Leftovers := True;
      BusyFiles := False;
      Result := True;
    end;
    Exit;
  end;
  try
    if not HandleMatches(Handle, Path, Digest) then
    begin
      Log('File identity or digest changed: ' + Path);
      Exit;
    end;
    I := GetArrayLength(ReservedFiles);
    SetArrayLength(ReservedFiles, I + 1);
    ReservedFiles[I].Name := Path;
    ReservedFiles[I].Marked := False;
    ReservedFiles[I].Handle := Handle;
    Result := True;
  finally
    if not Result then CloseOldFile(Handle);
  end;
end;

procedure CloseReservations(Committed: Boolean);
var
  I: Integer;
  Flag: Byte;
  Parent: String;
begin
  Flag := 0;
  for I := GetArrayLength(ReservedFiles) - 1 downto 0 do
  begin
    if not Committed and ReservedFiles[I].Marked then
      if not FileDisposition(ReservedFiles[I].Handle, 4, Flag, 1) then RollbackIncomplete := True;
    CloseOldFile(ReservedFiles[I].Handle);
  end;
  if Committed then
    for I := 0 to GetArrayLength(ReservedFiles) - 1 do
    begin
      Parent := ExtractFileDir(ReservedFiles[I].Name);
      while Length(Parent) > Length(LegacyDir) do
      begin
        if not IsPlainPath(Parent) or not RemoveDir(Parent) then Break;
        Parent := ExtractFileDir(Parent);
      end;
    end;
  SetArrayLength(ReservedFiles, 0);
end;

function ReservePersonal(var Leftovers: Boolean): Boolean;
var
  I: Integer;
  Name: String;
begin
  Result := False;
  BusyFiles := False;
  Leftovers := False;
  if not ReserveFile(LegacyProgram, LegacyDigest, False, Leftovers) or
     not ReserveFile(ChangeFileExt(LegacyProgram, '.dat'), LegacyLogDigest, False, Leftovers) then Exit;
  if LegacyList <> '' then
    if not ReserveFile(LegacyDir + '\Yaiv.Files.sha256', LegacyList, False, Leftovers) then Exit;
  for I := 0 to GetArrayLength(LegacyFiles) - 1 do
  begin
    Name := Copy(LegacyFiles[I], 66, Length(LegacyFiles[I]));
    if not ReserveFile(LegacyDir + '\' + Name, Copy(LegacyFiles[I], 1, 64),
      Pos('shell\', Lowercase(Name)) = 1, Leftovers) then Exit;
  end;
  Result := True;
end;

function MarkReserved(var Leftovers: Boolean): Boolean;
var
  I: Integer;
  Flag: Byte;
begin
  Result := False;
  Flag := 1;
  for I := 0 to GetArrayLength(ReservedFiles) - 1 do
  begin
    if FileDisposition(ReservedFiles[I].Handle, 4, Flag, 1) then
      ReservedFiles[I].Marked := True
    else if CompareText(ExtractFileDir(ReservedFiles[I].Name), LegacyDir + '\shell') = 0 then
      Leftovers := True
    else
    begin
      BusyFiles := True;
      Log('Could not mark old file for removal: ' + ReservedFiles[I].Name);
      Exit;
    end;
  end;
  Result := True;
end;

function QueryValueType(Root: Cardinal; Key, Name: String; Flags: Cardinal;
  var Kind: Cardinal; Data, Size: Cardinal): Integer;
  external 'RegGetValueW@advapi32.dll stdcall';

procedure RecordRemoval(const Key, Name, Value: String);
var
  I: Integer;
  Kind: Cardinal;
begin
  { The installer only owns REG_SZ values. Leave different value types alone. }
  if (QueryValueType($80000001, Key, Name, $10010002, Kind, 0, 0) <> 0) or
    (Kind <> 1) then Exit;
  I := GetArrayLength(RemovedValues);
  SetArrayLength(RemovedValues, I + 1);
  RemovedValues[I].Key := Key;
  RemovedValues[I].Name := Name;
  RemovedValues[I].Value := Value;
  if not RegDeleteValue(HKCU64, Key, Name) then
  begin
    SetArrayLength(RemovedValues, I);
    RaiseException('Cannot remove a personal registration.');
  end;
end;

procedure RestoreRegistrations();
var
  I: Integer;
  Key, Name, Value: String;
begin
  for I := GetArrayLength(RemovedValues) - 1 downto 0 do
  begin
    Key := RemovedValues[I].Key;
    Name := RemovedValues[I].Name;
    Value := RemovedValues[I].Value;
    { Do not clobber a value another application has set meanwhile. }
    if RegValueExists(HKCU64, Key, Name) then
    begin
      if ReadValue(HKCU64, Key, Name) <> Value then RollbackIncomplete := True;
    end
    else if not RegWriteStringValue(HKCU64, Key, Name, Value) then RollbackIncomplete := True;
  end;
  if GetArrayLength(RemovedValues) > 0 then
  begin
    AssociationsChanged($08000000, 0, 0, 0);
    Log('Personal registration rollback attempted.');
  end;
  SetArrayLength(RemovedValues, 0);
end;

function RetryBusy(Attempt: Integer): Boolean;
begin
  Result := False;
  if RollbackIncomplete then Exit;
  if Attempt < 4 then
  begin
    Log('Retrying personal migration after a file lock.');
    Sleep(350);
    Result := True;
  end
  else if not WizardSilent then
    Result := SuppressibleMsgBox(CustomMessage('MigrationBusy'), mbError,
      MB_RETRYCANCEL, IDCANCEL) = IDRETRY;
end;
