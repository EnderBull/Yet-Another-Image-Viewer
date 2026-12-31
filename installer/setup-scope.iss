; SPDX-License-Identifier: GPL-3.0-or-later
; A single distributable. Only the embedded viewer setup owns installed
; files, shell registrations and the uninstall log. The scope picker never
; needs elevation itself and can continue after a cancelled UAC request.
#define ViewerVersion GetVersionNumbersString(StageDir + "\Yaiv.exe")
#define ViewerExeHash GetSHA256OfFile(StageDir + "\Yaiv.exe")
#define ViewerDllHash GetSHA256OfFile(StageDir + "\Yaiv.dll")

[Setup]
AppId=Yaiv.SetupScope
SetupMutex=Global\Yaiv.Scope.Setup.1
AppName=盯帧 (Yet Another Image Viewer)
AppVersion={#MyAppVersion}
AppVerName=盯帧 {#MyAppVersion}
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.22000
SetupIconFile=..\src\Yaiv.App\Assets\app-icon.ico
CreateAppDir=no
CreateUninstallRegKey=no
Uninstallable=no
CloseApplications=no
WizardStyle=modern
ShowLanguageDialog=no
DisableWelcomePage=yes
DisableProgramGroupPage=yes
DisableReadyPage=yes
DisableFinishedPage=no
AllowCancelDuringInstall=no
Compression=none
OutputDir={#OutputDir}
OutputBaseFilename={#OutputBaseFilename}

[Languages]
Name: "chinesesimplified"; MessagesFile: "ChineseSimplified.isl"
Name: "english"; MessagesFile: "compiler:Default.isl"

[CustomMessages]
chinesesimplified.ChooseScope=选择盯帧的安装范围
english.ChooseScope=Choose who can use Yaiv
chinesesimplified.ChooseScopeHint=为所有用户安装需要管理员权限。个人版默认使用当前账户的缩略图组件。
english.ChooseScopeHint=Installing for all users requires administrator access. Personal installs use per-user thumbnails by default.
chinesesimplified.CurrentScope=仅为我安装
english.CurrentScope=Install for me only
chinesesimplified.MachineScope=为所有用户安装
english.MachineScope=Install for all users
chinesesimplified.PreparingViewer=正在准备…
english.PreparingViewer=Preparing…
chinesesimplified.UseCurrentInstead=已取消管理员授权。改为仅为当前用户安装盯帧吗？
english.UseCurrentInstead=Administrator approval was cancelled. Install for the current user instead?
chinesesimplified.MachineFailed=无法启动全用户安装（错误 %1，%2）。改为仅为当前用户安装盯帧吗？
english.MachineFailed=Unable to start setup for all users (error %1, %2). Install for the current user instead?
chinesesimplified.StartFailed=无法启动安装程序（错误 %1，%2）。
english.StartFailed=Unable to start setup (error %1, %2).

chinesesimplified.Migrate=检测到当前账户已安装个人版。选择全用户安装后，将在新版验证通过后自动卸载个人版，保留设置和默认打开方式。请先关闭盯帧。
english.Migrate=An installation for this account was found. Setup for all users will remove it after verifying the replacement, keeping preferences and default apps. Close Yaiv first.
chinesesimplified.MigrationBusy=旧版文件仍被占用。请关闭盯帧和旧卸载程序后点击“重试”。取消会保留个人版。
english.MigrationBusy=Close Yaiv and the previous uninstaller, then retry. Cancel keeps the personal installation.
chinesesimplified.RollbackIncomplete=回滚未完全成功。请保留个人版目录，检查文件关联及原有卸载登记。
english.RollbackIncomplete=Rollback was incomplete. Keep the personal folder and check its associations and uninstall entry.
chinesesimplified.ReleasePending=全用户版已接管。旧版共享组件使用记录暂时保留，下次全用户安装时会重试清理。
english.ReleasePending=The machine viewer is active. Setup will retry releasing the old shared component reference on the next all-users install.
chinesesimplified.MigrationBlocked=无法安全确认个人版的安装记录。已停止迁移，请检查安装目录或版本。
english.MigrationBlocked=Setup could not validate the existing per-user installation. Migration was stopped.
chinesesimplified.MigrationIncomplete=全用户版已安装，但未能完成个人版迁移或验证。已保留个人版。请关闭相关程序后重新运行安装。
english.MigrationIncomplete=The all-users installation finished, but migration or verification was incomplete. The personal installation was retained. Close Yaiv and retry.
chinesesimplified.OldFilesKept=旧版部分文件正被占用，已保留。新版打开方式和缩略图已生效。
english.OldFilesKept=Some old files were busy and were retained. New file associations and thumbnails are active.
chinesesimplified.Migrated=已完成全用户安装并卸载旧个人版。原有设置和文件关联已保留。
english.Migrated=Setup for all users is complete. Your previous per-user installation was removed. Settings and file associations were retained.

[Files]
Source: "{#KnownManifest}"; Flags: dontcopy
Source: "{#ViewerInstaller}"; DestDir: "{tmp}"; DestName: "Yaiv.ViewerSetup.exe"; Flags: ignoreversion deleteafterinstall

[Run]
Filename: "{code:ViewerPath}"; Description: "{cm:LaunchProgram,盯帧}"; Flags: nowait postinstall skipifsilent; Check: CanLaunchViewer

[Code]
const
  AppUninstallKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{8C9E5A34-5D4F-4E9B-9A2E-7C6B4D1E9F20}_is1';

var
  Machine: Boolean;
  Args: String;
  ViewerExitCode: Integer;
  ScopePage: TInputOptionWizardPage;

#include "personal-migration.iss"

function ViewerPath(Param: String): String;
var
  Root: Cardinal;
begin
  if Machine then Root := HKLM64 else Root := HKCU64;
  Result := AddBackslash(ReadValue(Root, AppUninstallKey, 'InstallLocation')) + 'Yaiv.exe';
end;

function CanLaunchViewer(): Boolean;
begin
  Result := (ViewerExitCode = 0) and not IsAdmin and not WizardSilent and
    CheckedFile(ViewerPath(''), '{#ViewerExeHash}');
end;

function InitializeSetup(): Boolean;
var
  I: Integer;
  ExplicitScope: Boolean;
  Arg: String;
begin
  Result := True;
  ViewerExitCode := 1;
  ExplicitScope := False;
  Args := ' /SP- /LANG=' + ActiveLanguage + ' "/YAIVSETTINGS=' + SettingsPath + '"';
  for I := 1 to ParamCount do
  begin
    Arg := Uppercase(ParamStr(I));
    if (Arg = '/CURRENTUSER') or (Arg = '/ALLUSERS') then
    begin
      Machine := Arg = '/ALLUSERS';
      ExplicitScope := True;
    end
    else if (Arg = '/NOCLOSEAPPLICATIONS') or (Arg = '/NORESTARTAPPLICATIONS') or
      (Arg = '/NORESTART') or (Arg = '/SILENT') or (Arg = '/VERYSILENT') or
      (Arg = '/SUPPRESSMSGBOXES') or (Arg = '/NOICONS') then
      Args := Args + ' ' + Arg
    else if (Pos('/DIR=', Arg) = 1) or (Pos('/TASKS=', Arg) = 1) or
      (Pos('/MERGETASKS=', Arg) = 1) or (Pos('/GROUP=', Arg) = 1) then
      Args := Args + ' ' + AddQuotes(ParamStr(I));
  end;
  if not ExplicitScope then
    Machine := RegKeyExists(HKLM64, AppUninstallKey) and not RegKeyExists(HKCU64, AppUninstallKey);
end;

procedure InitializeWizard();
var
  Hint: String;
begin
  Hint := CustomMessage('ChooseScopeHint');
  if RegKeyExists(HKCU64, AppUninstallKey) then
    Hint := Hint + #13#10 + CustomMessage('Migrate');
  ScopePage := CreateInputOptionPage(wpWelcome, CustomMessage('ChooseScope'), '',
    Hint, True, False);
  ScopePage.Add(CustomMessage('CurrentScope'));
  ScopePage.Add(CustomMessage('MachineScope'));
  ScopePage.SelectedValueIndex := Ord(Machine);

  { The launcher only unpacks a temporary installer. Never paint an
    installation progress page or a temporary file name for that step. }
  WizardForm.ProgressGauge.Visible := False;
  WizardForm.StatusLabel.Visible := False;
  WizardForm.FilenameLabel.Visible := False;
  PageFromID(wpInstalling).Caption := ScopePage.Caption;
  PageFromID(wpInstalling).Description := ScopePage.Description;
end;

procedure CurPageChanged(CurPageID: Integer);
begin
  if CurPageID = wpInstalling then
  begin
    { Keep the selection on screen without changing Setup's logical step. }
    ScopePage.CheckListBox.Enabled := False;
    WizardForm.InnerNotebook.ActivePage := ScopePage.Surface;
    WizardForm.NextButton.Enabled := False;
    WizardForm.NextButton.Caption := CustomMessage('PreparingViewer');
    WizardForm.NextButton.Visible := True;
    WizardForm.Cursor := crHourGlass;
  end
  else if CurPageID = wpFinished then
    WizardForm.Cursor := crDefault;
end;

function NextButtonClick(CurPageID: Integer): Boolean;
begin
  if CurPageID = ScopePage.ID then
    Machine := ScopePage.SelectedValueIndex = 1;
  Result := True;
end;

function StartViewerSetup(AllUsers: Boolean; const Extra: String): Boolean;
var
  ProgramPath, Params: String;
begin
  ProgramPath := ExpandConstant('{tmp}\Yaiv.ViewerSetup.exe');
  if AllUsers then Params := '/ALLUSERS' else Params := '/CURRENTUSER';
  Params := Params + Args + Extra;
  Log(Format('Starting viewer setup (all users=%d, already admin=%d).', [Ord(AllUsers), Ord(IsAdmin)]));
  if AllUsers and not IsAdmin then
    Result := ShellExec('runas', ProgramPath, Params, '', SW_SHOWNORMAL, ewWaitUntilTerminated, ViewerExitCode)
  else
    Result := Exec(ProgramPath, Params, '', SW_SHOWNORMAL, ewWaitUntilTerminated, ViewerExitCode);
  Log(Format('Viewer setup started=%d, code=%d.', [Ord(Result), ViewerExitCode]));
end;

procedure CurStepChanged(Step: TSetupStep);
var
  Prompt, Extra: String;
  Migrate, Done: Boolean;
begin
  if Step <> ssPostInstall then Exit;
  { The outer launcher retains the initiating account for the completion page. }
  { A launched wizard owns its result, including any cancellation inside
    the wizard. Only an actual launch failure should offer another scope. }
  Migrate := Machine and RegKeyExists(HKCU64, AppUninstallKey);
  Extra := '';
  if Migrate then
  begin
    if not PrepareMigration then
    begin
      ViewerExitCode := 21;
      SuppressibleMsgBox(CustomMessage('MigrationBlocked'), mbError, MB_OK, IDOK);
      Exit;
    end;
    Extra := ' "/YAIVPREVIOUS=' + LegacyDir + '" /MERGETASKS=assoc';
  end;
  if StartViewerSetup(Machine, Extra) then
  begin
    if not Migrate then
    begin
      if Machine and (ViewerExitCode = 0) then FinishOwnerRelease;
      Exit;
    end;
    if ViewerExitCode <> 0 then
    begin
      Log('Viewer setup did not complete migration prerequisites. Keeping personal installation.');
      Exit;
    end;
    Done := False;
    try
      Done := RemovePersonal;
    except
      Log(GetExceptionMessage);
    end;
    if Done then
    begin
      FinishOwnerRelease;
      Log(CustomMessage('Migrated'));
      if not WizardSilent then SuppressibleMsgBox(CustomMessage('Migrated'), mbInformation, MB_OK, IDOK);
    end
    else
    begin
      ViewerExitCode := 22;
      if RollbackIncomplete then
      begin
        ViewerExitCode := 24;
        SuppressibleMsgBox(CustomMessage('RollbackIncomplete'), mbError, MB_OK, IDOK);
        Exit;
      end;
      Log(CustomMessage('MigrationIncomplete'));
      SuppressibleMsgBox(CustomMessage('MigrationIncomplete'), mbError, MB_OK, IDOK);
    end;
    Exit;
  end;
  if WizardSilent then Exit;
  if Machine then
  begin
    if ViewerExitCode = 1223 then
      Prompt := CustomMessage('UseCurrentInstead')
    else
      Prompt := FmtMessage(CustomMessage('MachineFailed'), [IntToStr(ViewerExitCode), SysErrorMessage(ViewerExitCode)]);
    if MsgBox(Prompt, mbConfirmation, MB_YESNO) <> IDYES then Exit;
    Machine := False;
    if StartViewerSetup(False, ' /SKIPTHUMBNAILELEVATION=1') then Exit;
  end;
  MsgBox(FmtMessage(CustomMessage('StartFailed'), [IntToStr(ViewerExitCode), SysErrorMessage(ViewerExitCode)]),
    mbError, MB_OK);
end;

function ShouldSkipPage(PageID: Integer): Boolean;
begin
  Result := (PageID = wpFinished) and (ViewerExitCode <> 0);
end;

function GetCustomSetupExitCode(): Integer;
begin
  Result := ViewerExitCode;
end;
