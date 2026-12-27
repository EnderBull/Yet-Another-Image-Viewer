# SPDX-License-Identifier: GPL-3.0-or-later
# pwsh (.NET 10) / Windows x64. All fixtures live in an isolated project cache.
param([Parameter(Mandatory)][string]$ViewerDll, [switch]$Window)
$ErrorActionPreference = 'Stop'
$viewer = Get-Item -LiteralPath $ViewerDll
$env:PATH = $viewer.DirectoryName + ';' + $env:PATH
$root = (New-Item -ItemType Directory -Path (Join-Path $PSScriptRoot "../.cache/phase26/test-$([guid]::NewGuid().ToString('N'))")).FullName
$env:LOCALAPPDATA = $env:TEMP = $env:TMP = $root
$app = [Reflection.Assembly]::LoadFrom($viewer.FullName)
$config = $app.GetType('Yaiv.App.Settings.AppSettings',$true)
$settings = $config.GetMethod('Load').Invoke($null,@())
$mode = $settings.Browse.FolderBrowse.GetType()
if ($settings.Browse.FolderBrowse -ne 'Off') { throw 'default must be off' }
$copy = $settings.Browse.Clone()
$copy.FolderBrowse = 'Recursive'
if ($settings.Browse.FolderBrowse -ne 'Off') { throw 'cancel changed original' }
foreach ($value in 'Recursive','Siblings','Off') {
    $settings.Browse.FolderBrowse = $value
    $err = ''
    if (!$settings.TrySave([ref]$err)) { throw $err }
    if ($config.GetMethod('Load').Invoke($null,@()).Browse.FolderBrowse -ne $value) { throw "saved $value" }
}
'PASS folder mode defaults, cancel, save and reload'

$dir = Join-Path $root '图库'
$names = '1','2','2\a','2\a\deep','2\b','10','10\b','10\b\0','10\c','20','hidden','system'
foreach ($name in $names) { $null = New-Item -Type Directory -Path (Join-Path $dir $name) -Force }
foreach ($name in 'hidden','system') {
    $item = Get-Item (Join-Path $dir $name)
    $item.Attributes = $item.Attributes -bor [IO.FileAttributes]$name
}
# Non-circular junction points at a populated folder outside the requested scope.
$other = (New-Item -ItemType Directory -Path "$root/outside").FullName
$null = New-Item -Type Directory -Path "$other/skip"
$null = New-Item -ItemType Junction -Path "$dir/2/linked" -Target $other
$walk = $app.GetType('Yaiv.App.FolderTraversal',$true).GetMethod('Candidates',[Reflection.BindingFlags]'Static,NonPublic')
function Assert-Traversal([string]$choice, [string[]]$order) {
    $start = Join-Path $dir '2'
    for ($i=0; $i -lt $order.Count; $i++) {
        $current = if ($order[$i] -eq '.') { $dir } else { Join-Path $dir $order[$i] }
        foreach ($step in 1,-1) {
            $argsList = @([string]$start, [string]$current, [Enum]::Parse($mode,$choice), [int]$step, [Threading.CancellationToken]::None)
            $result = @($walk.Invoke($null,$argsList) | ForEach-Object { [IO.Path]::GetRelativePath($dir,$_) })
            $expected = @(for ($j=$i+$step; $j -ge 0 -and $j -lt $order.Count; $j+=$step) { $order[$j] })
            if (($result -join '|') -cne ($expected -join '|')) { throw "$choice $current $step got $result expected $expected" }
        }
    }
    "PASS $choice $($order.Count) starting positions in both directions"
}
Assert-Traversal Off @('2')
Assert-Traversal Siblings @('1','2','10','20')
Assert-Traversal Recursive @('1','2','2\a\deep','2\a','2\b','10\b\0','10\b','10\c','10','20','.')

# Optional integration test. Send messages only to this trial, without moving
# the pointer or simulating global input. Does not set physical key state.
if (!$Window) { return }
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class FolderTrial {
    [StructLayout(LayoutKind.Sequential)]
    struct Gui {public int size, flags; public IntPtr active, focus, capture, owner, move, caret; public int l,t,r,b;}
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out int pid);
    [DllImport("user32.dll")] static extern bool GetGUIThreadInfo(uint thread, ref Gui info);
    [DllImport("user32.dll")] static extern bool PostMessage(IntPtr h, int msg, int key, int flags);
    public static void Key(IntPtr root, int pid, int key, bool repeat, bool up) {
        var info = new Gui {size=Marshal.SizeOf<Gui>()};
        uint thread = GetWindowThreadProcessId(root, out int owner);
        if (owner != pid || thread == 0 || !GetGUIThreadInfo(thread, ref info) || info.focus == IntPtr.Zero ||
            GetWindowThreadProcessId(info.focus, out int target) == 0 || target != pid)
            throw new Exception("No focused input window owned by this trial");
        int code = key == 37 ? 0x14b0001 : 0x14d0001;
        if (up) code |= unchecked((int)0xc0000000);
        else if (repeat) code |= 0x40000000;
        if (!PostMessage(info.focus, up ? 257 : 256, key, code)) throw new Exception("Key dispatch failed");
    }
}
"@
$settings.Browse.CheckForUpdates = $false
$settings.Browse.FolderBrowse = 'Siblings'
if (!$settings.TrySave([ref]$err)) { throw $err }
foreach ($name in '2/end','10/start') {
    [IO.File]::WriteAllText("$dir/$name.ppm", "P6 80 60 255" + [char]10 + ('abc' * 4800))
}
$exe = Join-Path $viewer.DirectoryName 'Yaiv.exe'
$trial = Start-Process $exe -WorkingDirectory $viewer.DirectoryName -ArgumentList ('"'+$dir+'/2/end.ppm"') -WindowStyle Hidden -PassThru
function Assert-Photo([string]$name) {
    for ($i=0; $i -lt 120; $i++) {
        $trial.Refresh()
        if ($trial.HasExited) { throw "viewer exit $($trial.ExitCode)" }
        if ($trial.MainWindowTitle.StartsWith("$name.ppm - ")) { return }
        Start-Sleep -Milliseconds 50
    }
    throw "expected $name, got $($trial.MainWindowTitle)"
}
try {
    Assert-Photo 'end'
    Start-Sleep -Milliseconds 850
    foreach ($key in 39,37) {
        $from, $to = if ($key -eq 39) {'end','start'} else {'start','end'}
        foreach ($press in 'repeat','delay','tap') {
            [FolderTrial]::Key($trial.MainWindowHandle,$trial.Id,$key,$false,$false)
            if ($press -eq 'repeat') { [FolderTrial]::Key($trial.MainWindowHandle,$trial.Id,$key,$true,$false) }
            if ($press -eq 'delay') { Start-Sleep -Milliseconds 360; Assert-Photo $from }
            [FolderTrial]::Key($trial.MainWindowHandle,$trial.Id,$key,$false,$true)
            Start-Sleep -Milliseconds 350
            if ($press -eq 'tap') { Assert-Photo $to } else { Assert-Photo $from }
        }
    }
    'PASS window boundary repeat, delayed release and short tap both directions'
} finally {
    if (!$trial.HasExited) {
        $null = $trial.CloseMainWindow()
        if (!$trial.WaitForExit(6000)) { throw 'trial close timeout' }
    }
    if ($trial.ExitCode -ne 0) { throw "trial exit $($trial.ExitCode)" }
}
