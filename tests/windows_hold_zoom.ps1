# SPDX-License-Identifier: GPL-3.0-or-later
# Windows x64, pwsh .NET 10. No window activation or synthetic input.
param([Parameter(Mandatory)][string]$ViewerDll)
$ErrorActionPreference = 'Stop'
$dll = Get-Item -LiteralPath $ViewerDll
$trial = New-Item -ItemType Directory -Path "$PSScriptRoot/../.cache/phase31hold/config-$([guid]::NewGuid())"
$env:LOCALAPPDATA = $env:TEMP = $env:TMP = $trial.FullName
$app = [Reflection.Assembly]::LoadFrom($dll.FullName)
$config = $app.GetType('Yaiv.App.Settings.AppSettings', $true)
$load = $config.GetMethod('Load')
$instance = [Reflection.BindingFlags]'Instance,NonPublic,Public'
$settings = $load.Invoke($null, @())
if (!$settings.Browse.ShowZoomMap -or $settings.Browse.ZoomMapOpacity -ne 1.0) { throw 'overview defaults' }
$binding = $settings.Browse.Bindings
$hold = $binding.GetType().GetProperty('HoldZoom', $instance)
if ($hold.GetValue($binding) -or $binding.Mouse[0] -ne 'ToggleZoom' -or
    $binding.HoldZoomFactor -ne 3 -or !$binding.HideCursorOnHold) { throw 'defaults' }
$dir = New-Item -ItemType Directory -Path "$trial/YetAnotherImageViewer" -Force
$browse = $settings.Browse
if (!$browse.LiveAutoPlay -or !$browse.LiveAutoMuted -or $browse.LivePhotoMuted -or !$browse.LiveHold -or
    $browse.LivePhotoEffect -ne 0 -or ($binding.Keys[30..32] -join ',') -ne '544,77,76') { throw 'live defaults' }
$legacy = $binding.Keys[0..29]
$legacy[4] = 77
$legacy[25] = 0
@{Browse=@{LiveAutoPlay=$false;LiveHold=$false;LiveAutoMuted=$false;LivePhotoMuted=$true;
    LivePhotoEffect=2;Bindings=@{Keys=$legacy;DragPictureOut=$true}}} |
    ConvertTo-Json -Depth 6 | Set-Content -LiteralPath "$dir/settings.json"
$custom = $load.Invoke($null, @()).Browse.Clone()
if ($custom.LiveAutoPlay -or $custom.LiveHold -or $custom.LiveAutoMuted -or !$custom.LivePhotoMuted -or
    $custom.LivePhotoEffect -ne 2 -or !$custom.Bindings.DragPictureOut -or
    ($custom.Bindings.Keys[4,25,30,31,32] -join ',') -ne '77,0,544,0,76') { throw 'live migration' }
'PASS independent live settings and legacy M/Space overrides'
foreach ($single in 'ToggleZoom', 'Next', 'None') {
    @{Browse=@{Bindings=@{Mouse=@('Info','None','Previous','Next',$single)}}} |
        ConvertTo-Json -Depth 6 | Set-Content -LiteralPath "$dir/settings.json"
    $settings = $load.Invoke($null, @())
    if ($settings.Browse.ZoomMapOpacity -ne 1.0) { throw 'legacy overview opacity' }
    $binding = $settings.Browse.Bindings
    if ($hold.GetValue($binding) -ne ($single -eq 'ToggleZoom') -or $binding.Mouse[0] -ne 'Info' -or
        $binding.Mouse[4] -ne $single -or $binding.HoldZoomFactor -ne 3) { throw "legacy $single" }
}
$binding.Mouse[4] = 'ToggleZoom'
$settings.Browse.ShowZoomMap = $false
foreach ($case in @(@(-0.5, 0.1), @(2.0, 1.0), @([double]::NaN, 1.0), @(0.374123456789, 0.374123456789))) {
    $settings.Browse.ZoomMapOpacity = $case[0]
    $settings.Browse.Normalize()
    if ($settings.Browse.Clone().ZoomMapOpacity -ne $case[1]) { throw "overview opacity $case" }
}
$binding.HoldZoomFactor = -1
$settings.Browse.Normalize()
if ($binding.HoldZoomFactor -ne 3) { throw 'invalid multiplier' }
foreach ($factor in 0, 2, 3, 4, 6, 8) {
    $binding.HoldZoomFactor = $factor
    $binding.HideCursorOnHold = ($factor -ne 4)
    $errorMessage = ''
    if (!$settings.TrySave([ref]$errorMessage)) { throw $errorMessage }
    $browse = $load.Invoke($null, @()).Browse
    if ($browse.ShowZoomMap -or $browse.ZoomMapOpacity -ne 0.374123456789) { throw 'overview preference did not persist' }
    $saved = $browse.Bindings
    $copy = $binding.GetType().GetMethod('Clone', $instance).Invoke($saved, @())
    if ($copy.HoldZoomFactor -ne $factor -or $copy.HideCursorOnHold -ne ($factor -ne 4) -or
        !$hold.GetValue($copy) -or $copy.Mouse[0] -ne 'Info') { throw "save/clone $factor" }
}
'PASS defaults, legacy left button, independent double click, overview opacity bounds, save and clone'

$left = $binding.GetType().GetProperty('LeftButtonIndex', $instance)
$choices = $binding.GetType().GetField('LeftButtonNames', [Reflection.BindingFlags]'NonPublic,Static').GetValue($null)
$allActions = [Enum]::GetValues($binding.Mouse[0].GetType())
$actions = @($allActions | Where-Object { $_ -ne 'MiddleHoldZoom' })
$middle = $binding.GetType().GetProperty('MiddleButtonIndex', $instance)
$middleNames = $binding.GetType().GetField('MiddleButtonNames', [Reflection.BindingFlags]'NonPublic,Static').GetValue($null)
foreach ($action in $allActions) {
    $binding.Mouse[1] = $action
    $index = $middle.GetValue($binding)
    if ($index -ge $middleNames.Length) { throw 'middle index' }
    $binding.Mouse[1] = 'None'
    $middle.SetValue($binding, $index)
    if ($binding.Mouse[1] -ne $action) { throw "middle remap: $action" }
}
$middle.SetValue($binding, [Array]::IndexOf($middleNames, '按住临时放大'))
if ($binding.Mouse[1] -ne 'MiddleHoldZoom' -or !$hold.GetValue($binding)) { throw 'dual hold' }
$binding.Mouse[2] = 'MiddleHoldZoom'
$settings.Browse.Normalize()
if ($binding.Mouse[2] -ne 'Previous') { throw 'middle gesture outside middle slot' }
'PASS all middle assignments, independent simultaneous bindings and invalid side gesture'
if ($choices.Length -ne $actions.Length+1) { throw 'left button options' }
foreach ($action in $actions) {
    $binding.Mouse[4] = $action
    $index = $left.GetValue($binding)
    $copy = $binding.GetType().GetMethod('Clone', $instance).Invoke($binding, @())
    $copy.Mouse[4] = 'None'
    $left.SetValue($copy, $index)
    if ($copy.Mouse[4] -ne $action -or $copy.DragPictureOut) { throw "left button remap: $action" }
}
$dragIndex = [Array]::IndexOf($choices, '拖出图片（复制）')
if ($dragIndex -lt 0) { throw 'new drag choice missing' }
$left.SetValue($binding, $dragIndex)
if (!$settings.TrySave([ref]$errorMessage)) { throw $errorMessage }
$reloaded = $load.Invoke($null, @()).Browse.Clone().Bindings
if ($reloaded.Mouse[1] -ne 'MiddleHoldZoom' -or !$reloaded.DragPictureOut -or $hold.GetValue($reloaded) -or $left.GetValue($reloaded) -ne $dragIndex -or
    $reloaded.Mouse[4] -ne 'None' -or $reloaded.Mouse[0] -ne 'Info') { throw 'drag mode persistence' }
$left.SetValue($reloaded, 0)
if ($reloaded.DragPictureOut -or $reloaded.Mouse[4] -ne 'None') { throw 'reset drag mode' }
'PASS all previous left actions, drag opt-in, independent double click, clone, save, reload and reset'

# A viewer drag must short-circuit the gallery's modifier and volume rules.
# A null event here ensures the decision never reads a modifier from the event.
$context = $app.GetType('Yaiv.App.Controls.GalleryDragContext', $true)
$tree = $app.GetType('Yaiv.App.Controls.FolderTreePanel', $true)
$policy = $tree.GetMethod('IsCopyDrop', [Reflection.BindingFlags]'NonPublic,Static')
$guard = [Func[string,bool]]{ param($path) $path -eq 'shown.png' }
$group = [System.Collections.Generic.IReadOnlyList[string][]]::new(1)
$group[0] = [string[]]@('shown.png')
$context::Begin($group, $guard)
try {
    if (!$policy.Invoke($null, @($null, 'test')) -or $context::Paths.Count -ne 1 -or
        !$context::DisplayedFileCheck.Invoke('shown.png') -or $context::DisplayedFileCheck.Invoke('other.png')) {
        throw 'viewer drag must only copy the displayed file'
    }
} finally { $context::End() }
if ($context::IsActive -or $null -ne $context::DisplayedFileCheck) { throw 'stale viewer drag' }
'PASS folder tree copy-only policy, displayed file check and drag cleanup'

$native = $app.GetType('Yaiv.App.Interop.NativeMethods', $true)
$type = $app.GetType('Yaiv.App.Interop.NativeViewport', $true)
$zoom = $type.GetMethod('MagnifiedAt', $instance)
$count = 0
foreach ($dpi in 1.0, 1.25, 1.5, 2.0) {
    foreach ($dims in @(@(6000,4000), @(3200,7200), @(320,180))) {
        $arg = @([Activator]::CreateInstance($type), [double]$dims[0], [double]$dims[1], (960*$dpi), (640*$dpi))
        $native.GetMethod('ViewportInit').Invoke($null, $arg)
        $view = $arg[0]
        $original = $view.PSObject.Copy()
        foreach ($factor in 0, 2, 3, 4, 6, 8) {
            $scale = if ($factor -eq 0) { 1.0 } else { $factor * $view.Scale }
            $lastX = $lastY = [double]::PositiveInfinity
            foreach ($t in -1.0, 0.0, 0.28, 0.5, 0.72, 1.0, 2.0) {
                $x = $t * $view.ViewWidth
                $y = $t * $view.ViewHeight
                $got = $zoom.Invoke($view, @($factor, $x, $y))
                if ([Math]::Abs($got.Scale-$scale) -gt 1e-8 -or
                    $got.OffsetX -gt $lastX -or $got.OffsetY -gt $lastY) { throw "zoom direction $count" }
                $lastX = $got.OffsetX
                $lastY = $got.OffsetY
                foreach ($axis in 'X','Y') {
                    $field = "Offset$axis"
                    $extent = if ($axis -eq 'X') { $view.ImageWidth * $scale - $view.ViewWidth }
                              else { $view.ImageHeight * $scale - $view.ViewHeight }
                    $anchor = if ($axis -eq 'X') { $x } else { $y }
                    $raw = $anchor - ($anchor - $view.$field) * $scale / $view.Scale
                    $expected = if ($extent -lt 0) { -$extent/2 } else { [Math]::Clamp($raw, -$extent, 0.0) }
                    if ([Math]::Abs($got.$field - $expected) -gt 0.50001) { throw "anchor/clamp $count $axis" }
                }
                $count++
            }
            if (!$view.Equals($original)) { throw 'source view changed during zoom' }
        }
    }
}
"PASS $count positions and factors, physical pixel anchors, edge clamps, source view unchanged"

# A narrow borderless window is a crop in a larger render plane.
$crop = $type.GetMethod('VisiblePart', $instance)
$fractions = $type.GetMethod('VisibleFractions', $instance)
foreach ($size in @(@(960.0,540.0), @(540.0,960.0))) {
    $arg = @([Activator]::CreateInstance($type), $size[0], $size[1], 2560.0, 1440.0)
    $native.GetMethod('ViewportInit').Invoke($null, $arg)
    $clipped = $crop.Invoke($arg[0], $size)
    $whole = $fractions.Invoke($clipped, @())
    if ($whole.Item1 -ne 0 -or $whole.Item2 -ne 0 -or $whole.Item3 -ne 1 -or $whole.Item4 -ne 1) {
        throw 'unexpected crop in fit mode'
    }
    foreach ($t in 0.0, 0.5, 1.0) {
        $magnified = $zoom.Invoke($clipped, @(4, ($size[0]*$t), ($size[1]*$t)))
        $f = $fractions.Invoke($magnified, @())
        if ($f.Item1 -ne 0.75*$t -or $f.Item2 -ne 0.75*$t -or
            ($f.Item3-$f.Item1) -ne 0.25 -or ($f.Item4-$f.Item2) -ne 0.25) { throw "visible area $t" }
    }
}
'PASS overview enabled by default, disabled on reload, 4x portrait and landscape crops track both edges and center'
