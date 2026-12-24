# SPDX-License-Identifier: GPL-3.0-or-later
# Run explicitly for a reviewed stable installer only. Never create a replacement
# key implicitly: installed clients trust the key embedded in their own release.
param([Parameter(Mandatory)][string]$Installer)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$package = Get-Item -LiteralPath $Installer
[xml]$project = Get-Content (Join-Path $root 'src/Yaiv.App/Yaiv.App.csproj') -Raw
$versions = $project.SelectNodes('/Project/PropertyGroup/Version')
if ($versions.Count -ne 1) { throw 'Expected exactly one project version.' }
$version = $versions[0].InnerText.Trim()
if ($version -notmatch '^\d+\.\d+\.\d+$' -or $package.Name -cne "Yaiv-Setup-$version-x64.exe") {
    throw 'This command only signs the current stable Windows x64 release.'
}
$source = Get-Content (Join-Path $root 'src/Yaiv.App/Settings/UpdateInstaller.cs') -Raw
if ($source -notmatch 'const string PublicKey = "([^"]+)"') { throw 'Missing update public key' }
$expected = $Matches[1]
$key = [Security.Cryptography.CngKey]::Open('Yaiv.GitHub.Release.P256.v1')
$signer = [Security.Cryptography.ECDsaCng]::new($key)
try {
    if ([Convert]::ToBase64String($signer.ExportSubjectPublicKeyInfo()) -cne $expected) { throw 'Wrong update key' }
    $hash = (Get-FileHash -LiteralPath $package.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    $payload = [Text.Encoding]::UTF8.GetBytes($package.Name + [char]10 + $hash)
    $algo = [Security.Cryptography.HashAlgorithmName]::SHA256
    $signature = $signer.SignData($payload,$algo)
    if (!$signer.VerifyData($payload,$signature,$algo)) { throw 'Signature check failed' }
    [IO.File]::WriteAllBytes($package.FullName + '.sig',$signature)
    "$hash  $($package.Name)" | Set-Content -LiteralPath ($package.FullName + '.sha256') -Encoding Ascii
} finally {
    $signer.Dispose()
    $key.Dispose()
}
