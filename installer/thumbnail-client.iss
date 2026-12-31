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

function ValidLocalInstall(): Boolean;
begin
  Result := False;
  if not FileExists(ExpandConstant('{app}\shell\vcomp140.dll')) then Exit;
  {#CheckLocalClasses}
  Result := True;
end;

function LegacyMachine(): Boolean;
begin
  { Legacy uninstallers delete the same CLSIDs and cannot release ownership. }
  Result := RegKeyExists(HKLM64, ViewerKey) and
    not Joined(GetSHA256OfString('Yaiv.AllUsers'));
end;

function NeedsMachineClasses(): Boolean;
var
  Enabled: Cardinal;
begin
  Result := IsAdmin and RegQueryDWordValue(HKLM64,
    'Software\Microsoft\Windows\CurrentVersion\Policies\System', 'EnableLUA', Enabled)
    and (Enabled = 0);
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
    if IsAdminInstallMode then
      Ready := AcquireThumbnails
    else
    begin
      Ready := ValidLocalInstall;
      if LegacyMachine then
      begin
        if WizardIsTaskSelected('assoc\shared') then
          SuppressibleMsgBox(CustomMessage('LegacyShell'), mbInformation, MB_OK, IDOK);
      end
      else if NeedsMachineClasses or WizardIsTaskSelected('assoc\shared') then
        Ready := AcquireThumbnails and Ready;
    end;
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
