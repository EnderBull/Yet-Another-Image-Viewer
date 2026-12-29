# SPDX-License-Identifier: GPL-3.0-or-later
# Windows x64, pwsh .NET 10. No network access or file deletion.
param([Parameter(Mandatory)][string]$ViewerDll)
$ErrorActionPreference='Stop'
$dll=Get-Item -LiteralPath $ViewerDll
$root=New-Item -ItemType Directory -Path "$PSScriptRoot/../.cache/phase29/settings-$([guid]::NewGuid())"
$env:LOCALAPPDATA=$env:TEMP=$env:TMP=$root.FullName
$app=[Reflection.Assembly]::LoadFrom($dll.FullName)
$flags=[Reflection.BindingFlags]'Static,NonPublic,Public'
$config=$app.GetType('Yaiv.App.Settings.AppSettings',$true)
$settings=$config.GetMethod('Load').Invoke($null,@())
$b=$settings.Browse
if ($b.AllowSmbDelete -or $b.QuickSmbDelete -or $b.Bindings.Mouse[4] -ne 'None'){throw 'unsafe defaults'}
$b.QuickSmbDelete=$true
$b.Bindings.Mouse=@('Next','Previous','None','Info')
$b.Normalize()
if ($b.QuickSmbDelete -or ($b.Bindings.Mouse -join ',') -ne 'Next,Previous,None,Info,None'){throw 'migration'}
$b.AllowSmbDelete=$b.QuickSmbDelete=$true
$b.Bindings.Mouse[4]='ToggleZoom'
$err=''
if (!$settings.TrySave([ref]$err)){throw $err}
$b=$config.GetMethod('Load').Invoke($null,@()).Browse
if (!$b.AllowSmbDelete -or !$b.QuickSmbDelete -or $b.QuickRecycle -or $b.Bindings.Mouse[4] -ne 'ToggleZoom'){throw 'reload'}
'PASS safe defaults, four legacy buttons, click and independent network options persisted'
$m=$app.GetType('Yaiv.App.Transfers.FileTransferManager',$true)
$candidate=$m.GetMethod('NetworkCandidate',$flags)
foreach($path in $dll.FullName,'\\.\C:\file.jpg','\\?\C:\file.jpg','file.jpg'){
    if ($candidate.Invoke($null,@($path))){throw "unexpected network candidate $path"}
}
foreach($path in '\\nas\photos\file.jpg','\\?\UNC\nas\photos\file.jpg'){
    if (!$candidate.Invoke($null,@($path))){throw "missed network candidate $path"}
}
$gate=$m.GetMethod('CanDeleteSmb',$flags)
foreach($proto in 0,0x20000,0x2e0000){
    foreach($mode in 0,1,2,4){
        foreach($attr in 'Normal','Directory','ReparsePoint','Offline','ReadOnly','Device','System'){
            foreach($id in 0,1){
                $ok=$gate.Invoke($null,@([uint32]$proto,[uint32]$mode,[IO.FileAttributes]$attr,[uint64]$id))
                if ($ok -ne ($proto -eq 0x20000 -and $mode -in 0,4 -and $attr -eq 'Normal' -and $id -eq 1)){throw 'protocol gate'}
            }
        }
    }
}
'PASS candidate routing, 168 protocol / flags / attributes / identity cases'
$window=$app.GetType('Yaiv.App.MainWindow',$true)
$confirm=$window.GetMethod('RequireSmbConfirmation',$flags)
foreach($i in 0..15){
    $ask=$confirm.Invoke($null,@([bool]($i -band 1),[bool]($i -band 2),[bool]($i -band 4),(1+($i -shr 3))))
    if ($ask -ne ($i -ne 7)){throw "unsafe confirmation $i"}
}
$drag=$window.GetMethod('BeyondDrag',$flags)
foreach($scale in 1.0,1.25,1.5,2.0){
    if ($drag.Invoke($null,@(0.0,0.0,$scale)) -or !$drag.Invoke($null,@(-100.0,0.0,$scale)) -or
        !$drag.Invoke($null,@(0.0,100.0,$scale))){throw 'drag thresholds'}
}
'PASS 16 confirmation combinations, 4 simulated scales for drag detection'
Add-Type @"
using System;
using System.IO;
public class ShareFixture {
    public int Calls;
    public int Fault;
    public void TryOne(int i) {
        if (Calls++ != i) throw new InvalidOperationException("repeat");
        if (i != 1) return;
        if (Fault==1) throw new UnauthorizedAccessException();
        if (Fault==2) throw new TimeoutException();
        if (Fault==3) throw new IOException("identity changed");
    }
}
"@
$run=$window.GetMethod('RunSmbBatch',$flags)
foreach($fault in 0..3){
    $fixture=[ShareFixture]::new()
    $fixture.Fault=$fault
    $action=[Action[int]]::CreateDelegate([Action[int]],$fixture,'TryOne')
    $r=$run.Invoke($null,@(3,$action))
    if ($fault -eq 0) {
        if ($fixture.Calls -ne 3 -or $r.Item1 -ne 3 -or $r.Item2){throw 'batch success'}
    } elseif ($fixture.Calls -ne 2 -or $r.Item1 -ne 1 -or !$r.Item2){throw 'batch failure'}
}
'PASS simulated success, denied, timeout and changed file stop without retry'
