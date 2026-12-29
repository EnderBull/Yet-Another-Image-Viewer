// SPDX-License-Identifier: GPL-3.0-or-later
using System;
using System.Diagnostics;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using System.Threading;
using System.Windows.Automation;
using UI = System.Windows.Automation.AutomationElement;

namespace Yaiv.Associations;

// Runs on an MTA worker. Interact only with the Settings search box and
// the Windows picker for this exact extension. Never send global input.
internal sealed class SettingsPicker
{
    private readonly CancellationToken _stop;
    private readonly int _self = Process.GetCurrentProcess().Id;
    private UI _frame;
    private UI _box;

    internal SettingsPicker(CancellationToken stop) => _stop = stop;

    internal static bool MatchesName(string name) =>
        name == "盯帧" || name == "盯帧，新标记" || name == "盯帧, 新标记" ||
        string.Equals(name, "盯帧, new", StringComparison.OrdinalIgnoreCase);

    internal static bool MatchesHeading(string heading, string ext) =>
        Regex.IsMatch(heading, @"(?<![\w.])" + Regex.Escape(ext) + @"(?![\w.])",
            RegexOptions.CultureInvariant | RegexOptions.IgnoreCase);

    private static UI ById(UI root, string id) => root.FindFirst(TreeScope.Descendants, new PropertyCondition(UI.AutomationIdProperty, id));
    private static UI[] All(UI root, AutomationProperty property, object value) =>
        root.FindAll(TreeScope.Descendants, new PropertyCondition(property, value)).Cast<UI>().ToArray();

    private static string ProcessName(int pid)
    {
        if (pid == 0) return "";
        try { using var process = Process.GetProcessById(pid); return process.ProcessName; }
        catch (ArgumentException) { return ""; }
    }

    private void CheckStop()
    {
        _stop.ThrowIfCancellationRequested();
        if ((GetAsyncKeyState(0x1b) & 0x8000) != 0) throw new OperationCanceledException();
    }

    private T Wait<T>(Func<T> find, string reason, int milliseconds = 8000) where T : class
    {
        var timer = Stopwatch.StartNew();
        do
        {
            CheckStop();
            try
            {
                var item = find();
                if (item != null) return item;
            }
            catch (ElementNotAvailableException) { }
            catch (COMException) { }
            Pause(125);
        } while (timer.ElapsedMilliseconds < milliseconds);
        throw new InvalidOperationException(reason);
    }

    private void Pause(int milliseconds)
    {
        for (int i = 0; i < milliseconds; i += 40)
        {
            CheckStop();
            Thread.Sleep(Math.Min(40, milliseconds - i));
        }
    }

    private void CheckFocus(bool allowSelf = false)
    {
        var focus = UI.FocusedElement;
        int id = focus?.Current.ProcessId ?? 0;
        if (id != _box.Current.ProcessId && id != _frame.Current.ProcessId && !(allowSelf && id == _self))
            throw new InvalidOperationException("焦点已离开系统设置，请勿操作其他窗口。");
    }

    private void OpenSettings()
    {
        Process.Start(new ProcessStartInfo("ms-settings:defaultapps") { UseShellExecute = true })?.Dispose();
        _box = Wait(() =>
        {
            var frames = UI.RootElement.FindAll(TreeScope.Children,
                new PropertyCondition(UI.ClassNameProperty, "ApplicationFrameWindow"));
            foreach (UI frame in frames)
            {
                if (ProcessName(frame.Current.ProcessId) != "ApplicationFrameHost") continue;
                var group = ById(frame, "SearchBox");
                if (group == null) continue;
                var box = ById(group, "TextBox");
                if (box == null || box.Current.IsOffscreen || !box.Current.IsEnabled ||
                    ProcessName(box.Current.ProcessId) != "SystemSettings" ||
                    ById(frame, "SystemSettings_DefaultApps_DefaultAppsList_Async_ListView") == null) continue;
                _frame = frame;
                return box;
            }
            return null;
        }, "未能识别 Windows 默认应用页。请确认桌面未锁定，或使用手动设置。", 15000);
    }

    private UI OpenPicker(string ext)
    {
        if (_box == null) OpenSettings();
        CheckStop();
        CheckFocus(allowSelf: true);
        _box.SetFocus();
        CheckFocus();
        ((ValuePattern)_box.GetCurrentPattern(ValuePattern.Pattern)).SetValue(ext);
        var row = Wait(() =>
        {
            CheckFocus();
            return All(_frame, UI.AutomationIdProperty, "EntityItemButton").SingleOrDefault(x =>
                x.Current.ProcessId == _box.Current.ProcessId && x.Current.IsEnabled && !x.Current.IsOffscreen &&
                (x.Current.Name.StartsWith(ext + ",", StringComparison.OrdinalIgnoreCase) ||
                 x.Current.Name.StartsWith(ext + "，", StringComparison.OrdinalIgnoreCase)));
        }, "设置页没有显示相符的文件类型。");
        Pause(300);
        CheckFocus();
        row.SetFocus();
        Pause(180);
        CheckFocus();
        if (!row.Current.Name.StartsWith(ext + ",", StringComparison.OrdinalIgnoreCase) &&
            !row.Current.Name.StartsWith(ext + "，", StringComparison.OrdinalIgnoreCase))
            throw new InvalidOperationException("搜索结果已改变。");
        ((InvokePattern)row.GetCurrentPattern(InvokePattern.Pattern)).Invoke();
        return Wait(() =>
        {
            var panel = FocusedPanel();
            if (panel == null) return null;
            var title = ById(panel, "HeaderTextBlock");
            if (title == null || title.Current.Name.Length == 0) return null;
            if (!MatchesHeading(title.Current.Name, ext)) throw new InvalidOperationException("系统弹窗中的后缀不符。");
            return panel;
        }, "未识别到该后缀的应用选择窗口。");
    }

    private static UI FocusedPanel()
    {
        UI current = UI.FocusedElement;
        if (current == null || ProcessName(current.Current.ProcessId) != "OpenWith") return null;
        while (current != null && current.Current.ClassName != "InputSiteWindowClass")
            current = TreeWalker.RawViewWalker.GetParent(current);
        return current;
    }

    private static void RequireActive(UI panel, string ext)
    {
        UI current = FocusedPanel();
        if (current == null || !UI.Equals(current, panel) ||
            !MatchesHeading(ById(panel, "HeaderTextBlock")?.Current.Name ?? "", ext))
            throw new InvalidOperationException("选择框已关闭、失去焦点或后缀不符。");
    }

    private static UI Candidate(UI panel)
    {
        var matches = All(panel, UI.ControlTypeProperty, ControlType.ListItem)
            .Where(item => MatchesName(item.Current.Name)).ToArray();
        if (matches.Length > 1) throw new InvalidOperationException("存在多个同名的盯帧选项。");
        return matches.SingleOrDefault();
    }

    private static void ClosePicker(UI panel)
    {
        for (UI node = panel; node != null && node.Current.ProcessId == panel.Current.ProcessId;
            node = TreeWalker.RawViewWalker.GetParent(node))
        {
            if (node.TryGetCurrentPattern(WindowPattern.Pattern, out var pattern))
            {
                ((WindowPattern)pattern).Close();
                return;
            }
        }
        throw new InvalidOperationException("请关闭应用选择窗口后重试。");
    }

    internal void ProcessItem(Association format, bool preview)
    {
        string ext = format.Extension;
        format.CheckBefore();
        CheckStop();
        UI panel = OpenPicker(ext);
        bool submitted = false;
        try
        {
            UI target = Wait(() =>
            {
                RequireActive(panel, ext);
                if (ById(panel, "OpenWith_SingleButton") == null) return null;
                return Candidate(panel);
            }, "未能在选择框中找到盯帧和设置默认值按钮。");
            var selection = (SelectionItemPattern)target.GetCurrentPattern(SelectionItemPattern.Pattern);
            RequireActive(panel, ext);
            if (!preview)
            {
                CheckStop();
                selection.Select();
                // Let the picker finish updating its selection and button state.
                Pause(450);
                var button = Wait(() =>
                {
                    RequireActive(panel, ext);
                    var confirm = ById(panel, "OpenWith_SingleButton");
                    return selection.Current.IsSelected && confirm?.Current.IsEnabled == true ? confirm : null;
                }, "无法确认盯帧已选中。");
                var invoke = (InvokePattern)button.GetCurrentPattern(InvokePattern.Pattern);
                format.CheckBefore();
                RequireActive(panel, ext);
                var selected = All(panel, UI.ControlTypeProperty, ControlType.ListItem)
                    .Where(x => x.TryGetCurrentPattern(SelectionItemPattern.Pattern, out var pattern)
                        && ((SelectionItemPattern)pattern).Current.IsSelected).ToArray();
                if (selected.Length != 1 || !UI.Equals(selected[0], target) ||
                    !UI.Equals(target, Candidate(panel)) || !selection.Current.IsSelected ||
                    button.Current.ProcessId != panel.Current.ProcessId || !button.Current.IsEnabled)
                    throw new InvalidOperationException("应用选项发生变化，已取消。");
                CheckStop();
                submitted = true;
                invoke.Invoke();
            }
        }
        finally
        {
            if (!submitted)
            {
                try { ClosePicker(panel); }
                catch (ElementNotAvailableException) { }
            }
        }
        // A submitted action is never retried. Even after Stop, wait for its
        // actual result before reporting how many changes were completed.
        if (submitted)
        {
            // Invoke returns before Windows finishes writing the choice. Don't
            // query the shell while the picker is committing the change.
            var timer = Stopwatch.StartNew();
            while (timer.ElapsedMilliseconds < 8000)
            {
                try
                {
                    if (panel.Current.IsOffscreen || !UI.Equals(FocusedPanel(), panel)) break;
                }
                catch (ElementNotAvailableException) { break; }
                catch (COMException) { break; }
                Thread.Sleep(120);
            }
            Thread.Sleep(1800);
            timer.Restart();
            while (!format.IsApplied())
            {
                if (timer.ElapsedMilliseconds > 8000)
                    throw new InvalidOperationException("已提交但尚未读到盯帧，请核对系统设置。");
                Thread.Sleep(600);
            }
        }
        else format.CheckBefore();
    }

    internal void WaitForReturn()
    {
        Wait(() =>
        {
            int id = UI.FocusedElement?.Current.ProcessId ?? 0;
            return id == _box.Current.ProcessId || id == _frame.Current.ProcessId ? _frame : null;
        }, "未返回默认应用页，已停止下一项。", 4000);
    }

    [DllImport("user32.dll")]
    private static extern short GetAsyncKeyState(int key);
}
