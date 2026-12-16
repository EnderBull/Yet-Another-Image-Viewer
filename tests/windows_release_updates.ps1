# SPDX-License-Identifier: GPL-3.0-or-later
# Offline tests for the built viewer. Run with pwsh on .NET 10 or later.
param([Parameter(Mandatory)][string] $ViewerDll)
$ErrorActionPreference = 'Stop'
$assembly = [Reflection.Assembly]::LoadFrom((Resolve-Path -LiteralPath $ViewerDll).Path)
$type = $assembly.GetType('Yaiv.App.Settings.PublishedRelease', $true)
$parse = $type.GetMethod('Parse', [Reflection.BindingFlags]'NonPublic,Static')
$newer = $type.GetMethod('IsNewerThan', [Reflection.BindingFlags]'NonPublic,Instance')
$download = $type.GetProperty('Download', [Reflection.BindingFlags]'NonPublic,Instance')

function Read-ReleaseFixture([string] $Tag, [array] $Assets = @(), [bool] $Draft = $false, [bool] $Preview = $false) {
    $json = @{tag_name=$Tag; assets=$Assets; draft=$Draft; prerelease=$Preview} | ConvertTo-Json -Depth 5
    $document = [System.Text.Json.JsonDocument]::Parse($json)
    try { $parse.Invoke($null, @($document.RootElement)) } finally { $document.Dispose() }
}

$local = [version]'1.3.1.0'
foreach ($tag in 'v1.3.1','1.3.1.0','v1.2.9','v1.3.2','v1.10.0','V2.0.0') {
    $release = Read-ReleaseFixture $tag
    $wantNew = $tag -in 'v1.3.2','v1.10.0','V2.0.0'
    if ($newer.Invoke($release, @($local)) -ne $wantNew) { throw "Version comparison failed for $tag" }
}
foreach ($row in @(
    @('v1.4.0', $true, $false), @('v1.4.0', $false, $true),
    @('v2.0.0-beta', $false, $false), @('v1.4', $false, $false),
    @('v2.0.0/other', $false, $false), @('', $false, $false)
)) {
    try { Read-ReleaseFixture $row[0] @() $row[1] $row[2] }
    catch {
        if ($_.Exception.GetBaseException() -is [IO.InvalidDataException]) { continue }
        throw
    }
    throw "Should reject $row"
}
$base = 'https://github.com/EnderBull/Yet-Another-Image-Viewer/releases'
$name = 'Yaiv-Setup-1.10.0-x64.exe'
foreach ($asset in @(
    @{name=$name; state='uploaded'; browser_download_url='https://invalid.example/fake'},
    @{name="$name.sha256"; state='uploaded'},
    @{name=$name; state='starter'},
    @{}
)) {
    $release = Read-ReleaseFixture 'v1.10.0' @($asset)
    $expected = if ($asset.name -eq $name -and $asset.state -eq 'uploaded') {
        "$base/download/v1.10.0/$name"
    } else { "$base/tag/v1.10.0" }
    if ($download.GetValue($release).AbsoluteUri -cne $expected) { throw "Expected $expected" }
}
$notify = $type.GetMethod('ShouldNotify', [Reflection.BindingFlags]'NonPublic,Instance')
$next = Read-ReleaseFixture 'v1.11.0'
if ($notify.Invoke($release, @('1.10.0')) -or !$notify.Invoke($next, @('1.10.0'))) {
    throw 'Ignoring one release must not hide the next one'
}
$info = $assembly.GetCustomAttributesData() | Where-Object {
    $_.AttributeType.Name -eq 'AssemblyInformationalVersionAttribute'
}
$localNumber = $assembly.GetName().Version.ToString(3)
$same = Read-ReleaseFixture "v$localNumber"
$isTest = $info.ConstructorArguments[0].Value.Split('+')[0].Contains('-')
if ($notify.Invoke($same, @('')) -ne $isTest) { throw 'Stable build after test build' }
'PASS version comparisons, ignored releases, test to stable upgrade, invalid releases and installer fallback'
