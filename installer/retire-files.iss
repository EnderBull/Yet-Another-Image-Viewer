// SPDX-License-Identifier: GPL-3.0-or-later
// Both installers receive the same pinned table of published payloads.
// A local uninstall log is evidence of identity, never executable input.
const
  KnownTable = 'Yaiv.Known.sha256';
  KnownHash = '{#GetSHA256OfFile(KnownManifest)}';

function CheckedFile(const Path, Digest: String): Boolean;
begin
  Result := (Length(Digest) = 64) and IsPlainPath(Path) and FileExists(Path) and
    (CompareText(GetSHA256OfFile(Path), Digest) = 0);
end;

function LoadInventory(const Path, Digest: String; var Rows: TArrayOfString): Boolean;
var
  I: Integer;
  Name: String;
  HasViewer: Boolean;
begin
  Result := False;
  if not CheckedFile(Path, Digest) or not LoadStringsFromFile(Path, Rows) or
    not CheckedFile(Path, Digest) then Exit;
  HasViewer := False;
  for I := 0 to GetArrayLength(Rows) - 1 do
  begin
    if Pos('|', Rows[I]) <> 65 then Exit;
    Name := Copy(Rows[I], 66, Length(Rows[I]));
    if (Name = '') or (Pos('..', Name) > 0) or (Pos(':', Name) > 0) or
      (Pos('/', Name) > 0) or (Name[1] = '\') then Exit;
    if Name = 'Yaiv.exe' then HasViewer := True;
  end;
  Result := HasViewer;
end;

function SelectOldFiles(const Folder: String; var Files: TArrayOfString): Boolean;
var
  All: TArrayOfString;
  Path, Name, Digest: String;
  I, Count: Integer;
  HasExe, HasDll: Boolean;
  Seen, Allowed: TStringList;
begin
  Result := False;
  Path := ExpandConstant('{tmp}\') + KnownTable;
  if not FileExists(Path) then ExtractTemporaryFile(KnownTable);
  if not LoadInventory(Path, KnownHash, All) then Exit;
  HasExe := False;
  HasDll := False;
  Count := 0;
  SetArrayLength(Files, GetArrayLength(All));
  Seen := TStringList.Create;
  Allowed := TStringList.Create;
  try
    for I := 0 to GetArrayLength(All) - 1 do Allowed.Add(Uppercase(All[I]));
    for I := 0 to GetArrayLength(All) - 1 do
    begin
      Name := Copy(All[I], 66, Length(All[I]));
      Path := Folder + '\' + Name;
      if (Seen.IndexOf(Name) < 0) and FileExists(Path) then
      begin
        if not IsPlainPath(Path) then Exit;
        Seen.Add(Name);
        Digest := GetSHA256OfFile(Path);
        if Allowed.IndexOf(Uppercase(Digest + '|' + Name)) >= 0 then
        begin
          Files[Count] := Digest + '|' + Name;
          Count := Count + 1;
          if Name = 'Yaiv.exe' then HasExe := True;
          if Name = 'Yaiv.dll' then HasDll := True;
        end;
      end;
    end;
  finally
    Allowed.Free;
    Seen.Free;
  end;
  SetArrayLength(Files, Count);
  Result := HasExe and HasDll;
end;

function RetireFile(const Folder, Path, Digest: String): Boolean;
var
  Parent: String;
begin
  Result := True;
  if not FileExists(Path) then Exit;
  Result := (CompareText(Copy(Path, 1, Length(Folder)+1), Folder + '\') = 0) and
    CheckedFile(Path, Digest) and DeleteFile(Path);
  if not Result then begin Log('Kept previous file: ' + Path); Exit; end;
  Parent := ExtractFileDir(Path);
  while Length(Parent) > Length(Folder) do
  begin
    if not IsPlainPath(Parent) or not RemoveDir(Parent) then Break;
    Parent := ExtractFileDir(Parent);
  end;
end;

function PayloadIntact(const Folder: String; const Files: TArrayOfString): Boolean;
var
  I: Integer;
  Name: String;
  HasExe, HasDll: Boolean;
begin
  Result := False;
  HasExe := False;
  HasDll := False;
  for I := 0 to GetArrayLength(Files) - 1 do
  begin
    Name := Copy(Files[I], 66, Length(Files[I]));
    if FileExists(Folder + '\' + Name) then
    begin
      if not CheckedFile(Folder + '\' + Name, Copy(Files[I], 1, 64)) then Exit;
      if Name = 'Yaiv.exe' then HasExe := True;
      if Name = 'Yaiv.dll' then HasDll := True;
    end;
  end;
  Result := HasExe and HasDll;
end;

function RetirePayload(const Folder, Uninstaller, ExeDigest, DataDigest, ListDigest: String;
  const Files: TArrayOfString; var Leftovers: Boolean): Boolean;
var
  Data, Path, Name, ProgramPath: String;
  I: Integer;
begin
  Result := False;
  Leftovers := False;
  ProgramPath := Folder + '\Yaiv.exe';
  Data := ChangeFileExt(Uninstaller, '.dat');
  if not PayloadIntact(Folder, Files) or not CheckedFile(Uninstaller, ExeDigest) or
    not CheckedFile(Data, DataDigest) then Exit;
  { If the viewer is locked, preserve the entire old installation. Only
    retire the old uninstall pair after removing the verified program. }
  for I := 0 to GetArrayLength(Files) - 1 do
    if Copy(Files[I], 66, Length(Files[I])) = 'Yaiv.exe' then
      if not RetireFile(Folder, ProgramPath, Copy(Files[I], 1, 64)) then Exit;
  if FileExists(ProgramPath) then Exit;
  for I := 0 to GetArrayLength(Files) - 1 do
  begin
    Name := Copy(Files[I], 66, Length(Files[I]));
    if Name <> 'Yaiv.exe' then
    begin
      Path := Folder + '\' + Name;
      if not RetireFile(Folder, Path, Copy(Files[I], 1, 64)) then Leftovers := True;
    end;
  end;
  if ListDigest <> '' then
    if not RetireFile(Folder, Folder + '\Yaiv.Files.sha256', ListDigest) then Leftovers := True;
  if not RetireFile(Folder, Uninstaller, ExeDigest) or
    not RetireFile(Folder, Data, DataDigest) then Exit;
  if IsPlainPath(Folder) then RemoveDir(Folder);
  if DirExists(Folder) then Log('Old directory retained (unowned or busy files): ' + Folder);
  Result := True;
end;
