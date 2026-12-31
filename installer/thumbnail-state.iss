// SPDX-License-Identifier: GPL-3.0-or-later
const
  SharedKey = '{#SharedKey}';
  OwnersKey = '{#SharedKey}\Owners';
  ClassRoot = 'Software\Classes\CLSID\';

function SharedDir(): String;
begin
  Result := ExpandConstant('{commonpf64}\YetAnotherImageViewer.Shell');
end;

function ReleaseProgram(): String;
begin
  Result := SharedDir + '\unins000.exe';
end;

function NumericVersion(S: String): Int64;
var
  N: Integer;
begin
  N := Pos('-', S);
  if N > 0 then Delete(S, N, Length(S));
  N := Pos('+', S);
  if N > 0 then Delete(S, N, Length(S));
  if not StrToVersion(S, Result) then RaiseException('Invalid version');
end;

function CompareBuildVersions(A, B: String): Integer;
begin
  Result := ComparePackedVersion(NumericVersion(A), NumericVersion(B));
end;

function ServerKey(const Id: String): String;
begin
  Result := ClassRoot + '{' + Id + '}\InprocServer32';
end;

function ValidClass(Root: Cardinal; const Id, Prefix, Folder, Expected: String): Boolean;
var
  Server, Model, Name: String;
begin
  Result := False;
  if not RegQueryStringValue(Root, ServerKey(Id), '', Server) or
     (CompareText(ExtractFileDir(Server), Folder) <> 0) or not FileExists(Server) then Exit;
  Name := ExtractFileName(Server);
  Result := ((Expected = '') or (CompareText(Name, Expected) = 0)) and
    (Pos('Yaiv.' + Prefix + 'Thumbnail-', Name) = 1) and
    (CompareText(ExtractFileExt(Name), '.dll') = 0) and
    RegQueryStringValue(Root, ServerKey(Id), 'ThreadingModel', Model) and
    (CompareText(Model, 'Apartment') = 0);
end;

function ValidMachineInstall(): Boolean;
var
  Folder, Build: String;
begin
  Result := False;
  if not RegQueryStringValue(HKLM64, SharedKey, 'Build', Build) or
    (Length(Build) <> 16) or (Pos('\', Build) <> 0) or (Pos('/', Build) <> 0) then Exit;
  Folder := SharedDir + '\' + Build;
  if not FileExists(ReleaseProgram) or not FileExists(SharedDir + '\unins000.dat') then Exit;
  if not FileExists(Folder + '\Yaiv.Gpr.exe') or not FileExists(Folder + '\Yaiv.Svg.exe') or
     not FileExists(Folder + '\Yaiv.Vector.exe') or not FileExists(Folder + '\vcomp140.dll') then Exit;
  {#CheckMachineClasses}
  Result := True;
end;

function CanReuse(const InstalledVersion: String): Boolean;
var
  Build: String;
  Ordering: Integer;
begin
  Ordering := CompareBuildVersions(InstalledVersion, '{#MyAppVersion}');
  Result := ((Ordering > 0) or ((Ordering = 0) and
    RegQueryStringValue(HKLM64, SharedKey, 'Build', Build) and
    (Build = '{#BuildId}'))) and ValidMachineInstall;
end;
