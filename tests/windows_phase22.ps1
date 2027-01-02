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
# Load an older 14-action profile. Preserve both custom keys and deliberately empty slots.
$legacy = $read.Bindings.GetType().GetMethod('Clone',$instance).Invoke($read.Bindings,@())
$legacy.Keys = [int[]](0,0,37,78,0,0,0,87,82,594,121,122,69,81)
$legacy.GetType().GetMethod('Normalize',$instance).Invoke($legacy,@())
if ($legacy.Keys.Length -ne 34 -or $legacy.Keys[33] -ne 588 -or $legacy.Keys[29] -ne 0 -or $legacy.Keys[4] -ne 0 -or $legacy.Keys[3] -ne 78 -or
    $legacy.Keys[13] -ne 81 -or $legacy.Keys[14] -ne 8 -or $legacy.AlternateKeys[3] -ne 34) { throw 'upgrade' }
$type = $legacy.GetType()
$action = $legacy.Mouse.GetType().GetElementType()
$names = $type.GetField('Names',$static).GetValue($null)
$groups = $type.GetField('Groups',$static).GetValue($null)
$actions = @($groups | ForEach-Object { $_.Item2 } | Sort-Object -Unique)
$keyActions = @([Enum]::GetNames($action) | Where-Object { $_ -notin 'None','MiddleHoldZoom' })
if ($actions.Count -ne $names.Length-1 -or (Compare-Object $keyActions @($actions | ForEach-Object { $_.ToString() }))) { throw 'action groups incomplete' }
foreach ($pair in @(@(8,'Gallery'),@(36,'First'),@(35,'Last'),@(322,'Tree'),@(335,'Open'),@(339,'SaveAs'),
                    @(336,'Print'),@(323,'CopyImage'),@(835,'CopyPath'),@(32,'PlayPause'),@(188,'PreviousFrame'),
                    @(190,'NextFrame'),@(544,'LiveStop'),@(77,'LiveMute'),@(76,'LiveCycle'),@(588,'LockRegion'),@(444,'Settings'),@(33,'Previous'),@(34,'Next'))) {
    if ($lookup.Invoke($legacy,@($pair[0])) -ne $pair[1]) { throw "wrong default for $($pair[1])" }
}
# Do not steal a previously assigned Shift+L when migrating a 33-action profile.
$custom = $type.GetMethod('Clone',$instance).Invoke($legacy,@())
$custom.Keys = [int[]]$legacy.Keys[0..32]
$custom.Keys[4] = 588
$type.GetMethod('Normalize',$instance).Invoke($custom,@())
if ($custom.Keys[33] -ne 0 -or $custom.Keys[4] -ne 588) { throw 'Shift+L conflict' }
$assign = $type.GetMethod('Assign',$instance)
$restore = $type.GetMethod('Restore',$instance)
$label = $type.GetMethod('Label',$instance)
function Set-TestKey([string]$name,[bool]$second,[int]$key) {
    $assign.Invoke($legacy,@([Enum]::Parse($action,$name),$second,$key))
}
function Restore-TestAction([string]$name) {
    $restore.Invoke($legacy,@([Enum]::Parse($action,$name)))
}
if ((Set-TestKey Next $true 13) -or (Set-TestKey Info $true 34)) { throw 'assign secondary' }
if ((Restore-TestAction Next) -notmatch '详细信息' -or $legacy.Keys[3] -ne 78 -or
    $legacy.AlternateKeys[3] -ne 13 -or $legacy.AlternateKeys[4] -ne 34) { throw 'restore must be atomic' }
if ((Set-TestKey Previous $false 13) -notmatch '下一张' -or (Set-TestKey Info $false 34) -notmatch '详细信息') { throw 'conflict' }
if ((Set-TestKey Info $true 0) -or (Restore-TestAction Next) -or $legacy.Keys[3] -ne 39 -or
    $legacy.AlternateKeys[3] -ne 34 -or $legacy.Keys[13] -ne 81 -or $legacy.Keys[4] -ne 0) { throw 'isolated restore' }
foreach ($n in 27,46,346,342,344) { if (!(Set-TestKey Info $true $n)) { throw "reserved $n" } }
foreach ($n in 13,187,191,219,222,833) { if (Set-TestKey Info $true $n) { throw "allowed $n" } }
$legacy.Escape = 'Close'
$legacy.Mouse[1] = 'Gallery'
$settings.Browse.Bindings = $legacy
if (!$settings.TrySave([ref]$err)) { throw $err }
$saved = $config.GetMethod('Load').Invoke($null,@()).Browse.Bindings
if ($saved.Escape -ne 'Close' -or $saved.Mouse[1] -ne 'Gallery' -or
    $label.Invoke($saved,@([Enum]::Parse($action,'Info'))) -ne 'Ctrl+Shift+A' -or
    $lookup.Invoke($saved,@(34)) -ne 'Next' -or $lookup.Invoke($saved,@(323)) -ne 'CopyImage') { throw 'extended bindings persistence' }
'PASS legacy upgrade, alternate shortcuts, conflicts, per-action restore, Escape, mouse and persistence'
if ($settings.Browse.FullScreenEdge -or $settings.Browse.FullScreenInfo -or
    [int]$settings.Browse.FullScreenFields -ne 63) { throw 'fullscreen defaults' }
$format = $type.GetMethod('Format',$static)
$symbols = @('0','1','2','3','4','5','6','7','8','9','*','+',',','-','.','/')
foreach ($mod in 0,256,512,768) {
    foreach ($vk in 96..111) {
        $key = $mod + $vk
        if ((Set-TestKey Fit $true $key) -or $lookup.Invoke($legacy,@($key)) -ne 'Fit' -or
            !$format.Invoke($null,@($key)).EndsWith("Num$($symbols[$vk-96])")) { throw "keypad $key" }
    }
}
if ((Set-TestKey Fit $false 304) -or (Set-TestKey Fit $true 352) -or
    (Set-TestKey FullScreenInfo $false 352) -notmatch '适应窗口' -or
    (Set-TestKey FullScreenInfo $false 72) -or !(Set-TestKey Fit $true 45)) { throw 'keypad conflict / Insert' }
$settings.Browse.Bindings = $legacy
$settings.Browse.FullScreenEdge = $true
$settings.Browse.FullScreenFields = 17
if (!$settings.TrySave([ref]$err)) { throw $err }
$prefs = $config.GetMethod('Load').Invoke($null,@()).Browse
if (!$prefs.FullScreenEdge -or $prefs.FullScreenInfo -or [int]$prefs.FullScreenFields -ne 17 -or
    $prefs.Bindings.Keys[29] -ne 72 -or $prefs.Bindings.Keys[5] -ne 304 -or
    $prefs.Bindings.AlternateKeys[5] -ne 352) { throw 'keypad / fullscreen persistence' }
'PASS keypad 64 chords, Ctrl+0 vs Ctrl+Num0, fullscreen fields and independent settings'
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
