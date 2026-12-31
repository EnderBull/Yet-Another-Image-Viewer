# SPDX-License-Identifier: GPL-3.0-or-later
# Isolated settings and profile round-trip. No UI or user profile writes.
param([Parameter(Mandatory)][string]$ViewerDll)
$ErrorActionPreference='Stop'
$env:LOCALAPPDATA=$env:TEMP=$env:TMP=(New-Item -ItemType Directory -Path "$PSScriptRoot/../.cache/prefs-$([guid]::NewGuid())").FullName
$app=[Reflection.Assembly]::LoadFrom((Get-Item $ViewerDll).FullName)
$type=$app.GetType("Yaiv.App.Settings.PreferenceLibrary",$true)
$flags=[Reflection.BindingFlags]'Static,NonPublic'
$config=$app.GetType('Yaiv.App.Settings.AppSettings',$true)
$initial=$config.GetMethod('Load').Invoke($null,@())
$initial.Browse.WindowDisplay=2
$initial.Browse.LivePhotoEffect=2
$initial.Browse.AllowSmbDelete=$true
$initial.Browse.QuickSmbDelete=$true
$initial.Browse.QuickRecycle=$true
$initial.Browse.Bindings.DragPictureOut=$true
$initial.Browse.ZoomMapOpacity=0.39236
$initial.Browse.IgnoredRelease='private-version'
$initial.ThumbnailCache.CacheDirectory='D:\private-cache'
$initial.Gallery.PinnedFolders.Add('D:\private-images')
$initial.Cache.NormalCacheGiB=4.25
$export=$type.GetMethod('Export',$flags)
$import=$type.GetMethod('Import',$flags)
$text=$export.Invoke($null,@($initial)).ToJsonString()
if($text -match 'private|AllowSmbDelete|QuickRecycle|QuickSmbDelete|PinnedFolders|Directory|LastWindow'){throw 'private or privileged fields exported'}
$basis=$config.GetMethod('Load').Invoke($null,@())
$basis.ThumbnailCache.CacheDirectory='D:\local'
$target=$import.Invoke($null,@($basis,$text))
if($target.Browse.AllowSmbDelete -or $target.Browse.QuickRecycle -or $target.ThumbnailCache.CacheDirectory -ne 'D:\local' -or
   !$target.Browse.Bindings.DragPictureOut -or $target.Browse.ZoomMapOpacity -ne 0.39236 -or $target.Browse.WindowDisplay -ne 2 -or
   $target.Browse.LivePhotoEffect -ne 2 -or $target.Cache.NormalCacheGiB -ne 4.25 -or $basis.Browse.WindowDisplay -ne 0){throw 'roundtrip'}
if($export.Invoke($null,@($target)).ToJsonString() -ne $text){throw 'lossy profile'}
'PASS exact profile round-trip, local paths and delete permissions isolated'
foreach($bad in '{}','{"a":1,"a":3}',('x'*262145),$text.Replace('Preferences/1','Preferences/9'),
    $text.Replace('"WindowDisplay":2','"WindowDisplay":8'),$text.Replace('"WindowDisplay":2','"WindowDisplay":2,"QuickSmbDelete":true'),
    $text.Replace('"ZoomMapOpacity":0.39236','"ZoomMapOpacity":-1'),$text.Replace('"Keys25":32','"Keys25":77')){
    if($bad -eq $text){throw 'invalid fixture'}
    $rejected=$false
    try{$null=$import.Invoke($null,@($basis,$bad))}catch{$rejected=$true}
    if(!$rejected){throw 'accepted invalid settings'}
}
'PASS malformed, oversized, wrong version, unsafe, range and shortcut conflicts rejected'
