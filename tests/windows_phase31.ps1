# SPDX-License-Identifier: GPL-3.0-or-later
# Windows 11 x64, pwsh. Requires an installed viewer registered for the current formats.
# Never invokes Confirm. Use -Preview to inspect two real Windows pickers without changing them.
param([Parameter(Mandatory)][string]$AssistantExe, [switch]$Preview)
$ErrorActionPreference = 'Stop'
$exe = Get-Item -LiteralPath $AssistantExe
if (Get-Process -Name Yaiv.Associations -ErrorAction SilentlyContinue) { throw 'Close the existing assistant before testing.' }
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
$ui = [Windows.Automation.AutomationElement]
$pc = [Windows.Automation.PropertyCondition]
$assembly = [Reflection.Assembly]::LoadFrom($exe.FullName)
$picker = $assembly.GetType('Yaiv.Associations.SettingsPicker', $true)
$names = $picker.GetMethod('MatchesName', [Reflection.BindingFlags]'NonPublic,Static')
$headings = $picker.GetMethod('MatchesHeading', [Reflection.BindingFlags]'NonPublic,Static')
foreach ($value in '盯帧','盯帧，新标记','盯帧, new') {
    if (!$names.Invoke($null,@($value))) { throw "Expected candidate $value" }
}
foreach ($value in '盯帧助手','盯帧, other','智能看图','盯帧 2') {
    if ($names.Invoke($null,@($value))) { throw "Unexpected candidate $value" }
}
foreach ($value in '为 .jpeg 文件选择默认应用','Choose a default app for .jpeg files') {
    if (!$headings.Invoke($null,@($value,'.jpeg'))) { throw "Expected heading $value" }
}
foreach ($value in '.jpeg2','test.jpeg','.jpeg.gz','.jpg','jpeg') {
    if ($headings.Invoke($null,@($value,'.jpeg'))) { throw "Unexpected heading $value" }
}
'PASS picker names and extension boundaries'
$source = Get-Content -LiteralPath "$PSScriptRoot/../installer/yaiv.iss" -Raw
$block = ($source -split '#dim Formats\[\d+\]')[1].Split('}')[0]
$expected = @([regex]::Matches($block,'\.\w+').Value) + @([regex]::Matches($source,'ValueName: "(\.cb[7rtz])"; ValueData: "Yaiv\.Comic\.') | ForEach-Object { $_.Groups[1].Value })
function Get-AssociationSnapshot {
    $type = $assembly.GetType('Yaiv.Associations.Association',$true)
    $rows = $type.GetMethod('ReadAll',[Reflection.BindingFlags]'Static,NonPublic').Invoke($null,@())
    foreach ($item in $rows) {
        $row = [ordered]@{}
        foreach ($prop in 'Extension','ProgId','Name','IsDefault','IsCommon') {
            $row[$prop] = $type.GetProperty($prop,[Reflection.BindingFlags]'Instance,NonPublic').GetValue($item)
        }
        [pscustomobject]$row
    }
}
$before = @(Get-AssociationSnapshot)
if ($expected.Count -ne $before.Count -or (Compare-Object $expected $before.Extension)) { throw 'Installer and assistant formats differ.' }
$available = @($before | Where-Object { !$_.IsDefault })
function Get-AssociationElement([string]$id) {
    $window.FindFirst('Descendants',$pc::new($ui::AutomationIdProperty,$id))
}
function Get-AssociationControl([string]$name) {
    $window.FindFirst('Descendants',$pc::new($ui::NameProperty,$name))
}
function Invoke-AssociationTestButton($control) {
    if (!$control -or !$control.Current.IsEnabled -or $control.Current.AutomationId -eq 'Confirm') { throw 'Unexpected button' }
    $control.GetCurrentPattern([Windows.Automation.InvokePattern]::Pattern).Invoke()
    Start-Sleep -Milliseconds 180
}
function Assert-AssociationSelection([int]$n) {
    if ((Get-AssociationElement 'SelectedLabel').Current.Name -ne "已选 $n 种") { throw "Unexpected count, expected $n" }
}
function Wait-AssociationIdle {
    for ($i=0; $i -lt 180; $i++) {
        Start-Sleep -Milliseconds 200
        if ((Get-AssociationControl '刷新').Current.IsEnabled) {return}
    }
    throw 'Assistant did not return'
}
$app = Start-Process -FilePath $exe.FullName -WorkingDirectory $exe.DirectoryName -WindowStyle Hidden -PassThru
try {
    for ($i=0; $i -lt 60; $i++) {
        Start-Sleep -Milliseconds 150
        $app.Refresh()
        if ($app.HasExited) {throw 'Early exit'}
        if ($app.MainWindowHandle -ne 0) { break }
    }
    $window = $ui::FromHandle($app.MainWindowHandle)
    Wait-AssociationIdle
    $tiles = $window.FindAll('Descendants',$pc::new($ui::ControlTypeProperty,[Windows.Automation.ControlType]::CheckBox))
    if ($tiles.Count -ne $expected.Count) {throw 'Wrong number of displayed file types'}
    foreach ($tile in $tiles) {
        if ($tile.Current.IsEnabled -ne ($tile.Current.Name -in $available.Extension)) { throw "State mismatch $($tile.Current.Name)" }
    }
    Assert-AssociationSelection 0
    Invoke-AssociationTestButton (Get-AssociationControl '全选未关联')
    Assert-AssociationSelection $available.Count
    Invoke-AssociationTestButton (Get-AssociationControl '反选')
    Assert-AssociationSelection 0
    Invoke-AssociationTestButton (Get-AssociationControl '常用图片')
    Assert-AssociationSelection @($available | Where-Object IsCommon).Count
    Invoke-AssociationTestButton (Get-AssociationControl '清空')
    Assert-AssociationSelection 0
    "PASS $($before.Count) formats, $($available.Count) available, select all / invert / common / clear"
    if ($available.Count -ge 2) {
        foreach ($item in $available[0..1]) {
            (Get-AssociationControl $item.Extension).GetCurrentPattern([Windows.Automation.TogglePattern]::Pattern).Toggle()
        }
        Start-Sleep -Milliseconds 200
        Assert-AssociationSelection 2
        $first = (Get-AssociationElement 'Apply').Current.BoundingRectangle
        Invoke-AssociationTestButton (Get-AssociationElement 'Apply')
        $confirm = Get-AssociationElement 'Confirm'
        if (!$confirm -or $confirm.Current.BoundingRectangle.IntersectsWith($first)) {throw 'Unsafe confirmation position'}
        if ((Get-AssociationElement 'Secondary').Current.Name -ne '返回修改') {throw 'Missing cancel'}
        Invoke-AssociationTestButton (Get-AssociationElement 'Secondary')
        Assert-AssociationSelection 2
        'PASS review and cancel, double-click separation'
        if ($Preview) {
            foreach ($stop in $true,$false) {
                $button = Get-AssociationElement 'Secondary'
                if ($button.Current.Name -ne '预演') {throw 'Not a preview'}
                $button.SetFocus()
                Invoke-AssociationTestButton $button
                if ($stop) {Invoke-AssociationTestButton (Get-AssociationElement 'Stop')}
                Wait-AssociationIdle
                $message = (Get-AssociationElement 'Status').Current.Name
                if (($stop -and $message -notmatch '停止') -or (!$stop -and $message -notmatch '预演通过 2 / 2')) { throw $message }
                "PASS $message"
            }
        }
    }
} finally {
    if (!$app.HasExited) { $null=$app.CloseMainWindow() }
    if (!$app.WaitForExit(6000)) {throw 'Assistant not closed'}
}
$after = @(Get-AssociationSnapshot)
if (Compare-Object $before $after -Property Extension,ProgId,Name) { throw 'Unexpected change in associations' }
'PASS all defaults unchanged'
