# SPDX-License-Identifier: GPL-3.0-or-later
# Windows x64, pwsh. Isolated welcome screen, error and lazy gallery navigation.
param([Parameter(Mandatory)][string]$ViewerExe)
$ErrorActionPreference='Stop'
Add-Type -AssemblyName UIAutomationClient,UIAutomationTypes
$exe=Get-Item $ViewerExe
$root=(New-Item -ItemType Directory -Path "$PSScriptRoot/../.cache/phase30/welcome-$([guid]::NewGuid())").FullName
$env:LOCALAPPDATA=$env:TEMP=$env:TMP=$root
$profileDir=(New-Item -ItemType Directory -Path "$root/YetAnotherImageViewer").FullName
$quick=(New-Item -ItemType Directory -Path "$root/RecentAlbum").FullName
@{ Browse=@{CheckForUpdates=$false;SingleInstance=$false};Gallery=@{RecentBrowseFolders=@($quick)} }|ConvertTo-Json -Depth 6|Set-Content "$profileDir/settings.json"
[IO.File]::WriteAllText("$quick/test.ppm","P6 160 120 255"+[char]10+('rgb'*19200))
$assembly=[Reflection.Assembly]::LoadFrom((Join-Path $exe.DirectoryName 'Yaiv.dll'))
$config=$assembly.GetType('Yaiv.App.Settings.AppSettings',$true)
if($config.GetProperty('FilePath').GetValue($null) -ne (Join-Path $profileDir 'settings.json')){throw 'profile is not isolated'}
$read=$config.GetMethod('Load')
$first=$read.Invoke($null,@())
$second=$read.Invoke($null,@())
$first.Browse.RememberWindow=$false
$second.Browse.WindowDisplay=1
$err=''
if(!$first.TrySave([ref]$err) -or !$second.TrySave([ref]$err)){throw $err}
$merged=$read.Invoke($null,@())
if($merged.Browse.RememberWindow -or $merged.Browse.WindowDisplay -ne 1 -or $merged.Gallery.RecentBrowseFolders[0] -ne $quick){throw 'stale settings overwrite'}
'PASS independent settings snapshots preserve other windows and recent folders'
$budget=$assembly.GetType('Yaiv.App.MainWindow',$true).GetMethod('GalleryIdleBudget',[Reflection.BindingFlags]'Static,NonPublic')
foreach($case in @(@(1200,4,256),@(480,12,256),@(960,120,144),@(720,48,180),@(8192,48,256),@(0,0,256))){
 $value=$budget.Invoke($null,@([uint64]($case[0]*1MB),[uint32]$case[1]))
 if($value -ne $case[2]*1MB){throw "unexpected idle budget for $case = $value"}
}
'PASS idle budget for short, full, small, mid-size, large and empty sets'
function Find-WelcomeControl([string]$name){
 $condition=[Windows.Automation.PropertyCondition]::new([Windows.Automation.AutomationElement]::NameProperty,$name)
 $ui.FindFirst([Windows.Automation.TreeScope]::Descendants,$condition)
}
foreach($mode in 'empty','invalid','fullscreen-invalid'){
 $opts=@{FilePath=$exe.FullName;WorkingDirectory=$exe.DirectoryName;WindowStyle='Hidden';PassThru=$true}
 $missing=Join-Path $root 'missing.jpg'
 if($mode -eq 'fullscreen-invalid'){
  # A candidate direct launch must restore the normal caption on early exit.
  $settings=$read.Invoke($null,@())
  $settings.Browse.WindowDisplay=2
  if(!$settings.TrySave([ref]$err)){throw $err}
 }
 if($mode -ne 'empty'){$opts.ArgumentList='"'+$missing+'"'}
 $app=Start-Process @opts
 $shortcut=$null
 try{
  for($i=0;$i -lt 100;$i++){
   Start-Sleep -Milliseconds 100
   $app.Refresh()
   if($app.HasExited){throw "unexpected exit $($app.ExitCode)"}
   if($app.MainWindowHandle -eq [IntPtr]::Zero){continue}
   $ui=[Windows.Automation.AutomationElement]::FromHandle($app.MainWindowHandle)
   $shortcut=Find-WelcomeControl 'RecentAlbum'
   if($shortcut -and !$shortcut.Current.IsOffscreen -and !$shortcut.Current.BoundingRectangle.IsEmpty){break}
  }
  if($app.MainWindowHandle -eq [IntPtr]::Zero -or !$shortcut -or $shortcut.Current.IsOffscreen -or !(Find-WelcomeControl '打开图片') -or !(Find-WelcomeControl '打开文件夹')){throw "missing welcome controls $mode $($app.MainWindowTitle)"}
  if($mode -ne 'empty' -and !(Find-WelcomeControl "找不到：$missing")){throw 'missing open error'}
  if($mode -eq 'fullscreen-invalid'){
   $byId=[Windows.Automation.PropertyCondition]::new([Windows.Automation.AutomationElement]::AutomationIdProperty,'CacheSettingsButton')
   $captionButton=$ui.FindFirst([Windows.Automation.TreeScope]::Descendants,$byId)
   if(!$captionButton -or $captionButton.Current.IsOffscreen){throw 'title bar not restored'}
  }
  "PASS $mode loaded, recent target visible, pid=$($app.Id)"
  $shortcut.GetCurrentPattern([Windows.Automation.InvokePattern]::Pattern).Invoke()
  for($i=0;$i -lt 65;$i++){Start-Sleep -Milliseconds 100;$app.Refresh();if($app.MainWindowTitle.StartsWith('RecentAlbum - ')){break}}
  if(!$app.MainWindowTitle.StartsWith('RecentAlbum - ')){throw 'shortcut did not open gallery'}
  "PASS $mode, open buttons, recent destination, gallery"
 }catch{
  Write-Output "Failure for $mode at line $($_.InvocationInfo.ScriptLineNumber): $($_.Exception.Message)"
  throw
 }finally{
  for($j=0;$j -lt 3 -and !$app.HasExited;$j++){
   $app.Refresh()
   if($app.MainWindowHandle -ne [IntPtr]::Zero){$null=$app.CloseMainWindow()}
   if($app.WaitForExit(2200)){break}
  }
  if(!$app.HasExited -or $app.ExitCode){throw "test app $($app.Id) exit $($app.ExitCode)"}
 }
}
