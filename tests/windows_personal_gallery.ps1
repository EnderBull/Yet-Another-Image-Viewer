# SPDX-License-Identifier: GPL-3.0-or-later
# Real store, isolated profile, generated path references only. No original files touched.
param([Parameter(Mandatory)][string]$ViewerDll)
$ErrorActionPreference='Stop'
$env:LOCALAPPDATA=$env:TEMP=$env:TMP=(New-Item -ItemType Directory -Path "$PSScriptRoot/../.cache/gallery-test/$([Guid]::NewGuid())").FullName
$dir=(New-Item -ItemType Directory -Path "$env:TEMP/YetAnotherImageViewer").FullName
$viewer=Get-Item $ViewerDll
$env:PATH=$viewer.DirectoryName+';'+$env:PATH
$app=[Reflection.Assembly]::LoadFrom($viewer.FullName)
$type=$app.GetType('Yaiv.App.Settings.PersonalGalleryStore',$true)
$flags=[Reflection.BindingFlags]'NonPublic,Static'
$read=$type.GetMethod('Read',$flags)
$append=$type.GetMethod('Append',$flags)
$remove=$type.GetMethod('Remove',$flags)
$config=$app.GetType('Yaiv.App.Settings.AppSettings',$true)
$settings=$config.GetMethod('Load').Invoke($null,@())
if ($settings.Browse.StartInPersonalGallery) { throw 'default welcome page' }
$settings.Browse.StartInPersonalGallery=$true
$err=''
if (!$settings.TrySave([ref]$err) -or !$config.GetMethod('Load').Invoke($null,@()).Browse.StartInPersonalGallery){throw 'startup preference'}
if ($read.Invoke($null,@()).Length) { throw 'initial state' }
$index="$dir/gallery.json"
foreach ($bad in 'null','[{}]','{','[null]'){
    [IO.File]::WriteAllText($index,$bad)
    try { $read.Invoke($null,@()); throw 'accepted corrupt index' }
    catch {
        $cause=$_.Exception
        while ($cause -and $cause -isnot [IO.InvalidDataException]) { $cause=$cause.InnerException }
        if (!$cause) { throw }
    }
    if ((Test-Path $index) -or !(Get-ChildItem "$dir/*.bak" | Where-Object { [IO.File]::ReadAllText($_.FullName) -eq $bad })) { throw 'backup' }
    if ($read.Invoke($null,@()).Length) { throw 'recovery' }
}
'PASS default welcome, save, four damaged indexes backed up and recovered'
$one="$dir\One.jpg"
[IO.File]::WriteAllText($one,'original')
$rows=$append.Invoke($null,@($null,[string[]]@($one,$one.ToUpperInvariant(),"$dir\2.jpg")))
if ($rows.Item2 -ne 2) { throw 'deduplication' }
$id=$rows.Item1[0].Id
$rows=$append.Invoke($null,@($id,[string[]]@("$dir\3.jpg")))
if ($rows.Item1.Length -ne 1 -or $rows.Item1[0].Paths[2] -ne "$dir\3.jpg") { throw 'row order' }
$arg=[object[]]::new(1)
$arg[0]=[string[]]@($one)
$rows=$remove.Invoke($null,$arg)
if ($rows[0].Paths.Length -ne 2 -or [IO.File]::ReadAllText($one) -ne 'original') { throw 'remove' }
'PASS ordered append, case-insensitive dedup, remove preserves original'
$assembly=$viewer.FullName
1..4 | ForEach-Object -Parallel {
    $env:LOCALAPPDATA=$using:dir | Split-Path
    $store=[Reflection.Assembly]::LoadFrom($using:assembly).GetType('Yaiv.App.Settings.PersonalGalleryStore',$true)
    $store.GetMethod('Append',$using:flags).Invoke($null,@($null,[string[]]@("$using:dir\parallel$_.jpg"))) | Out-Null
} -ThrottleLimit 4
if ($read.Invoke($null,@()).Length -ne 5) {throw 'lost concurrent edit'}
'PASS four concurrent writers'
Add-Type -TypeDefinition @'
using System;
using System.Threading;
public sealed class CancelScan : IProgress<int> {
    public CancellationTokenSource Stop = new CancellationTokenSource();
    public void Report(int value) { if (value >= 512) Stop.Cancel(); }
}
'@
$scan=$type.GetMethod('FindGalleryPhotos',$flags)
$album=(New-Item -ItemType Directory -Path "$dir/album").FullName
$sub=(New-Item -ItemType Directory -Path "$album/nested").FullName
foreach ($n in 10,2,1) { [IO.File]::WriteAllText("$album/$n.jpg",'sample') }
[IO.File]::WriteAllText("$sub/test.png",'sample')
[IO.File]::WriteAllText("$sub/ignore.txt",'sample')
$watch=[CancelScan]::new()
$photos=$scan.Invoke($null,@([string[]]@($album),$watch.Stop.Token,$watch))
if ($photos.Count -ne 4 -or $photos[0] -notlike '*\1.jpg' -or $photos[1] -notlike '*\2.jpg' -or
    $photos[2] -notlike '*\10.jpg' -or $photos[3] -notlike '*\nested\test.png') {throw "scan $photos"}
for ($i=0;$i -lt 520;$i++) { [IO.File]::WriteAllText("$sub/$i.jpg",'test') }
try {
    $scan.Invoke($null,@([string[]]@($album),$watch.Stop.Token,$watch))
    throw 'scan not canceled'
} catch { if ($_.Exception.GetBaseException() -isnot [OperationCanceledException]) {throw} }
if ($read.Invoke($null,@()).Length -ne 5) {throw 'partial import'}
'PASS recursive scan, filtering, natural order and cancel at first batch'
foreach ($count in 10000,100000) {
    $paths=[string[]]::new($count)
    for ($i=0;$i -lt $count;$i++) { $paths[$i]="$dir\missing\$i.jpg" }
    $timer=[Diagnostics.Stopwatch]::StartNew()
    $rows=$append.Invoke($null,@($null,$paths))
    $write=$timer.ElapsedMilliseconds
    $timer.Restart()
    $readback=$read.Invoke($null,@())
    if ($readback[-1].Paths[-1] -ne $paths[-1] -or ($readback.Paths.Count -ne ($count+6))) {throw 'large index'}
    "PASS $count path references write=$write ms read=$($timer.ElapsedMilliseconds) ms"
}
