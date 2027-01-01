// SPDX-License-Identifier: GPL-3.0-or-later
using Windows.System;

namespace Yaiv.App.Settings;

// Stable numeric IDs for persisted mouse bindings. Append new actions at the end.
internal enum ViewAction
{
    None, ToggleZoom, Previous, Next, Info, Fit, Actual, Width, RotateRight, RotateLeft,
    Borderless, FullScreen, Edit, Close,
    Gallery, First, Last, Tree, LockView, AstroGrid, Open, SaveAs, Print, CopyImage, CopyPath,
    PlayPause, PreviousFrame, NextFrame, Settings, FullScreenInfo, LiveStop, LiveMute, LiveCycle, LockRegion,
    // Mouse-only gesture, outside the keyboard action table.
    MiddleHoldZoom = 1000
}

internal enum EscapeAction { Back, Close, None }

internal sealed class ViewerBindings
{
    internal static readonly string[] Names = ["无操作", "适应窗口 / 原大", "上一张", "下一张", "详细信息",
        "适应窗口", "原大 1:1", "适应宽度", "顺时针旋转", "逆时针旋转", "无边框", "全屏", "编辑", "关闭当前窗口",
        "返回缩略图库", "第一张", "最后一张", "目录树", "锁定缩放和位置", "天文九宫格", "打开图片", "另存为", "打印",
        "复制图片和原文件", "复制文件路径", "播放 / 暂停", "上一帧", "下一帧", "打开设置", "切换全屏图片信息",
        "停止实况并恢复原图", "实况静音 / 取消静音", "切换实况模式", "锁定翻图区域"];
    internal static readonly (string Title, ViewAction[] Actions)[] Groups =
    [
        ("图片导航", [ViewAction.Previous, ViewAction.Next, ViewAction.First, ViewAction.Last, ViewAction.Gallery]),
        ("缩放与旋转", [ViewAction.ToggleZoom, ViewAction.Fit, ViewAction.Actual, ViewAction.Width, ViewAction.LockView,
            ViewAction.LockRegion, ViewAction.RotateRight, ViewAction.RotateLeft]),
        ("显示与窗口", [ViewAction.Info, ViewAction.Tree, ViewAction.AstroGrid, ViewAction.Borderless,
            ViewAction.FullScreen, ViewAction.FullScreenInfo, ViewAction.Settings, ViewAction.Close]),
        ("文件与编辑", [ViewAction.Open, ViewAction.Edit, ViewAction.SaveAs, ViewAction.Print, ViewAction.CopyImage, ViewAction.CopyPath]),
        ("动图与实况照片", [ViewAction.PlayPause, ViewAction.PreviousFrame, ViewAction.NextFrame,
            ViewAction.LiveStop, ViewAction.LiveMute, ViewAction.LiveCycle])
    ];
    internal static readonly string[] EscapeNames = ["返回缩略图库（默认）", "直接关闭当前窗口", "无操作"];
    internal const int Middle = 1;
    internal bool MiddleHoldZoom => Mouse[Middle] == ViewAction.MiddleHoldZoom;
    internal static readonly string[] MiddleButtonNames = [Names[0], "按住临时放大", .. Names.Skip(1)];
    internal int MiddleButtonIndex
    {
        get => MiddleHoldZoom ? 1 : Mouse[Middle] == ViewAction.None ? 0 : (int)Mouse[Middle] + 1;
        set => Mouse[Middle] = value switch
        {
            0 => ViewAction.None,
            1 => ViewAction.MiddleHoldZoom,
            _ => (ViewAction)(value - 1)
        };
    }
    internal const int SingleClick = 4;
    internal static readonly string[] MouseNames = ["左键双击图片", "中键", "后退侧键", "前进侧键", "左键操作"];
    // Keep the saved action ID in slot 4. Only the left-button binding changes semantics.
    // Drag is a gesture, not an action that a key, middle button or side button can run.
    private const int DragIndex = 2;
    internal static readonly string[] LeftButtonNames =
        [Names[0], "按住临时放大", "拖出图片（复制）", .. Names.Skip(2)];
    public bool DragPictureOut { get; set; }
    internal int LeftButtonIndex
    {
        get
        {
            int action = (int)Mouse[SingleClick];
            return DragPictureOut ? DragIndex : action >= DragIndex ? action + 1 : action;
        }
        set
        {
            DragPictureOut = value == DragIndex;
            Mouse[SingleClick] = DragPictureOut ? ViewAction.None : (ViewAction)(value > DragIndex ? value - 1 : value);
        }
    }
    internal static readonly int[] HoldFactors = [2, 3, 4, 6, 8, 0];
    internal static readonly string[] HoldFactorNames = HoldFactors.Select(f => f == 0 ? "原始尺寸 1:1" : $"当前画面的 {f} 倍").ToArray();
    internal bool HoldZoom => Mouse[SingleClick] == ViewAction.ToggleZoom;
    public int HoldZoomFactor { get; set; } = 3;
    public bool HideCursorOnHold { get; set; } = true;
    private const int Ctrl = 256, Shift = 512;
    public int[] Keys { get; set; } = [0, 0, (int)VirtualKey.Left, (int)VirtualKey.Right, 'I', 0, 0, 'W',
        'R', Shift + 'R', (int)VirtualKey.F10, (int)VirtualKey.F11, 'E', Ctrl + 'W',
        (int)VirtualKey.Back, (int)VirtualKey.Home, (int)VirtualKey.End, Ctrl + 'B', 0, 0,
        Ctrl + 'O', Ctrl + 'S', Ctrl + 'P', Ctrl + 'C', Ctrl + Shift + 'C',
        (int)VirtualKey.Space, 188, 190, Ctrl + 188, 0, Shift + (int)VirtualKey.Space, 'M', 'L', Shift + 'L'];
    public int[] AlternateKeys { get; set; } = DefaultAlternates();
    private static int[] DefaultAlternates()
    {
        var result = new int[Names.Length];
        result[(int)ViewAction.Previous] = (int)VirtualKey.PageUp;
        result[(int)ViewAction.Next] = (int)VirtualKey.PageDown;
        return result;
    }
    public EscapeAction Escape { get; set; }
    public ViewAction[] Mouse { get; set; } = [ViewAction.ToggleZoom, ViewAction.None, ViewAction.Previous, ViewAction.Next, ViewAction.None];

    internal ViewerBindings Clone() => new()
    {
        Keys = [.. Keys], AlternateKeys = [.. AlternateKeys], Mouse = [.. Mouse], Escape = Escape,
        HoldZoomFactor = HoldZoomFactor, HideCursorOnHold = HideCursorOnHold, DragPictureOut = DragPictureOut
    };
    internal static int Chord(VirtualKey key, bool ctrl, bool shift) =>
        (int)key | (ctrl ? Ctrl : 0) | (shift ? Shift : 0);

    internal static bool Allowed(int chord)
    {
        if (chord is <= 0 or >= 1024) return false;
        int key = chord & 255;
        if ((chord & Ctrl) != 0 && key is 'V' or 'X' or 'Z') return false;
        return key is >= 'A' and <= 'Z' or >= '0' and <= '9' or >= (int)VirtualKey.F1 and <= (int)VirtualKey.F12
            or (int)VirtualKey.Left or (int)VirtualKey.Right or (int)VirtualKey.Up or (int)VirtualKey.Down
            or (int)VirtualKey.Back or (int)VirtualKey.Enter or (int)VirtualKey.Space
            or (int)VirtualKey.Home or (int)VirtualKey.End or (int)VirtualKey.PageUp or (int)VirtualKey.PageDown
            or >= (int)VirtualKey.NumberPad0 and <= (int)VirtualKey.Divide
            or >= 186 and <= 192 or >= 219 and <= 222;
    }

    internal ViewAction Lookup(int chord)
    {
        if (chord == 0) return ViewAction.None;
        int index = Array.IndexOf(Keys, chord);
        if (index < 0) index = Array.IndexOf(AlternateKeys, chord);
        return index > 0 ? (ViewAction)index : ViewAction.None;
    }

    internal string Label(ViewAction action)
    {
        string first = Format(Keys[(int)action]), second = Format(AlternateKeys[(int)action]);
        return first.Length == 0 ? second : second.Length == 0 ? first : first + " / " + second;
    }

    internal static string Format(int chord)
    {
        if (chord == 0) return "";
        int key = chord & 255;
        return ((chord & Ctrl) != 0 ? "Ctrl+" : "") + ((chord & Shift) != 0 ? "Shift+" : "") +
            (key is >= '0' and <= '9' ? ((char)key).ToString() : ((VirtualKey)key) switch
            {
                VirtualKey.Left => "←", VirtualKey.Right => "→", VirtualKey.Up => "↑", VirtualKey.Down => "↓",
                VirtualKey.Back => "Backspace", VirtualKey.Space => "Space", VirtualKey.Enter => "Enter",
                VirtualKey.PageUp => "PageUp", VirtualKey.PageDown => "PageDown",
                >= VirtualKey.NumberPad0 and <= VirtualKey.NumberPad9 => $"Num{key - (int)VirtualKey.NumberPad0}",
                VirtualKey.Multiply => "Num*", VirtualKey.Add => "Num+", VirtualKey.Separator => "Num,",
                VirtualKey.Subtract => "Num-", VirtualKey.Decimal => "Num.", VirtualKey.Divide => "Num/",
                (VirtualKey)186 => ";", (VirtualKey)187 => "=", (VirtualKey)188 => ",", (VirtualKey)189 => "-",
                (VirtualKey)190 => ".", (VirtualKey)191 => "/", (VirtualKey)192 => "\u0060", (VirtualKey)219 => "[",
                (VirtualKey)220 => "\\", (VirtualKey)221 => "]", (VirtualKey)222 => "'",
                var other => other.ToString()
            });
    }

    internal string? Assign(ViewAction action, bool alternate, int chord)
    {
        if (chord != 0 && !Allowed(chord)) return "该按键已保留或不受支持，请换一个。";
        int slot = (int)action;
        int[] target = alternate ? AlternateKeys : Keys;
        if (target[slot] == chord) return null;
        var owner = Lookup(chord);
        if (owner != ViewAction.None) return Conflict(chord, owner);
        target[slot] = chord;
        return null;
    }

    private static string Conflict(int key, ViewAction owner) =>
        $"{Format(key)} 已用于「{Names[(int)owner]}」，请先解除该绑定。";

    internal string? Restore(ViewAction action)
    {
        int slot = (int)action;
        var defaults = new ViewerBindings();
        // Check both slots before changing either. A user may have swapped them.
        foreach (int key in new[] { defaults.Keys[slot], defaults.AlternateKeys[slot] })
        {
            var owner = Lookup(key);
            if (owner != ViewAction.None && owner != action) return Conflict(key, owner);
        }
        Keys[slot] = defaults.Keys[slot];
        AlternateKeys[slot] = defaults.AlternateKeys[slot];
        return null;
    }

    internal void Normalize()
    {
        var defaults = new ViewerBindings();
        // test.1–3 persisted only the first 14 primary slots, including explicit unbindings.
        // Grow the arrays without shifting action IDs or letting new defaults evict custom keys.
        var used = new HashSet<int>();
        var duplicates = (Keys ?? []).Concat(AlternateKeys ?? []).Where(key => key != 0)
            .GroupBy(key => key).Where(group => group.Count() > 1).Select(group => group.Key).ToHashSet();
        var missing = new List<(int[] Target, int Index, int Default)>();
        int[] Read(int[]? saved, int[] fallback)
        {
            var result = new int[Names.Length];
            for (int i = 1; i < result.Length; i++)
            {
                if (saved != null && i < saved.Length && (saved[i] == 0 || Allowed(saved[i]) && !duplicates.Contains(saved[i]) && used.Add(saved[i])))
                    result[i] = saved[i];
                else
                    missing.Add((result, i, fallback[i]));
            }
            return result;
        }
        Keys = Read(Keys, defaults.Keys);
        AlternateKeys = Read(AlternateKeys, defaults.AlternateKeys);
        foreach (var (target, index, key) in missing)
            if (key != 0 && used.Add(key)) target[index] = key;
        if (!Enum.IsDefined(Escape)) Escape = EscapeAction.Back;
        if (!HoldFactors.Contains(HoldZoomFactor)) HoldZoomFactor = defaults.HoldZoomFactor;
        if (Mouse?.Length == SingleClick) Mouse = [.. Mouse, ViewAction.None];
        if (Mouse == null || Mouse.Length != MouseNames.Length || Mouse.Any(m => !Enum.IsDefined(m)))
            Mouse = defaults.Mouse;
        for (int i = 0; i < Mouse.Length; i++)
            if (i != Middle && Mouse[i] == ViewAction.MiddleHoldZoom) Mouse[i] = defaults.Mouse[i];
        if (Mouse[SingleClick] != ViewAction.None) DragPictureOut = false;
    }
}
