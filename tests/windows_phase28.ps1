# SPDX-License-Identifier: GPL-3.0-or-later
# Windows 11 / pwsh. Sends messages only to a separate viewer with a private profile.
using namespace System.Windows.Automation
param([Parameter(Mandatory)][string]$ViewerExe,
      [ValidateRange(-1,2)][int]$GalleryMode = -1)
$ErrorActionPreference = 'Stop'
$exe = Get-Item -LiteralPath $ViewerExe
$trialDir = (New-Item -ItemType Directory -Path (Join-Path $PSScriptRoot "../.cache/phase28/test-$([guid]::NewGuid())")).FullName
$env:LOCALAPPDATA = $env:TEMP = $env:TMP = $trialDir
$profileDir = (New-Item -ItemType Directory -Path "$trialDir/YetAnotherImageViewer").FullName
$settings = "$profileDir/settings.json"
@{ Browse = @{
    CheckForUpdates = $false
    SingleInstance = $false
    RememberWindow = $true
    WindowDisplay = $(if ($GalleryMode -lt 0) { 2 } else { $GalleryMode })
    FullScreenInfo = $true
    FullScreenEdge = $true
    Bindings = @{ Keys = @(0,0,37,39,73,96,0,87,82,594,121,122,69,343,8,36,35,84,0,0,335,339,336,323,835,32,188,190,444,72) }
} } | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $settings
foreach ($name in 'a','b') {
    [IO.File]::WriteAllText("$trialDir/$name.ppm","P6 180 120 255" + [char]10 + ('abc' * 21600))
}
[IO.File]::WriteAllText("$trialDir/c.jpg",'invalid')
Add-Type -AssemblyName UIAutomationClient,UIAutomationTypes
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class ViewTrial {
    [StructLayout(LayoutKind.Sequential)]
    struct Gui {public int size, flags; public IntPtr active, focus, capture, owner, move, caret; public int l,t,r,b;}
    [DllImport("user32.dll")] static extern bool GetGUIThreadInfo(uint thread, ref Gui info);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out int pid);
    [DllImport("user32.dll")] static extern bool PostMessage(IntPtr h, int msg, int key, int flags);
    [DllImport("user32.dll")] static extern int MapVirtualKey(int key, int mode);
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
    [DllImport("user32.dll")] public static extern bool IsZoomed(IntPtr h);
    [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int w, int height, uint flags);
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr h, out Rect rect);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll", EntryPoint="GetWindowLongPtrW")]
    static extern IntPtr GetWindowLongPtr(IntPtr h, int index);
    public static bool Topmost(IntPtr h) => (GetWindowLongPtr(h,-20).ToInt64() & 8) != 0;
    [DllImport("dwmapi.dll")] static extern int DwmGetWindowAttribute(IntPtr h, int key, out int value, int size);
    static bool Cloaked(IntPtr h) => DwmGetWindowAttribute(h,14,out int value,4) == 0 && value != 0;
    static bool HasPicture(int pid) {
        IntPtr w = IntPtr.Zero;
        while ((w = FindWindowEx(IntPtr.Zero,w,"Static",null)) != IntPtr.Zero) {
            GetWindowThreadProcessId(w,out int owner);
            if (owner == pid && IsWindowVisible(w) && !Cloaked(w)) return true;
        }
        return false;
    }
    // Sample the transition itself. A final bounds assertion alone misses
    // a transient shrink or a frame that disappears with the main window.
    public static void WatchTransition(IntPtr h, int pid, int ms, double minWidth) {
        var clock = System.Diagnostics.Stopwatch.StartNew();
        long hiddenSince = -1;
        while (clock.ElapsedMilliseconds < ms) {
            GetWindowThreadProcessId(h,out int owner);
            if (owner != pid || !GetWindowRect(h,out Rect r)) throw new Exception("lost test window");
            if (r.right-r.left < minWidth) throw new Exception("transient shrink: "+(r.right-r.left));
            if (Cloaked(h) && !HasPicture(pid) && Cloaked(h)) {
                if (hiddenSince < 0) hiddenSince = clock.ElapsedMilliseconds;
                if (clock.ElapsedMilliseconds-hiddenSince >= 8) throw new Exception("no visible picture or gallery");
            } else hiddenSince = -1;
            System.Threading.Thread.Sleep(2);
        }
        if (!IsWindowVisible(h) || Cloaked(h) || HasPicture(pid)) throw new Exception("unfinished window transition");
    }
    [DllImport("user32.dll", CharSet=CharSet.Unicode)]
    static extern IntPtr FindWindowEx(IntPtr h, IntPtr c, string name, string title);
    [StructLayout(LayoutKind.Sequential)]
    struct Rect { public int left, top, right, bottom; }
    // The top-level window can span the monitor while WinUI still reserves
    // the restored window's first row. Compare the real content in screen pixels.
    public static void AssertFullscreenContent(IntPtr h) {
        var content = FindWindowEx(h,IntPtr.Zero,"Microsoft.UI.Content.DesktopChildSiteBridge",null);
        if (content == IntPtr.Zero || !GetWindowRect(h,out Rect window) || !GetWindowRect(content,out Rect view))
            throw new Exception("fullscreen content not found");
        if (view.left != window.left || view.top != window.top || view.right != window.right || view.bottom != window.bottom)
            throw new Exception($"fullscreen insets: {view.left-window.left},{view.top-window.top},{window.right-view.right},{window.bottom-view.bottom}");
    }
    [DllImport("user32.dll")] static extern int GetWindowRgn(IntPtr h, IntPtr region);
    [DllImport("gdi32.dll")] static extern IntPtr CreateRectRgn(int x, int y, int r, int b);
    [DllImport("gdi32.dll")] static extern int GetRgnBox(IntPtr region, out Rect rect);
    [DllImport("gdi32.dll")] static extern bool DeleteObject(IntPtr handle);
    // The backing HWND can be the entire work area. Check the actual cropped image too.
    public static string VisibleRegion(IntPtr h) {
        IntPtr region = CreateRectRgn(0,0,0,0);
        try {
            if (GetWindowRgn(h,region) == 0) return "unclipped";
            if (GetRgnBox(region,out Rect r) == 0) throw new Exception("Invalid window region");
            return $"{r.left},{r.top},{r.right-r.left},{r.bottom-r.top}";
        } finally { DeleteObject(region); }
    }
    [DllImport("user32.dll")] static extern short GetAsyncKeyState(int key);
    static bool Modified() => GetAsyncKeyState(16)<0 || GetAsyncKeyState(17)<0 || GetAsyncKeyState(18)<0 ||
                              GetAsyncKeyState(91)<0 || GetAsyncKeyState(92)<0;
    public static void Key(IntPtr root, int pid, int key) {
        // A posted key still sees physical modifiers. Never release them or
        // turn a test shortcut into a different command while another app is in use.
        for (int i=0; i<100 && Modified(); ++i) System.Threading.Thread.Sleep(40);
        if (Modified()) throw new Exception("modifier still held, skipped test key");
        var info = new Gui {size=Marshal.SizeOf<Gui>()};
        uint thread = GetWindowThreadProcessId(root, out int owner);
        if (owner != pid || thread == 0 || !GetGUIThreadInfo(thread, ref info)) throw new Exception("Wrong viewer");
        if (info.focus == IntPtr.Zero)
            info.focus = FindWindowEx(root, IntPtr.Zero, "Microsoft.UI.Content.DesktopChildSiteBridge", null);
        if (info.focus == IntPtr.Zero ||
            GetWindowThreadProcessId(info.focus, out int target) == 0 || target != pid)
            throw new Exception("No viewer input window");
        IntPtr h = info.focus;
        int flags = 1 | (MapVirtualKey(key, 0) << 16);
        if (!PostMessage(h,256,key,flags) || !PostMessage(h,257,key,flags | unchecked((int)0xc0000000)))
            throw new Exception("PostMessage failed");
    }
}
"@
function Find-Control([string]$name) {
    $root.FindFirst([TreeScope]::Descendants,[PropertyCondition]::new([AutomationElement]::NameProperty,$name))
}
function Read-Resolution {
    $text = $root.FindFirst([TreeScope]::Descendants,[PropertyCondition]::new([AutomationElement]::AutomationIdProperty,'PhotoResolution'))
    if ($text) { $text.Current.Name }
}
function Send-TrialKey([int]$key, [int]$delay = 380) {
    [ViewTrial]::Key($trial.MainWindowHandle,$trial.Id,$key)
    Start-Sleep -Milliseconds $delay
    $trial.Refresh()
    if ($trial.HasExited) { throw 'unexpected exit' }
}
function Assert-Title([string]$expected) {
    for ($i = 0; $i -lt 25; $i++) {
        if ($root.Current.Name.StartsWith($expected)) { return }
        Start-Sleep -Milliseconds 40
    }
    throw "Line $($MyInvocation.ScriptLineNumber) expected $expected, got $($root.Current.Name)"
}
function Assert-GalleryRestored {
    Assert-Title (Split-Path $trialDir -Leaf)
    for ($i = 0; $i -lt 20; $i++) {
        if ($root.Current.BoundingRectangle.Equals($galleryBounds)) {
            if ([ViewTrial]::Topmost($trial.MainWindowHandle)) { throw 'gallery left on top' }
            return
        }
        Start-Sleep -Milliseconds 30
    }
    throw "Gallery bounds changed from $galleryBounds to $($root.Current.BoundingRectangle)"
}
function Start-TrialViewer {
    Start-Process $exe.FullName -WorkingDirectory $exe.DirectoryName -ArgumentList ('"' + $trialDir + '/b.ppm"') -WindowStyle Hidden -PassThru
}
function Wait-TrialViewer {
    for ($i=0; $i -lt 150; $i++) {
        Start-Sleep -Milliseconds 80
        $trial.Refresh()
        if ($trial.HasExited) { throw 'startup failed' }
        if ($trial.MainWindowTitle.StartsWith('b.ppm - ')) { break }
    }
    Start-Sleep -Milliseconds 620
    [AutomationElement]::FromHandle($trial.MainWindowHandle)
}
function Close-TrialViewer {
    if (!$trial.HasExited) {
        $null = $trial.CloseMainWindow()
        if (!$trial.WaitForExit(6000)) { throw 'test window did not close' }
    }
    if ($trial.ExitCode) { throw "exit code $($trial.ExitCode)" }
}
$trial = Start-TrialViewer
try {
    $root = Wait-TrialViewer
    $fullBounds = $root.Current.BoundingRectangle
    Assert-Title 'b.ppm'
    if ($GalleryMode -in -1,2) { [ViewTrial]::AssertFullscreenContent($trial.MainWindowHandle) }
    if ($GalleryMode -ge 0) {
        Send-TrialKey 27 600
        Assert-Title (Split-Path $trialDir -Leaf)
        $h = $trial.MainWindowHandle
        foreach ($box in @(@(63,92,920,600),@(10,10,1280,1320),@(77,76,2048,860),@(0,0,0,0))) {
            $max = $box[2] -eq 0
            if ($max) { $null = [ViewTrial]::ShowWindow($h,3) }
            elseif (![ViewTrial]::SetWindowPos($h,[IntPtr]::Zero,$box[0],$box[1],$box[2],$box[3],20)) {
                throw 'could not resize the gallery'
            }
            Start-Sleep -Milliseconds 480
            $galleryBounds = $root.Current.BoundingRectangle
            if ([ViewTrial]::IsZoomed($h) -ne $max) { throw 'wrong initial gallery state' }
            foreach ($key in 13,27) {
                [ViewTrial]::Key($h,$trial.Id,$key)
                $minWidth = if ($max -and $GalleryMode -eq 2) { $fullBounds.Width-2 } else { 0 }
                [ViewTrial]::WatchTransition($h,$trial.Id,650,$minWidth)
                if ($key -eq 13) {
                    Assert-Title 'b.ppm'
                    $bounds = $root.Current.BoundingRectangle
                    if ($GalleryMode -eq 2 -and !$bounds.Equals($fullBounds)) { throw 'wrong fullscreen bounds' }
                    if ($GalleryMode -eq 2) { [ViewTrial]::AssertFullscreenContent($h) }
                    if ($GalleryMode -eq 1 -and [ViewTrial]::VisibleRegion($h) -eq 'unclipped') { throw 'missing frame clip' }
                    if ($GalleryMode -eq 0 -and !$bounds.Equals($galleryBounds)) { throw 'ordinary window moved' }
                }
            }
            Assert-GalleryRestored
            if ([ViewTrial]::IsZoomed($h) -ne $max) { throw 'gallery changed state' }
            "PASS mode=$GalleryMode gallery=$galleryBounds maximized=$max"
        }
        return
    }
    if ((Read-Resolution) -ne '180 × 120') { throw 'resolution missing' }
    Send-TrialKey 72
    if (Read-Resolution) { throw 'overlay did not hide' }
    Send-TrialKey 72
    Send-TrialKey 84
    # The drawer is animated and its thumbnail list is populated asynchronously.
    for ($i = 0; $i -lt 10; $i++) {
        $first = Find-Control 'a.ppm'
        $scroll = (Find-Control '当前目录图片').Current.BoundingRectangle
        if ($first -and $scroll -and !$scroll.IsEmpty -and
            [math]::Abs($scroll.Top - $first.Current.BoundingRectangle.Top) -le 2) { break }
        Start-Sleep -Milliseconds 60
    }
    if ($i -eq 10) { throw "first thumbnail is not top aligned ($scroll / $($first.Current.BoundingRectangle))" }
    $first.GetCurrentPattern([InvokePattern]::Pattern).Invoke()
    Start-Sleep -Milliseconds 400
    Assert-Title 'a.ppm'
    Send-TrialKey 84
    Send-TrialKey 82
    if ((Read-Resolution) -ne '120 × 180') { throw 'rotation did not update the overlay' }
    # A single Esc must reach the gallery, including when the overlay is open.
    Send-TrialKey 84
    Send-TrialKey 27
    Assert-Title (Split-Path $trialDir -Leaf)
    $galleryBounds = $root.Current.BoundingRectangle
    if ($galleryBounds.Equals($fullBounds)) { throw 'gallery is still fullscreen' }
    Send-TrialKey 13
    Assert-Title 'a.ppm'
    if (!$root.Current.BoundingRectangle.Equals($fullBounds)) { throw 'Esc lost the fullscreen selection' }
    Send-TrialKey 122
    Assert-Title 'a.ppm'
    if (!$root.Current.BoundingRectangle.Equals($galleryBounds)) { throw 'F11 did not exit fullscreen in the viewer' }
    if ([ViewTrial]::Topmost($trial.MainWindowHandle)) { throw 'ordinary viewer left on top' }
    Send-TrialKey 122
    [ViewTrial]::AssertFullscreenContent($trial.MainWindowHandle)
    Send-TrialKey 27
    Assert-GalleryRestored
    Send-TrialKey 35
    Send-TrialKey 13
    Assert-Title 'c.jpg'
    if (!$root.Current.BoundingRectangle.Equals($fullBounds)) { throw 'bad image lost fullscreen' }
    if (Read-Resolution) { throw 'stale overlay on error' }
    Send-TrialKey 27
    Assert-GalleryRestored
    Send-TrialKey 36
    Send-TrialKey 13 110
    Send-TrialKey 27
    Assert-GalleryRestored
    Send-TrialKey 13 650
    Assert-Title 'a.ppm'
    if (!$root.Current.BoundingRectangle.Equals($fullBounds)) { throw 'fullscreen not restored' }
    Send-TrialKey 8
    Assert-GalleryRestored
    Send-TrialKey 13 650
    Send-TrialKey 39
    Assert-Title 'b.ppm'
    Send-TrialKey 27
    Assert-GalleryRestored
    Send-TrialKey 13 650
    Assert-Title 'b.ppm'
    if (!$root.Current.BoundingRectangle.Equals($fullBounds)) { throw 'lost fullscreen after changing photo' }
    Send-TrialKey 121
    Assert-Title 'b.ppm'
    Send-TrialKey 27
    Assert-GalleryRestored
    Send-TrialKey 13
    Assert-Title 'b.ppm'
    $frameBounds = $root.Current.BoundingRectangle
    $frameRegion = [ViewTrial]::VisibleRegion($trial.MainWindowHandle)
    if ($frameRegion -eq 'unclipped') { throw 'borderless image region missing after reopen' }
    Send-TrialKey 122
    if (!$root.Current.BoundingRectangle.Equals($fullBounds)) { throw 'F11 from borderless did not enter fullscreen' }
    [ViewTrial]::AssertFullscreenContent($trial.MainWindowHandle)
    Send-TrialKey 122
    Assert-Title 'b.ppm'
    if (!$root.Current.BoundingRectangle.Equals($frameBounds) -or
        [ViewTrial]::VisibleRegion($trial.MainWindowHandle) -ne $frameRegion) {
        throw 'F11 did not restore borderless bounds'
    }
    if ([ViewTrial]::Topmost($trial.MainWindowHandle)) { throw 'borderless viewer left on top' }
    Send-TrialKey 122
    if (!$root.Current.BoundingRectangle.Equals($fullBounds)) { throw 'F11 did not re-enter fullscreen' }
    Send-TrialKey 27
    Assert-GalleryRestored
    $null = [ViewTrial]::ShowWindow($trial.MainWindowHandle, 3)
    Start-Sleep -Milliseconds 450
    $maxBounds = $root.Current.BoundingRectangle
    Send-TrialKey 13 650
    Assert-Title 'b.ppm'
    if (!$root.Current.BoundingRectangle.Equals($fullBounds)) { throw 'reopening after Esc lost fullscreen' }
    Send-TrialKey 27
    if (![ViewTrial]::IsZoomed($trial.MainWindowHandle) -or !$root.Current.BoundingRectangle.Equals($maxBounds)) {
        throw 'maximized gallery lost its placement'
    }
    $null = [ViewTrial]::ShowWindow($trial.MainWindowHandle, 9)
    Assert-GalleryRestored
    'PASS one Esc to gallery, F11, borderless, overlay, selection, rotation, bad image, quick return, changed photo and placement'

    # Have the application persist the monitor ID itself. A move to another
    # monitor during startup can override a presenter selected too early.
    Add-Type -AssemblyName System.Windows.Forms
    $other = [Windows.Forms.Screen]::AllScreens | Where-Object { !$_.Primary } | Select-Object -First 1
    if (!$other) { 'SKIP secondary display unavailable'; return }
    $work = $other.WorkingArea
    if (![ViewTrial]::SetWindowPos($trial.MainWindowHandle, [IntPtr]::Zero, $work.X, $work.Y,
                                  [int]($work.Width * .8), [int]($work.Height * .8), 20)) { throw 'move to secondary display failed' }
    Start-Sleep -Milliseconds 550
    $savedBounds = $root.Current.BoundingRectangle
} finally {
    Close-TrialViewer
}
$trial = Start-TrialViewer
try {
    $root = Wait-TrialViewer
    Assert-Title 'b.ppm'
    $bounds = $root.Current.BoundingRectangle
    $screen = $other.Bounds
    if ($bounds.X -ne $screen.X -or $bounds.Y -ne $screen.Y -or
        $bounds.Width -ne $screen.Width -or $bounds.Height -ne $screen.Height) {
        throw "expected fullscreen on $screen, got $bounds"
    }
    [ViewTrial]::AssertFullscreenContent($trial.MainWindowHandle)
    Send-TrialKey 122 650
    if (!$root.Current.BoundingRectangle.Equals($savedBounds)) { throw 'secondary display placement changed after F11' }
    "PASS secondary fullscreen $bounds and F11 back to $savedBounds"
} finally {
    Close-TrialViewer
}
