# SPDX-License-Identifier: GPL-3.0-or-later
# Windows x64 pwsh (.NET 10); optional real Shell round-trip uses only a fresh test file.
param([Parameter(Mandatory)][string]$ViewerDll, [switch]$RecycleRoundTrip)
$ErrorActionPreference = 'Stop'
$viewer = Get-Item -LiteralPath $ViewerDll
$env:PATH = $viewer.DirectoryName + ';' + $env:PATH
$env:LOCALAPPDATA = $env:TEMP = $env:TMP = (New-Item -ItemType Directory -Path (Join-Path $PSScriptRoot "../.cache/phase22/test-$([guid]::NewGuid().ToString('N'))")).FullName
$app = [Reflection.Assembly]::LoadFrom($viewer.FullName)
$static = [Reflection.BindingFlags]'Static,Public,NonPublic'
$instance = [Reflection.BindingFlags]'Instance,Public,NonPublic'
$config = $app.GetType('Yaiv.App.Settings.AppSettings',$true)
$settings = $config.GetMethod('Load').Invoke($null,@())
$browse = $settings.Browse
if (!$browse.RememberWindow -or $browse.EnlargeSmall -or $browse.QuickRecycle) { throw 'defaults' }
$copy = $browse.Clone()
$copy.Bindings.Keys[4] = [int][char]'T'
$copy.Bindings.Mouse[0] = 'Close'
if ($browse.Bindings.Mouse[0] -ne 'ToggleZoom' -or $browse.Bindings.Keys[4] -ne 73) { throw 'cancel mutated defaults' }
$lookup = $copy.Bindings.GetType().GetMethod('Lookup',$instance)
if ($lookup.Invoke($copy.Bindings,@(343)) -ne 'Close' -or $lookup.Invoke($copy.Bindings,@(84)) -ne 'Info') { throw 'binding' }
$copy.QuickRecycle = $copy.EnlargeSmall = $true
$settings.Browse = $copy
$err = ''
if (!$settings.TrySave([ref]$err)) { throw $err }
$read = $config.GetMethod('Load').Invoke($null,@()).Browse
if ($read.Bindings.Mouse[0] -ne 'Close' -or $read.Bindings.Keys[4] -ne 84 -or !$read.QuickRecycle -or !$read.EnlargeSmall) { throw 'save' }
foreach ($bad in 343, 323, 46) {
    $read.Bindings.Keys[4] = $bad
    $read.Normalize()
    if ($read.Bindings.Keys[4] -ne 73) { throw 'duplicate, reserved or unsafe key accepted' }
}
'PASS preferences, cancel, remap, save/load, protected shortcuts'
$zip = $app.GetType('Yaiv.App.Imaging.ZipReadWindow',$true)
$rng = [Random]::new(22)
foreach ($len in 1,2000,262145,393216,2097152) {
    $data = [byte[]]::new($len)
    $rng.NextBytes($data)
    $stream = $zip.GetConstructors($instance)[0].Invoke(@([IO.MemoryStream]::new($data)))
    try {
        foreach ($i in 1..80) {
            $pos = $rng.Next($len+1)
            $stream.Position = $pos
            $want = $rng.Next(1,400000)
            $n = [Math]::Min($len-$pos,$want)
            $buffer = [byte[]]::new($want)
            if ($stream.Read($buffer,0,$want) -ne $n -or $stream.Position -ne $pos+$n -or
                [Convert]::ToBase64String($buffer,0,$n) -cne [Convert]::ToBase64String($data,$pos,$n)) { throw "zip seek $pos" }
        }
    } finally { $stream.Dispose() }
}
'PASS network ZIP cache, 400 random byte comparisons'
$book = $app.GetType('Yaiv.App.Imaging.ArchiveBook',$true)
$open = $book.GetMethod('Open')
$bad = [string](Join-Path $env:TEMP 'invalid.zip')
[IO.File]::WriteAllText($bad,'not an archive')
$rejected = $false
try { $open.Invoke($null,@($bad,$null,[Threading.CancellationToken]::None)).Dispose() }
catch { $rejected = $true }
if (!$rejected) {throw 'bad archive accepted'}
$seven = Join-Path $env:ProgramFiles '7-Zip\7z.exe'
if (Test-Path -LiteralPath $seven) {
    $sample = [string](Join-Path $env:TEMP '02.ppm')
    $archive = [string](Join-Path $env:TEMP 'private.cbz')
    [IO.File]::WriteAllText($sample,'P3 1 1 255 77 44 12')
    & $seven a -tzip -pfixture -mem=AES256 $archive $sample |Out-Null
    if ($LASTEXITCODE) {throw 'fixture creation'}
    $asked = $false
    try { $open.Invoke($null,@($archive,$null,[Threading.CancellationToken]::None)).Dispose() }
    catch { $asked = $_.Exception.GetBaseException().GetType().Name -match 'Password' }
    if (!$asked) { throw 'expected password prompt' }
    $b = $open.Invoke($null,@($archive,'fixture',[Threading.CancellationToken]::None))
    try {
        if (!$book.GetMethod('CompleteIndex',$instance).Invoke($b,@()) -or
            (Get-FileHash -LiteralPath $b.First).Hash -ne (Get-FileHash -LiteralPath $sample).Hash) { throw 'encrypted archive' }
    } finally { $b.Dispose() }
    'PASS malformed archive rejected and password-protected ZIP decoded'
}
$recycle = $app.GetType('Yaiv.App.Interop.RecycleBin',$true)
$guard = [Activator]::CreateInstance($app.GetType('Yaiv.App.Interop.RecycleGuard',$true))
if ($guard.PreDeleteItem(128,0) -ne 0 -or $guard.PreDeleteItem(0,0) -ge 0 -or $guard.PreDeleteItem(128,0) -ge 0) {throw 'recycle guard'}
if ($recycle.GetMethod('SupportsRecycleBin').Invoke($null,@('\\server\share\sample.jpg'))) {throw 'network'}
'PASS reject permanent delete and UNC'
if ($RecycleRoundTrip) {
    $path = Join-Path $env:TEMP "recycle-$([guid]::NewGuid()).ppm"
    $data = [Text.Encoding]::ASCII.GetBytes('P3 1 1 255 12 34 56')
    $file = [IO.File]::Open($path,'CreateNew')
    try { $file.Write($data) } finally { $file.Dispose() }
    $before = (Get-FileHash -LiteralPath $path).Hash
    $now = [DateTime]::UtcNow
    $result = $recycle.GetMethod('MoveToRecycleBin').Invoke($null,@([string]$path,[IntPtr]::Zero,$true))
    $gone = !(Test-Path -LiteralPath $path)
    if ($gone) {
        $restored = $recycle.GetMethod('RestoreAsync').Invoke($null,@([string]$path,$now,$null)).GetAwaiter().GetResult()
        if (!$restored.Succeeded -or (Get-FileHash -LiteralPath $path).Hash -ne $before) {throw "restore $restored"}
    }
    if (!$result.Succeeded -or !$gone) {throw "recycle $result gone=$gone"}
    'PASS Shell recycle and restore with SHA-256'
}
