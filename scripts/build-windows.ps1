<#
.SYNOPSIS
    One-click Windows 11 build for Yet Another Image Viewer.

.DESCRIPTION
    1. Locates Visual Studio 2022 (BuildTools/Community/Pro/Enterprise) with the
       x64 C++ toolset via vswhere and imports the vcvars64.bat environment.
    2. Configures + builds the CMake project (Yaiv.Core, Yaiv.Native.dll, unit tests)
       with Ninja into <repo>\.cache\windows-build\<Configuration>.
    3. Runs the C++ unit tests with CTest (skip with -SkipTests).
    4. Builds src\Yaiv.App (WinUI 3, unpackaged) with dotnet; Yaiv.Native.dll is
       copied next to Yaiv.exe by the project file.

    No user-specific paths are hard-coded. Script text is ASCII on purpose so it
    parses identically in Windows PowerShell 5.1 and PowerShell 7.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\build-windows.ps1
.EXAMPLE
    pwsh scripts\build-windows.ps1 -Configuration Debug -Run
#>
[CmdletBinding()]
param(
    [ValidateSet('Debug', 'Release')]
    [string]$Configuration = 'Release',
    [switch]$SkipTests,
    [switch]$SkipApp,
    [switch]$RequireReleaseCodecs,
    [switch]$Run,
    [switch]$WithDngReader,
    [string]$DngReaderDll
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$BuildDir = Join-Path $RepoRoot ".cache\windows-build\$Configuration"
$AppProject = Join-Path $RepoRoot 'src\Yaiv.App\Yaiv.App.csproj'

function Write-Step([string]$Message) {
    Write-Host ''
    Write-Host "==> $Message" -ForegroundColor Cyan
}

function Invoke-Checked([string]$File, [string[]]$Arguments) {
    Write-Host "    $File $($Arguments -join ' ')" -ForegroundColor DarkGray
    & $File @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "'$File' failed with exit code $LASTEXITCODE"
    }
}

function Import-VsDevEnvironment {
    $vsPath = $null
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $vsPath = & $vswhere -latest -products * -version '[17.0,)' `
            -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
            -property installationPath | Select-Object -First 1
    }
    if (-not $vsPath) {
        # Fallback for restricted/sandboxed environments where vswhere COM enumeration is unavailable.
        $roots = @(${env:ProgramFiles}, ${env:ProgramFiles(x86)}) | Where-Object { $_ }
        $editions = @('Enterprise', 'Professional', 'Community', 'BuildTools')
        foreach ($root in $roots) {
            foreach ($edition in $editions) {
                $candidate = Join-Path $root "Microsoft Visual Studio\2022\$edition"
                if (Test-Path (Join-Path $candidate 'VC\Auxiliary\Build\vcvars64.bat')) {
                    $vsPath = $candidate
                    break
                }
            }
            if ($vsPath) { break }
        }
    }
    if (-not $vsPath) {
        throw 'No Visual Studio 2022 instance with the x64 C++ toolset was found.'
    }
    $vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat'
    if (-not (Test-Path $vcvars)) {
        throw "vcvars64.bat not found under '$vsPath'."
    }
    Write-Host "    Visual Studio: $vsPath"

    # Run vcvars64 in cmd and import the resulting environment into this session.
    # (No trailing backslashes inside quoted args: they would escape the closing quote.)
    $envDump = & cmd.exe /c "call `"$vcvars`" >nul 2>&1 && set"
    if ($LASTEXITCODE -ne 0) {
        throw 'vcvars64.bat failed.'
    }
    foreach ($line in $envDump) {
        $idx = $line.IndexOf('=')
        if ($idx -gt 0) {
            [Environment]::SetEnvironmentVariable($line.Substring(0, $idx), $line.Substring($idx + 1), 'Process')
        }
    }

    # VS ships CMake + Ninja; make sure they are reachable even if vcvars did not add them.
    $cmakeBin = Join-Path $vsPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin'
    $ninjaBin = Join-Path $vsPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja'
    foreach ($dir in @($cmakeBin, $ninjaBin)) {
        if ((Test-Path $dir) -and ($env:PATH -notlike "*$dir*")) {
            $env:PATH = "$dir;$env:PATH"
        }
    }
}

function Assert-Tool([string]$Name) {
    $cmd = Get-Command $Name -ErrorAction SilentlyContinue
    if (-not $cmd) {
        throw "'$Name' was not found on PATH."
    }
    Write-Host "    $Name -> $($cmd.Source)"
}

Write-Step "Repository: $RepoRoot  ($Configuration)"

Write-Step 'Importing Visual Studio x64 developer environment'
Import-VsDevEnvironment
Assert-Tool 'cl'
Assert-Tool 'cmake'
Assert-Tool 'ninja'

Write-Step 'Configuring CMake (Ninja)'
$requireCodecs = if ($RequireReleaseCodecs) { 'ON' } else { 'OFF' }
$cmakeArgs = @(
    '-S', $RepoRoot,
    '-B', $BuildDir,
    '-G', 'Ninja',
    "-DCMAKE_BUILD_TYPE=$Configuration",
    '-DYAIV_BUILD_TESTS=ON',
    '-DYAIV_BUILD_NATIVE=ON',
    "-DYAIV_REQUIRE_RELEASE_CODECS=$requireCodecs"
)
$vcpkgToolchain = Join-Path $RepoRoot '.cache\vcpkg\scripts\buildsystems\vcpkg.cmake'
$vcpkgInstalled = Join-Path $RepoRoot '.cache\vcpkg-installed'
if ((Test-Path $vcpkgToolchain) -and (Test-Path (Join-Path $vcpkgInstalled 'x64-windows-static'))) {
    Write-Host "    vcpkg static codecs: $vcpkgInstalled (x64-windows-static)" -ForegroundColor DarkGray
    $cmakeArgs += @(
        "-DCMAKE_TOOLCHAIN_FILE=$vcpkgToolchain",
        '-DVCPKG_TARGET_TRIPLET=x64-windows-static',
        '-DVCPKG_MANIFEST_INSTALL=OFF',
        "-DVCPKG_INSTALLED_DIR=$vcpkgInstalled"
    )
} elseif ($RequireReleaseCodecs) {
    throw 'Release codecs require the vcpkg toolchain and x64-windows-static packages. Follow the dependency setup in README.md.'
}
$rawSource = ''
if ($WithDngReader) {
    if ($DngReaderDll) { throw 'Choose either -WithDngReader or -DngReaderDll.' }
    & "$PSScriptRoot/build-dng-windows.ps1" -Dependencies "$vcpkgInstalled/x64-windows-static"
    $DngReaderDll = "$RepoRoot/.cache/dng-reader/build/Yaiv.Dng.dll"
    $rawSource = "$RepoRoot/.cache/dng-reader/src/LibRaw-0.22.3"
}
# Reset the CMake cache even when the previous build supplied a DLL.
$reader = ''
if ($DngReaderDll) {
    $reader = (Resolve-Path -LiteralPath $DngReaderDll -ErrorAction Stop).Path
}
# Only rotate the generated .cache build products, never the supplied component.
$stagedReader = Join-Path $BuildDir 'bin/Yaiv.Dng.dll'
foreach ($stale in @("$stagedReader.release-codecs.sha256", "$stagedReader.native.sha256")) {
    if (Test-Path -LiteralPath $stale) { Remove-Item -LiteralPath $stale }
}
if (!$reader -and (Test-Path -LiteralPath $stagedReader)) {
    Remove-Item -LiteralPath $stagedReader
}
$cmakeArgs += "-DYAIV_DNG_READER_DLL:FILEPATH=$reader"
$cmakeArgs += "-DYAIV_LIBRAW_SOURCE:PATH=$rawSource"
Invoke-Checked 'cmake' $cmakeArgs

Write-Step 'Building Yaiv.Core / native DLLs / unit tests'
Invoke-Checked 'cmake' @('--build', $BuildDir, '--config', $Configuration)

$NativeBinDir = Join-Path $BuildDir 'bin'
$NativeDll = Join-Path $NativeBinDir 'Yaiv.Native.dll'
if (-not (Test-Path $NativeDll)) {
    throw "Build finished but '$NativeDll' does not exist."
}
Write-Host "    Native DLL: $NativeDll"

if (-not $SkipTests) {
    Write-Step 'Running C++ unit tests (CTest)'
    Invoke-Checked 'ctest' @('--test-dir', $BuildDir, '--output-on-failure', '-C', $Configuration)
}

if ($WithDngReader) {
    $sample = "$RepoRoot/.cache/dng-reader/src/dng_sdk_1_7_1/sample_files/01_jxl_linear_raw_integer.dng"
    Invoke-Checked 'python' @("$PSScriptRoot/test_jxl_dng.py", $NativeDll, $sample, '--adobe-snow')
}
if ($RequireReleaseCodecs) {
    if ($WithDngReader) {
        $dng = Join-Path $NativeBinDir 'Yaiv.Dng.dll'
        $hash = (Get-FileHash -LiteralPath $dng).Hash
        if ($hash -ne (Get-FileHash -LiteralPath $reader).Hash) { throw 'DNG reader staging mismatch' }
        Set-Content -LiteralPath "$dng.native.sha256" -Value (Get-FileHash $NativeDll).Hash -Encoding Ascii
        Set-Content -LiteralPath "$dng.release-codecs.sha256" -Value $hash -Encoding Ascii
    }
    foreach ($name in @('Yaiv.Native.dll', 'Yaiv.Gpr.exe', 'Yaiv.Svg.exe', 'resvg.txt', 'Yaiv.Vector.exe', 'stet.txt', 'Yaiv.JpegThumbnail.dll', 'Yaiv.AstroRawThumbnail.dll', 'Yaiv.AvifWebpThumbnail.dll', 'Yaiv.PngThumbnail.dll', 'Yaiv.TiffThumbnail.dll', 'Yaiv.PhotoshopThumbnail.dll', 'Yaiv.ExtendedThumbnail.dll')) {
        $dll = Join-Path $NativeBinDir $name
        $hash = (Get-FileHash -LiteralPath $dll -Algorithm SHA256).Hash
        Set-Content -LiteralPath "$dll.release-codecs.sha256" -Value $hash -Encoding Ascii
    }
}

if (-not $SkipApp) {
    Write-Step 'Building Yaiv.App (WinUI 3, unpackaged)'
    Assert-Tool 'dotnet'
    Invoke-Checked 'dotnet' @(
        'build', $AppProject,
        '-c', $Configuration,
        '-p:Platform=x64',
        "-p:YaivNativeBinDir=$NativeBinDir"
    )

    $exe = Get-ChildItem -Path (Join-Path $RepoRoot 'src\Yaiv.App\bin') -Filter 'Yaiv.exe' -Recurse -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -like "*\$Configuration\*" } |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1
    if ($exe) {
        $nativeNextToExe = Join-Path $exe.DirectoryName 'Yaiv.Native.dll'
        if (-not (Test-Path $nativeNextToExe)) {
            Write-Warning "Yaiv.Native.dll was not copied next to $($exe.FullName)"
        }
        Write-Host ''
        Write-Host "App: $($exe.FullName)" -ForegroundColor Green
        if ($Run) {
            Start-Process -FilePath $exe.FullName
        }
    } else {
        Write-Warning 'Yaiv.exe not found under src\Yaiv.App\bin.'
    }
}

Write-Step 'Done'
