// SPDX-License-Identifier: GPL-3.0-or-later
using Windows.System;

namespace Yaiv.App.Settings;

// Stable numeric IDs for persisted mouse bindings. Append new actions at the end.
internal enum ViewAction
{
    None, ToggleZoom, Previous, Next, Info, Fit, Actual, Width, RotateRight, RotateLeft,
    Borderless, FullScreen, Edit, Close
}

internal sealed class ViewerBindings
{
    internal static readonly string[] Names = ["无操作", "适应窗口 / 原大", "上一张", "下一张", "详细信息",
        "适应窗口", "原大 1:1", "适应宽度", "顺时针旋转", "逆时针旋转", "无边框", "全屏", "编辑", "关闭当前窗口"];
    internal static readonly string[] MouseNames = ["左键双击图片", "中键", "后退侧键", "前进侧键"];
    private const int Ctrl = 256, Shift = 512;
    public int[] Keys { get; set; } = [0, 0, (int)VirtualKey.Left, (int)VirtualKey.Right, 'I', 0, 0, 'W',
        'R', Shift + 'R', (int)VirtualKey.F10, (int)VirtualKey.F11, 'E', Ctrl + 'W'];
    public ViewAction[] Mouse { get; set; } = [ViewAction.ToggleZoom, ViewAction.None, ViewAction.Previous, ViewAction.Next];

    internal ViewerBindings Clone() => new() { Keys = [.. Keys], Mouse = [.. Mouse] };
    internal static int Chord(VirtualKey key, bool ctrl, bool shift) =>
        (int)key | (ctrl ? Ctrl : 0) | (shift ? Shift : 0);

    internal static bool Allowed(int chord)
    {
        if (chord is <= 0 or >= 1024) return false;
        int key = chord & 255;
        if ((chord & Ctrl) != 0 && key is 'B' or 'C' or 'O' or 'P' or 'S' or 'V' or 'X' or 'Z') return false;
        return key is >= 'A' and <= 'Z' or >= '0' and <= '9' or >= (int)VirtualKey.F1 and <= (int)VirtualKey.F12
            or (int)VirtualKey.Left or (int)VirtualKey.Right or (int)VirtualKey.Up or (int)VirtualKey.Down;
    }

    internal ViewAction Lookup(int chord)
    {
        int index = Array.IndexOf(Keys, chord);
        return index > 0 ? (ViewAction)index : ViewAction.None;
    }

    internal string Label(ViewAction action)
    {
        int chord = Keys[(int)action];
        if (chord == 0) return "";
        int key = chord & 255;
        return ((chord & Ctrl) != 0 ? "Ctrl+" : "") + ((chord & Shift) != 0 ? "Shift+" : "") +
            (key is >= '0' and <= '9' ? ((char)key).ToString() : ((VirtualKey)key) switch
            {
                VirtualKey.Left => "←", VirtualKey.Right => "→", VirtualKey.Up => "↑", VirtualKey.Down => "↓",
                var other => other.ToString()
            });
    }

    internal void Normalize()
    {
        if (Keys == null || Keys.Length != Names.Length || Keys[0] != 0 ||
            Keys.Any(k => k != 0 && !Allowed(k)) || Keys.Where(k => k != 0).GroupBy(k => k).Any(g => g.Count() > 1))
            Keys = new ViewerBindings().Keys;
        if (Mouse == null || Mouse.Length != MouseNames.Length || Mouse.Any(m => !Enum.IsDefined(m)))
            Mouse = new ViewerBindings().Mouse;
    }
}
