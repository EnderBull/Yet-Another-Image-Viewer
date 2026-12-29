# SPDX-License-Identifier: GPL-3.0-or-later
# Offline checks against the built viewer. Run with pwsh on .NET 10 or later.
# Uses a memory bitmap only. No printer, driver or spooler is required.
param([Parameter(Mandatory)][string] $ViewerDll)
$ErrorActionPreference = 'Stop'
$assembly = [Reflection.Assembly]::LoadFrom((Resolve-Path -LiteralPath $ViewerDll).Path)
$printer = $assembly.GetType('Yaiv.App.Interop.DesktopPhotoPrinter', $true)
$pageType = $assembly.GetType('Yaiv.App.Interop.PrinterSettings+Page', $true)
$binding = [Reflection.BindingFlags]'NonPublic,Static'
$fit = $printer.GetMethod('FitPage', $binding)
$flatten = $printer.GetMethod('FlattenOnWhite', $binding)
$draw = $printer.GetMethod('DrawPhoto', $binding)

function Assert-PrintLayout($Page, [int]$Width, [int]$Height, [bool]$Fill, [int]$Scale, [string]$Expected) {
    $box = $fit.Invoke($null, @($Width, $Height, $Page, $Fill, $Scale))
    $actual = $box.Item1, $box.Item2, $box.Item3, $box.Item4 -join ','
    if ($actual -ne $Expected) { throw "Expected layout $Expected, got $actual" }
}

# The printable rectangle starts after the hardware margins. The printer DC
# already uses that origin, so margins must not be applied a second time.
$portrait = [Activator]::CreateInstance($pageType, @(1200, 1700, 100, 100, 1000, 1500, 600, 600))
$landscape = [Activator]::CreateInstance($pageType, @(1700, 1200, 100, 100, 1500, 1000, 600, 600))
$asymmetric = [Activator]::CreateInstance($pageType, @(1000, 1500, 0, 0, 1000, 1500, 300, 600))
Assert-PrintLayout $portrait 200 100 $false 100 '0,500,1000,500'
Assert-PrintLayout $landscape 100 200 $false 100 '500,0,500,1000'
Assert-PrintLayout $portrait 200 100 $true 100 '-1000,0,3000,1500'
Assert-PrintLayout $portrait 100 100 $false 65 '175,425,650,650'
Assert-PrintLayout $landscape 100 100 $false 200 '-250,-500,2000,2000'
Assert-PrintLayout $asymmetric 100 100 $false 100 '125,0,750,1500'
Assert-PrintLayout $portrait 16384 1 $false 100 '0,749,1000,1'

[byte[]]$pixels = 0,0,0,0, 0,64,127,127, 5,10,15,255
$flatten.Invoke($null, @($pixels, $false))
if (($pixels -join ',') -ne '255,255,255,255,128,192,255,255,5,10,15,255') { throw 'White background mismatch' }
[byte[]]$gray = 0,0,255,255, 0,0,0,0
$flatten.Invoke($null, @($gray, $true))
if (($gray -join ',') -ne '76,76,76,255,255,255,255,255') { throw 'Grayscale mismatch' }

# Exercise the exact GDI drawing routine without starting a document.
Add-Type -AssemblyName System.Drawing
$canvas = [Drawing.Bitmap]::new(4, 4, [Drawing.Imaging.PixelFormat]::Format32bppRgb)
try {
    $graphics = [Drawing.Graphics]::FromImage($canvas)
    try {
        $graphics.Clear([Drawing.Color]::White)
        $dc = $graphics.GetHdc()
        try {
            [byte[]]$colors = 0,0,255,255, 0,255,0,255, 255,0,0,255, 0,0,0,255
            $target = [ValueTuple]::Create(1, 1, 2, 2)
            $draw.Invoke($null, @($dc, $colors, 2, 2, $target))
        } finally { $graphics.ReleaseHdc($dc) }
    } finally { $graphics.Dispose() }
    foreach ($expected in @(@(0,0,'FFFFFF'), @(1,1,'FF0000'), @(2,1,'00FF00'), @(1,2,'0000FF'), @(2,2,'000000'))) {
        $color = $canvas.GetPixel($expected[0], $expected[1]).ToArgb() -band 0xFFFFFF
        if ($color.ToString('X6') -ne $expected[2]) { throw "Wrong print pixel at $expected" }
    }
} finally { $canvas.Dispose() }
'Print layout, white background, grayscale and in-memory GDI drawing passed.'
