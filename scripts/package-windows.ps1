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
$nativeBin = Join-Path $cacheRoot 'windows-build\Release\bin'
$nativeDll = Join-Path $nativeBin 'Yaiv.Native.dll'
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

function Get-VerifiedNativeHash([string]$Path) {
    $proof = "$Path.release-codecs.sha256"
    if (-not ((Test-Path -LiteralPath $Path -PathType Leaf) -and (Test-Path -LiteralPath $proof -PathType Leaf))) {
        throw "A verified full-codec build of '$Path' is required. Run build-windows.ps1 -Configuration Release -RequireReleaseCodecs."
    }
    $hash = (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash
    if ($hash -ne (Get-Content -LiteralPath $proof -Raw).Trim()) {
        throw "'$Path' changed after the full-codec build. Rebuild it with -RequireReleaseCodecs."
    }
    return $hash
}

function Stage-ThumbnailDll([string]$Name, [string]$Destination) {
    $dll = Join-Path $nativeBin "$Name.dll"
    $hash = Get-VerifiedNativeHash $dll
    $source = Join-Path $Destination "$Name.dll"
    Copy-Item -LiteralPath $dll -Destination $source
    # Check the staged snapshot in case a rebuild overlapped the copy.
    if ((Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash -ne $hash) {
        throw "'$dll' changed during staging."
    }
    return [PSCustomObject]@{
        Source = $source
        FileName = "$Name-$($hash.Substring(0,16).ToLowerInvariant()).dll"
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
        & (Join-Path $PSScriptRoot 'build-windows.ps1') -Configuration Release -SkipApp -RequireReleaseCodecs -WithDngReader
    }

    $dngHash = Get-VerifiedNativeHash (Join-Path $nativeBin 'Yaiv.Dng.dll')
    $nativeHash = Get-VerifiedNativeHash $nativeDll
    if ($nativeHash -ne (Get-Content (Join-Path $nativeBin 'Yaiv.Dng.dll.native.sha256') -Raw).Trim()) {
        throw 'Rebuild the native DLL and DNG reader together with -WithDngReader.'
    }
    $svgHash = Get-VerifiedNativeHash (Join-Path $nativeBin 'Yaiv.Svg.exe')
    $vectorHash = Get-VerifiedNativeHash (Join-Path $nativeBin 'Yaiv.Vector.exe')
    $svgNoticeHash = Get-VerifiedNativeHash (Join-Path $nativeBin 'resvg.txt')
    $vectorNoticeHash = Get-VerifiedNativeHash (Join-Path $nativeBin 'stet.txt')
    $gprHash = Get-VerifiedNativeHash (Join-Path $nativeBin 'Yaiv.Gpr.exe')

    # Publish triggers WinRT precompilation and the WinUI XBF/PRI staging
    # targets. The installer supplies the .NET runtime separately.
    Write-Host 'Publishing the Release x64 application with ReadyToRun...'
    Invoke-Checked 'dotnet' @('publish', $appProject, '-c', 'Release', '-r', 'win-x64',
        '-p:Platform=x64', "-p:Version=$Version", "-p:YaivNativeBinDir=$nativeBin",
        '-p:PublishReadyToRun=true', '--self-contained', 'false', '-o', $stageDir)

    foreach ($name in @('Yaiv.exe', 'Yaiv.Native.dll', 'Yaiv.Gpr.exe', 'licenses/gopro-vc5.txt', 'Yaiv.Svg.exe', 'licenses/resvg.txt', 'Yaiv.Vector.exe', 'licenses/stet.txt', 'App.xbf', 'MainWindow.xbf', 'Yaiv.pri',
        'Yaiv.dll', 'Yaiv.Associations.exe', 'Yaiv.Associations.exe.config',
        'WinRT.Runtime.dll', 'Microsoft.WinUI.dll', 'Controls\SettingsWindow.xbf',
        'Controls\ImageViewer.xbf', 'Controls\WelcomeView.xbf', 'Assets\app-icon.ico', 'Assets\app-icon-512.png')) {
        if (-not (Test-Path -LiteralPath (Join-Path $stageDir $name) -PathType Leaf)) {
            throw "The staged application is missing '$name'."
        }
    }
    if ((Get-FileHash -LiteralPath (Join-Path $stageDir 'Yaiv.Native.dll') -Algorithm SHA256).Hash -ne $nativeHash) {
        throw 'Staging copied a different native DLL than the verified full-codec build.'
    }
    if ((Get-FileHash -LiteralPath (Join-Path $stageDir 'Yaiv.Gpr.exe') -Algorithm SHA256).Hash -ne $gprHash) {
        throw 'Staging copied a different GoPro decoder than the verified full-codec build.'
    }
    if ((Get-FileHash -LiteralPath (Join-Path $stageDir 'Yaiv.Svg.exe')).Hash -ne $svgHash -or
        (Get-FileHash -LiteralPath (Join-Path $stageDir 'licenses/resvg.txt')).Hash -ne $svgNoticeHash) {
        throw 'Staged SVG renderer or notices did not match the verified build.'
    }
    if ((Get-FileHash -LiteralPath (Join-Path $stageDir 'Yaiv.Vector.exe')).Hash -ne $vectorHash -or
        (Get-FileHash -LiteralPath (Join-Path $stageDir 'licenses/stet.txt')).Hash -ne $vectorNoticeHash) {
        throw 'Staged vector renderer or notices did not match the verified build.'
    }
    if ((Get-FileHash -LiteralPath (Join-Path $stageDir 'Yaiv.Dng.dll')).Hash -ne $dngHash) {
        throw 'DNG reader differs from the tested build.'
    }
    # Yaiv.Native imports VCOMP140 even on machines without Visual Studio.
    # Use the app-local x64 redistributable only, never a System32 copy.
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (!$vs) { throw 'Visual C++ x64 build tools not found.' }
    $openmp = Get-ChildItem -Path "$vs\VC\Redist\MSVC\*\x64\Microsoft.VC*.OpenMP\vcomp140.dll" -File |
        Sort-Object { $_.VersionInfo.FileVersionRaw } -Descending | Select-Object -First 1
    if (!$openmp) { throw 'Missing Visual C++ x64 OpenMP redistributable.' }
    $runtime = Join-Path $stageDir 'vcomp140.dll'
    Copy-Item -LiteralPath $openmp.FullName -Destination $runtime
    $signature = Get-AuthenticodeSignature -LiteralPath $runtime
    if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -notmatch '(^|,\s*)O=Microsoft Corporation(,|$)') {
        throw 'Invalid Microsoft OpenMP redistributable signature.'
    }
    $codecShare = Join-Path $cacheRoot 'vcpkg-installed\x64-windows-static\share'
    $notices = Join-Path $stageDir 'licenses'
    $null = New-Item -ItemType Directory -Path $notices -Force
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'dng/NOTICE.txt') -Destination (Join-Path $notices 'adobe-dng.txt')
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

    $jpegThumbnail = Stage-ThumbnailDll 'Yaiv.JpegThumbnail' $packageDir
    $astroRawThumbnail = Stage-ThumbnailDll 'Yaiv.AstroRawThumbnail' $packageDir
    $avifWebpThumbnail = Stage-ThumbnailDll 'Yaiv.AvifWebpThumbnail' $packageDir
    $pngThumbnail = Stage-ThumbnailDll 'Yaiv.PngThumbnail' $packageDir
    $tiffThumbnail = Stage-ThumbnailDll 'Yaiv.TiffThumbnail' $packageDir
    $extendedThumbnail = Stage-ThumbnailDll 'Yaiv.ExtendedThumbnail' $packageDir
    $photoshopThumbnail = Stage-ThumbnailDll 'Yaiv.PhotoshopThumbnail' $packageDir
    $iscc = Get-InnoCompiler
    $runtimeInstaller = Get-DotNetRuntimeInstaller $DotNetRuntimeInstaller $tempDir
    $baseName = "Yaiv-Setup-$Version-x64"
    $buildOutput = Join-Path $packageDir 'installer'
    $null = New-Item -ItemType Directory -Path $buildOutput, $OutputDir -Force
    $innoScript = Join-Path $repoRoot 'installer\yaiv.iss'
    Write-Host "Compiling the installer with $iscc..."
    # Version the protected payload independently of the viewer directory.
    # DLL filenames already contain the staged SHA-256 prefixes.
    $identity = @($jpegThumbnail, $astroRawThumbnail, $avifWebpThumbnail, $pngThumbnail,
        $tiffThumbnail, $extendedThumbnail, $photoshopThumbnail) | ForEach-Object { $_.FileName }
    $identity += @($gprHash, $svgHash, $vectorHash, (Get-FileHash -LiteralPath $runtime -Algorithm SHA256).Hash)
    $stream = [IO.MemoryStream]::new([Text.Encoding]::UTF8.GetBytes(($identity -join '|')))
    try {
        $buildId = (Get-FileHash -InputStream $stream -Algorithm SHA256).Hash.Substring(0,16).ToLowerInvariant()
    } finally {
        $stream.Dispose()
    }
    # Bind the exact viewer file set to this installer. Keep the digest in
    # the same registry scope as the app for relocation across versions.
    $manifest = Join-Path $buildOutput 'Yaiv.Files.sha256'
    $rows = @(
        foreach ($item in Get-ChildItem -LiteralPath $stageDir -File -Recurse) {
            $relative = $item.FullName.Substring($stageDir.TrimEnd('\').Length + 1)
            '{0}|{1}' -f (Get-FileHash -LiteralPath $item.FullName -Algorithm SHA256).Hash, $relative
        }
        '{0}|LICENSE' -f (Get-FileHash -LiteralPath (Join-Path $repoRoot 'LICENSE') -Algorithm SHA256).Hash
        foreach ($item in Get-ChildItem -LiteralPath (Join-Path $repoRoot 'installer\format-icons') -Filter '*.ico' -File) {
            '{0}|format-icons\{1}' -f (Get-FileHash -LiteralPath $item.FullName -Algorithm SHA256).Hash, $item.Name
        }
    )
    [IO.File]::WriteAllLines($manifest, [string[]]($rows | Sort-Object), [Text.UTF8Encoding]::new($true))
    # These entries are release payload hashes, never a user's uninstall log.
    # Only personal installations own the local shell payload.
    $knownManifest = Join-Path $buildOutput 'Yaiv.Known.sha256'
    $published = Get-Content -LiteralPath (Join-Path $repoRoot 'installer\legacy-files.sha256') -Encoding UTF8
    $personalManifest = Join-Path $buildOutput 'Yaiv.Personal.sha256'
    $personalRows = $rows
    foreach ($provider in @($jpegThumbnail, $astroRawThumbnail, $avifWebpThumbnail, $pngThumbnail,
            $tiffThumbnail, $extendedThumbnail, $photoshopThumbnail)) {
        $personalRows += '{0}|shell\{1}' -f (Get-FileHash -LiteralPath $provider.Source -Algorithm SHA256).Hash, $provider.FileName
    }
    foreach ($helper in 'Yaiv.Gpr.exe', 'Yaiv.Svg.exe', 'Yaiv.Vector.exe', 'vcomp140.dll') {
        $personalRows += '{0}|shell\{1}' -f (Get-FileHash -LiteralPath (Join-Path $stageDir $helper) -Algorithm SHA256).Hash, $helper
    }
    [IO.File]::WriteAllLines($personalManifest, [string[]]($personalRows | Sort-Object), [Text.UTF8Encoding]::new($true))
    $knownRows = @($published) + $personalRows
    [IO.File]::WriteAllLines($knownManifest, [string[]]($knownRows | Sort-Object -Unique), [Text.UTF8Encoding]::new($true))
    $defines = @("/DKnownManifest=$knownManifest", "/DViewerManifest=$manifest", "/DPersonalManifest=$personalManifest", "/DBuildId=$buildId", "/DMyAppVersion=$Version", "/DStageDir=$stageDir", "/DOutputDir=$buildOutput",
        "/DOutputBaseFilename=Yaiv.ViewerSetup", "/DDotNetRuntimeInstaller=$runtimeInstaller",
        "/DJpegThumbnailSource=$($jpegThumbnail.Source)", "/DJpegThumbnailFileName=$($jpegThumbnail.FileName)",
        "/DAstroRawThumbnailSource=$($astroRawThumbnail.Source)", "/DAstroRawThumbnailFileName=$($astroRawThumbnail.FileName)",
        "/DAvifWebpThumbnailSource=$($avifWebpThumbnail.Source)", "/DAvifWebpThumbnailFileName=$($avifWebpThumbnail.FileName)",
        "/DPngThumbnailSource=$($pngThumbnail.Source)", "/DPngThumbnailFileName=$($pngThumbnail.FileName)",
        "/DTiffThumbnailSource=$($tiffThumbnail.Source)", "/DTiffThumbnailFileName=$($tiffThumbnail.FileName)",
        "/DExtendedThumbnailSource=$($extendedThumbnail.Source)", "/DExtendedThumbnailFileName=$($extendedThumbnail.FileName)",
        "/DPhotoshopThumbnailSource=$($photoshopThumbnail.Source)", "/DPhotoshopThumbnailFileName=$($photoshopThumbnail.FileName)")
    Invoke-Checked $iscc ($defines + @('/DSharedThumbnailSetup=1', $innoScript))
    $sharedInstaller = Join-Path $buildOutput 'Yaiv.ShellSetup.exe'
    Invoke-Checked $iscc ($defines + @("/DSharedInstaller=$sharedInstaller", $innoScript))

    $viewerInstaller = Join-Path $buildOutput 'Yaiv.ViewerSetup.exe'
    $scopeScript = Join-Path $repoRoot 'installer\setup-scope.iss'
    Invoke-Checked $iscc @("/DMyAppVersion=$Version", "/DViewerInstaller=$viewerInstaller",
        "/DStageDir=$stageDir", "/DKnownManifest=$knownManifest",
        "/DOutputDir=$buildOutput", "/DOutputBaseFilename=$baseName", $scopeScript)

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
