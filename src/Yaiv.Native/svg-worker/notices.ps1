# SPDX-License-Identifier: GPL-3.0-or-later
param([string]$Cargo, [string]$Output, [string]$Root = $PSScriptRoot)
$ErrorActionPreference = 'Stop'
$metadata = & $Cargo metadata --manifest-path "$Root/Cargo.toml" --locked --offline --format-version 1
if ($LASTEXITCODE) { throw 'Cannot enumerate the renderer dependencies.' }
$packages = ($metadata | ConvertFrom-Json).packages
$lines = foreach ($package in $packages | Sort-Object name,version) {
    if (!$package.source) { continue }
    $dir = Split-Path $package.manifest_path
    $files = Get-ChildItem -LiteralPath $dir -File | Where-Object Name -Match '^(LICENSE(-MIT|-URW-FONTS|-CMYK-PROFILE)?(\.md|\.txt)?|COPYRIGHT|NOTICE)$'
    if (!$files) { throw "Missing license notice for $($package.name)" }
    "=== $($package.name) $($package.version) ==="
    foreach ($file in $files) { Get-Content -LiteralPath $file.FullName -Raw -Encoding UTF8 }
}
Set-Content -LiteralPath $Output -Value $lines -Encoding UTF8
