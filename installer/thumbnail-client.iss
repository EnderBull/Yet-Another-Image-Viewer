// SPDX-License-Identifier: GPL-3.0-or-later
#include "thumbnail-state.iss"

function ViewerScope(): Cardinal;
begin
  if IsAdminInstallMode then Result := HKLM64 else Result := HKCU64;
end;

{ Inno has one AppId per scope. Moving the viewer must not create a
  second consumer. Recompute the token on uninstall even after interruption. }
function OwnerToken(): String;
begin
  if IsAdminInstallMode then
    Result := GetSHA256OfString('Yaiv.AllUsers')
  else
    Result := GetSHA256OfString('Yaiv.CurrentUser:' + Lowercase(ExpandConstant('{localappdata}')));
end;

#include "relocation.iss"

function ValidBinding(const Id, ProgId: String): Boolean;
var
  Value: String;
begin
  Result := RegQueryStringValue(ViewerScope, 'Software\Classes\' + ProgId +
    '\ShellEx\{{#ThumbnailProviderIid}}', '', Value) and (CompareText(Value, '{' + Id + '}') = 0);
end;

function ValidBindings(): Boolean;
begin
  Result := False;
  {#CheckBindings}
  Result := True;
end;

function Joined(const Token: String): Boolean;
begin
  Result := RegValueExists(HKLM64, OwnersKey, Token);
end;

procedure DropLocalClass(const Id, Name: String);
var
  Key, Server, Base: String;
begin
  { A failed per-user class can mask the working machine class. Only
    remove our own registration, never a server at a different path. }
  Key := ServerKey(Id);
  if not RegQueryStringValue(HKCU64, Key, '', Server) then Exit;
  Base := ExtractFileDir(Server);
  if (CompareText(Base, ExpandConstant('{app}\shell')) <> 0) and
    ((OldFolder = '') or (CompareText(Base, OldFolder + '\shell') <> 0)) then Exit;
  if Pos('Thumbnail-', Name) = 0 then Exit;
  if (Pos(Copy(Name, 1, Pos('Thumbnail-', Name) + 9), ExtractFileName(Server)) <> 1) or
    (CompareText(ExtractFileExt(Server), '.dll') <> 0) then Exit;
  RegDeleteValue(HKCU64, Key, '');
  RegDeleteValue(HKCU64, Key, 'ThreadingModel');
  RegDeleteKeyIfEmpty(HKCU64, Key);
  Key := ClassRoot + '{' + Id + '}';
  RegDeleteValue(HKCU64, Key, '');
  RegDeleteKeyIfEmpty(HKCU64, Key);
end;

function RunSharedInstaller(const ProgramPath, Args: String; var Code: Integer): Boolean;
begin
  if IsAdmin then
    Result := Exec(ProgramPath, Args, '', SW_HIDE, ewWaitUntilTerminated, Code)
  else
    Result := ShellExec('runas', ProgramPath, Args, '', SW_HIDE, ewWaitUntilTerminated, Code);
end;

function AcquireThumbnails(): Boolean;
var
  Code: Integer;
  Token, Version: String;
begin
  Result := False;
  Token := OwnerToken;
  { A valid existing consumer does not need elevation again. An additional
    consumer still needs the protected reference updated. }
  if not (Joined(Token) and
     RegQueryStringValue(HKLM64, SharedKey, 'Version', Version) and
     CanReuse(Version)) then
  begin
    if ExpandConstant('{param:SKIPTHUMBNAILELEVATION|0}') = '1' then Exit;
    ExtractTemporaryFile('Yaiv.ShellSetup.exe');
    if not RunSharedInstaller(ExpandConstant('{tmp}\Yaiv.ShellSetup.exe'),
      '/JOIN=' + Token + ' /VERYSILENT /NORESTART /SUPPRESSMSGBOXES /SP-', Code) or (Code <> 0) then
    begin
      Log(Format('Thumbnail setup declined or failed (%d).', [Code]));
      Exit;
    end;
  end;
  Result := Joined(Token) and ValidMachineInstall;
  if Result and not IsAdminInstallMode then
  begin
    {#DropLocalClasses}
  end;
end;

procedure CurStepChanged(Step: TSetupStep);
var
  Ready: Boolean;
begin
  if Step <> ssPostInstall then Exit;
  if not IsAdminInstallMode then
    RegDeleteValue(HKCU64, 'Software\YetAnotherImageViewer\Installation', 'PendingRelease');
  if IsArm64 or not WizardIsTaskSelected('assoc') then Exit;
  Ready := False;
  try
    Ready := AcquireThumbnails;
    Ready := Ready and ValidBindings;
    MigrationReady := Ready;
  except
    Log(GetExceptionMessage);
  end;
  if not Ready then
  begin
    Log(CustomMessage('ThumbnailLimited'));
    SuppressibleMsgBox(CustomMessage('ThumbnailLimited'), mbInformation, MB_OK, IDOK);
  end;
  FinishMove;
end;

procedure CurUninstallStepChanged(Step: TUninstallStep);
var
  Token: String;
  Code: Integer;
begin
  if (Step <> usPostUninstall) or IsArm64 then Exit;
  Token := OwnerToken;
  if Joined(Token) and FileExists(ReleaseProgram) then
    RunSharedInstaller(ReleaseProgram, '/RELEASE=' + Token +
      ' /VERYSILENT /NORESTART /SUPPRESSMSGBOXES', Code);
  if Joined(Token) then
  begin
    Log(CustomMessage('ThumbnailRetained'));
    SuppressibleMsgBox(CustomMessage('ThumbnailRetained'), mbInformation, MB_OK, IDOK);
  end;
end;
