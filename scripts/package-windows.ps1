# SPDX-License-Identifier: GPL-3.0-or-later
[CmdletBinding()]
param(
    [string]$Version,
    [switch]$SkipNative,
    [switch]$SkipInno,
    [string]$OutputDir,
    [string]$DotNetRuntimeInstaller
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$repoRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$cacheRoot = Join-Path $repoRoot '.cache'
$appProject = Join-Path $repoRoot 'src\Yaiv.App\Yaiv.App.csproj'
$nativeDll = Join-Path $cacheRoot 'windows-build\Release\bin\Yaiv.Native.dll'
$nativeProof = "$nativeDll.release-codecs.sha256"
if (-not $Version) {
    [xml]$project = Get-Content -LiteralPath $appProject -Raw
    $Version = $project.SelectSingleNode('/Project/PropertyGroup/Version').InnerText.Trim()
}
if ($Version -notmatch '\A[0-9]+(\.[0-9]+){1,3}(-[0-9A-Za-z.-]+)?(\+[0-9A-Za-z.-]+)?\z') {
    throw "Invalid installer version '$Version'."
}

if (-not $OutputDir) {
    $OutputDir = Join-Path $cacheRoot 'dist'
}
$OutputDir = [IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDir))
$OutputDir = $OutputDir.TrimEnd('\')
$cachePrefix = $cacheRoot + '\'
if (-not $OutputDir.StartsWith($cachePrefix, [StringComparison]::OrdinalIgnoreCase)) {
    throw 'OutputDir must be a directory under the repository .cache folder.'
}

function Invoke-Checked([string]$File, [string[]]$Arguments) {
    & $File @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "'$File' failed with exit code $LASTEXITCODE."
    }
}

function Get-InnoCompiler {
    $compiler = Get-Command ISCC.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($compiler) {
        return $compiler.Source
    }
    foreach ($root in @((Join-Path $env:LOCALAPPDATA 'Programs'), ${env:ProgramFiles(x86)}, $env:ProgramFiles)) {
        if ($root) {
            $candidate = Join-Path $root 'Inno Setup 6\ISCC.exe'
            if (Test-Path -LiteralPath $candidate -PathType Leaf) {
                return $candidate
            }
        }
    }
    throw 'Inno Setup 6 (ISCC.exe) was not found.'
}

function Assert-DotNetRuntimeSignature([string]$Path) {
    $file = Get-Item -LiteralPath $Path
    if ($file.PSIsContainer -or $file.Length -le 0) {
        throw "The .NET runtime installer is not a non-empty file: $Path"
    }
    $signature = Get-AuthenticodeSignature -LiteralPath $file.FullName
    if ($signature.Status -ne 'Valid' -or $null -eq $signature.SignerCertificate -or
        $signature.SignerCertificate.Subject -notmatch '(^|,\s*)O=Microsoft Corporation(,|$)') {
        throw "The .NET runtime installer must have a valid Microsoft signature: $Path ($($signature.Status))."
    }
    if ($file.VersionInfo.ProductName -notmatch '\.NET Runtime - 10\.[0-9]+\.[0-9]+ \(x64\)$') {
        throw "The signed file is not a .NET 10 x64 runtime installer: $Path ($($file.VersionInfo.ProductName))."
    }
    Write-Host "Verified $($file.VersionInfo.ProductName), signed by $($signature.SignerCertificate.Subject): $($file.FullName)"
}

function Get-DotNetRuntimeInstaller([string]$Override, [string]$DownloadDirectory) {
    if ($Override) {
        $path = (Resolve-Path -LiteralPath $Override).Path
        Assert-DotNetRuntimeSignature $path
        return $path
    }

    $prereqs = Join-Path $cacheRoot 'prereqs'
    $cached = Join-Path $prereqs 'dotnet-runtime-10-win-x64.exe'
    if (-not (Test-Path -LiteralPath $cached)) {
        $null = New-Item -ItemType Directory -Path $prereqs -Force
        $download = Join-Path $DownloadDirectory 'dotnet-runtime-10-win-x64.exe'
        $urls = @(
            'https://aka.ms/dotnet/10.0/dotnet-runtime-win-x64.exe',
            'https://download.microsoft.com/download/ffd45c1d-8bfb-4336-b17b-9b4d099046f1/820034e4-4b5b-422a-80a6-8b3ffafbf58d/dotnet-runtime-10.0.15-win-x64.exe'
        )
        foreach ($url in $urls) {
            Write-Host "Downloading the .NET 10 x64 runtime from $url"
            & curl.exe --fail --location --silent --connect-timeout 8 --max-time 120 --output $download $url
            if ($LASTEXITCODE -eq 0) {
                break
            }
        }
        if ($LASTEXITCODE -ne 0) {
            throw 'Could not download the Microsoft .NET 10 x64 runtime. Supply an official installer with -DotNetRuntimeInstaller.'
        }

        Assert-DotNetRuntimeSignature $download
        try {
            [IO.File]::Move($download, $cached)
        }
        catch [IO.IOException] {
            if (-not (Test-Path -LiteralPath $cached -PathType Leaf)) {
                throw
            }
        }
    }

    Assert-DotNetRuntimeSignature $cached
    return $cached
}

# Each invocation builds into an empty staging folder, so old dependencies cannot leak into a new installer.
$packageDir = Join-Path $cacheRoot ('package-stage\' + [Guid]::NewGuid().ToString('N'))
$stageDir = Join-Path $packageDir 'app'
$tempDir = Join-Path $packageDir 'temp'
$null = New-Item -ItemType Directory -Path $stageDir, $tempDir -Force
$oldTemp = $env:TEMP
$oldTmp = $env:TMP
$env:TEMP = $tempDir
$env:TMP = $tempDir
try {
    if (-not $SkipNative) {
        Write-Host 'Building the Release native DLL...'
        & (Join-Path $PSScriptRoot 'build-windows.ps1') -Configuration Release -SkipApp -RequireReleaseCodecs
    }

    if (-not ((Test-Path -LiteralPath $nativeDll -PathType Leaf) -and
              (Test-Path -LiteralPath $nativeProof -PathType Leaf))) {
        throw 'A verified full-codec native build is required. Run build-windows.ps1 -Configuration Release -RequireReleaseCodecs.'
    }
    $nativeHash = (Get-Content -LiteralPath $nativeProof -Raw).Trim()
    if ((Get-FileHash -LiteralPath $nativeDll -Algorithm SHA256).Hash -ne $nativeHash) {
        throw 'The native DLL changed after the full-codec build. Rebuild it with -RequireReleaseCodecs.'
    }

    # The WinUI build output includes the unpackaged app's XBF pages and PRI index.
    Write-Host 'Staging the Release x64 application...'
    Invoke-Checked 'dotnet' @('build', $appProject, '-c', 'Release', '-p:Platform=x64', '-o', $stageDir)

    foreach ($name in @('Yaiv.exe', 'Yaiv.Native.dll', 'App.xbf', 'MainWindow.xbf', 'Yaiv.pri',
        'Controls\SettingsWindow.xbf', 'Assets\app-icon.ico', 'Assets\app-icon-512.png')) {
        if (-not (Test-Path -LiteralPath (Join-Path $stageDir $name) -PathType Leaf)) {
            throw "The staged application is missing '$name'."
        }
    }
    if ((Get-FileHash -LiteralPath (Join-Path $stageDir 'Yaiv.Native.dll') -Algorithm SHA256).Hash -ne $nativeHash) {
        throw 'Staging copied a different native DLL than the verified full-codec build.'
    }
    $codecShare = Join-Path $cacheRoot 'vcpkg-installed\x64-windows-static\share'
    $notices = Join-Path $stageDir 'licenses'
    $null = New-Item -ItemType Directory -Path $notices -Force
    foreach ($port in Get-ChildItem -LiteralPath $codecShare -Directory) {
        $copyright = Join-Path $port.FullName 'copyright'
        if (Test-Path -LiteralPath $copyright -PathType Leaf) {
            Copy-Item -LiteralPath $copyright -Destination (Join-Path $notices "$($port.Name).txt")
        }
    }
    foreach ($symbol in Get-ChildItem -LiteralPath $stageDir -Filter '*.pdb' -File -Recurse) {
        Remove-Item -LiteralPath $symbol.FullName -Force
    }
    Write-Host "Verified staging: $stageDir"

    if ($SkipInno) {
        return
    }

    $iscc = Get-InnoCompiler
    $runtimeInstaller = Get-DotNetRuntimeInstaller $DotNetRuntimeInstaller $tempDir
    $baseName = "Yaiv-Setup-$Version-x64"
    $buildOutput = Join-Path $packageDir 'installer'
    $null = New-Item -ItemType Directory -Path $buildOutput, $OutputDir -Force
    $innoScript = Join-Path $repoRoot 'installer\yaiv.iss'
    Write-Host "Compiling the installer with $iscc..."
    Invoke-Checked $iscc @("/DMyAppVersion=$Version", "/DStageDir=$stageDir", "/DOutputDir=$buildOutput",
        "/DOutputBaseFilename=$baseName", "/DDotNetRuntimeInstaller=$runtimeInstaller", $innoScript)

    $compiled = Get-Item -LiteralPath (Join-Path $buildOutput "$baseName.exe")
    if ($compiled.Length -le 0) {
        throw 'ISCC produced an empty installer.'
    }
    $installerPath = Join-Path $OutputDir $compiled.Name
    Move-Item -LiteralPath $compiled.FullName -Destination $installerPath -Force
    $installer = Get-Item -LiteralPath $installerPath
    Write-Host ('Installer: {0} ({1:N2} MB)' -f $installer.FullName, ($installer.Length / 1MB))
}
finally {
    $env:TEMP = $oldTemp
    $env:TMP = $oldTmp
}
