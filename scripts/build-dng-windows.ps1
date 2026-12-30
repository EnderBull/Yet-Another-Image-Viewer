# SPDX-License-Identifier: GPL-3.0-or-later
# Called from build-windows.ps1 after importing the x64 VS developer environment.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Dependencies)
$ErrorActionPreference = 'Stop'
$base = Join-Path $PSScriptRoot '../.cache/dng-reader'
$null = New-Item -ItemType Directory -Path $base -Force
$base = (Resolve-Path $base).Path
$inputDir = Join-Path $base 'src'
$build = Join-Path $base 'build'
$null = New-Item -ItemType Directory -Path $inputDir -Force

function Expand-VerifiedSource($name, $url, $hash, $members) {
    $archive = Join-Path $base $name
    $cached = Join-Path $PSScriptRoot "../.cache/vcpkg/downloads/$name"
    if (Test-Path -LiteralPath $cached) { $archive = $cached }
    if (!(Test-Path -LiteralPath $archive)) {
        $temp = "$archive.$([guid]::NewGuid()).part"
        curl.exe -fLsS --retry 2 --proto '=https' --proto-redir '=https' -o $temp $url
        if ($LASTEXITCODE -or (Get-FileHash $temp).Hash -ne $hash) { throw "Download or hash failure: $name" }
        Move-Item -LiteralPath $temp -Destination $archive
    }
    if ((Get-FileHash $archive).Hash -ne $hash) { throw "Unexpected archive: $archive" }
    tar.exe -xf $archive -C $inputDir @members
    if ($LASTEXITCODE) { throw "Cannot extract $name" }
}
Expand-VerifiedSource 'dng_sdk_1_7_1.zip' 'https://download.adobe.com/pub/adobe/dng/dng_sdk_1_7_1.zip' `
    '5366D9ABD0E623858573BFAF0291B5E352D704F51B322753A22F82AF3AE6E0C2' `
    @('dng_sdk_1_7_1/dng_sdk/source', 'dng_sdk_1_7_1/sample_files/01_jxl_linear_raw_integer.dng')
Expand-VerifiedSource 'LibRaw-LibRaw-0.22.3.tar.gz' 'https://codeload.github.com/LibRaw/LibRaw/tar.gz/refs/tags/0.22.3' `
    '7EDF96C5B70CFF88980A02AB0FC8AF125CB6A4A377985573C654439D9D02355C' @('LibRaw-0.22.3')

cmake -S "$PSScriptRoot/dng" -B $build -G Ninja -DCMAKE_BUILD_TYPE=Release "-DINPUT:PATH=$inputDir" "-DDEPS:PATH=$Dependencies"
if ($LASTEXITCODE) { throw 'DNG reader configuration failed' }
cmake --build $build --parallel 8
if ($LASTEXITCODE) { throw 'DNG reader build failed' }
