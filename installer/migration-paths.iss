// SPDX-License-Identifier: GPL-3.0-or-later
// The launcher and the elevated installer must agree on directory boundaries.
function PathAttributes(Path: String): Cardinal;
  external 'GetFileAttributesW@kernel32.dll stdcall';

function IsPlainPath(Path: String): Boolean;
var
  Attr: Cardinal;
  Part: String;
begin
  Result := False;
  Path := RemoveBackslashUnlessRoot(Path);
  if (Length(Path) <= 3) or (Copy(Path, 2, 2) <> ':\') or
    (Pos('"', Path) <> 0) or (Pos('/', Path) <> 0) or
    (Pos(':', Copy(Path, 3, Length(Path))) <> 0) or
    (CompareText(ExpandFileName(Path), Path) <> 0) then Exit;
  while Length(Path) > 3 do
  begin
    Part := ExtractFileName(Path);
    if (Part = '') or (Part <> Trim(Part)) or (Pos('~', Part) <> 0) or
      (Copy(Part, Length(Part), 1) = '.') then Exit;
    Attr := PathAttributes(Path);
    if Attr = $FFFFFFFF then
    begin
      { Only a missing directory or file is a valid new path. }
      if (DLLGetLastError <> 2) and (DLLGetLastError <> 3) then Exit;
    end
    else if (Attr and $400) <> 0 then Exit;
    Path := ExtractFileDir(Path);
  end;
  Result := True;
end;

function Overlap(A, B: String): Boolean;
begin
  A := Lowercase(AddBackslash(A));
  B := Lowercase(AddBackslash(B));
  Result := (Pos(A, B) = 1) or (Pos(B, A) = 1);
end;
