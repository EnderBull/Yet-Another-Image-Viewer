# SPDX-License-Identifier: GPL-3.0-or-later
# Run with pwsh on .NET 10. Uses a private workspace under .cache. Does not launch an installer.
param([Parameter(Mandatory)][string]$ViewerDll)
$ErrorActionPreference = 'Stop'
$viewer = Get-Item -LiteralPath $ViewerDll
$env:PATH = $viewer.DirectoryName + ';' + $env:PATH
$env:TEMP = $env:TMP = (New-Item -ItemType Directory -Path (Join-Path $PSScriptRoot "../.cache/phase21/test-$([guid]::NewGuid().ToString('N'))")).FullName
$lib = [Reflection.Assembly]::LoadFrom((Join-Path $viewer.DirectoryName 'SharpCompress.dll'))
$app = [Reflection.Assembly]::LoadFrom($viewer.FullName)
$book = $app.GetType('Yaiv.App.Imaging.ArchiveBook',$true)
$ready = $book.GetMethod('Ready',[Reflection.BindingFlags]'NonPublic,Static')
function Open-TestBook([string]$path,[string]$password) {
    $book.GetMethod('Open').Invoke($null,@($path,$password,[Threading.CancellationToken]::None))
}
$zip = Join-Path $env:TEMP 'comic.cbz'
$file = [IO.Compression.ZipFile]::Open($zip,'Create')
try {
    foreach ($name in 'Chapter/100.ppm','Chapter/10.ppm','Chapter/2.ppm','../escape.ppm','C:/other.ppm','book.zip','text.txt'){
        $stream = $file.CreateEntry($name).Open()
        try { $stream.Write([Text.Encoding]::ASCII.GetBytes("P3 1 1 255 100 200 0")) } finally { $stream.Dispose() }
    }
} finally { $file.Dispose() }
$before = (Get-FileHash $zip).Hash
$b = Open-TestBook $zip ''
try {
    $folder = $b.Folder
    if (@(Get-ChildItem $folder -File).Count -ne 1) {throw 'Opening delayed by full index'}
    if (!$book.GetMethod('CompleteIndex',[Reflection.BindingFlags]'NonPublic,Instance').Invoke($b,@())) {throw 'Missing index'}
    $paths = @(Get-ChildItem $folder -File | Sort-Object Name)
    if ($paths.Count -ne 3 -or $b.Label($b.First) -ne 'Chapter/2.ppm') { throw 'Unsafe paths or incorrect ordering' }
    if (($paths | Measure-Object Length -Sum).Sum -ne 0) {throw 'Eager decompression'}
    if (!$ready.Invoke($null,@($b.First)) -or !(Get-Item $b.First).Length -or (Get-Item $paths[2].FullName).Length) {throw 'Lazy read failed'}
} finally { $b.Dispose() }
if ((Test-Path $folder) -or (Get-FileHash $zip).Hash -ne $before) {throw 'Cleanup or original hash'}
"PASS archive ordering, filtering, on-demand page read, cleanup, original hash"
$type = $app.GetType('Yaiv.App.Settings.UpdatePackage',$true)
$payload = [Text.Encoding]::UTF8.GetBytes('fixture, never execute')
$hash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($payload)).ToLowerInvariant()
$doc = [Text.Json.JsonDocument]::Parse([string](@{tag_name='v9.9.9';draft=$false;prerelease=$false;assets=@(
    @{name='Yaiv-Setup-9.9.9-x64.exe';state='uploaded';size=$payload.Length;digest="sha256:$hash"},
    @{name='Yaiv-Setup-9.9.9-x64.exe.sig';state='uploaded'}
)}|ConvertTo-Json -Depth 5))
$pkg = $type.GetMethod('Parse',[Reflection.BindingFlags]'NonPublic,Static').Invoke($null,@($doc.RootElement))
$check = $type.GetMethod('Authentic',[Reflection.BindingFlags]'NonPublic,Instance')
$stream = [IO.MemoryStream]::new($payload)
if (!$type.GetProperty('Available',[Reflection.BindingFlags]'NonPublic,Instance').GetValue($pkg)) {throw 'Missing package'}
if ($check.Invoke($pkg,@($stream,[byte[]]::new(64)))) {throw 'Accepted unsigned package'}
$stream.Dispose()
$doc.Dispose()
"PASS update metadata and untrusted signature rejection"
