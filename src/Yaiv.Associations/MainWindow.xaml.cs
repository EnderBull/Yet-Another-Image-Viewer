// SPDX-License-Identifier: GPL-3.0-or-later
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Automation;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;

namespace Yaiv.Associations;

public partial class MainWindow : Window
{
    private readonly Dictionary<CheckBox, Association> _items = new();
    private CancellationTokenSource _stop;
    private Association[] _review;
    private const string Help = "每个格式下方是当前默认应用。已用盯帧打开的格式会自动跳过。";
    private const string Ready = "预演只检查 Windows 选择窗口。确认关联后才会更改默认应用。";
    private const string Running = "操作期间请勿切换窗口或使用鼠标键盘。按 Esc 可停止，已完成的更改会保留。";

    public MainWindow()
    {
        InitializeComponent();
        Height = Math.Min(Height, SystemParameters.WorkArea.Height);
        Width = Math.Min(Width, SystemParameters.WorkArea.Width);
        Loaded += async (_, _) => await RefreshAsync();
        Closing += (_, e) =>
        {
            if (_stop == null) return;
            e.Cancel = true;
            CancelRun();
        };
        PreviewKeyDown += (_, e) =>
        {
            if (e.Key != Key.Escape) return;
            if (_stop != null) CancelRun();
            else if (_review != null) ShowReview(null);
        };
    }

    private Association[] Selected => _items.Where(p => p.Key.IsChecked == true && !p.Value.IsDefault)
        .Select(p => p.Value).ToArray();

    private async Task RefreshAsync()
    {
        var kept = new HashSet<string>(Selected.Select(item => item.Extension));
        Tools.IsEnabled = Scroller.IsEnabled = Apply.IsEnabled = Secondary.IsEnabled = false;
        _items.Clear();
        Tiles.Children.Clear();
        Records.Visibility = Directory.Exists(History.DirectoryName) ? Visibility.Visible : Visibility.Collapsed;
        try
        {
            var formats = await Task.Run(Association.ReadAll);
            int associated = formats.Count(f => f.IsDefault);
            CountLabel.Text = $"已关联 {associated} / {formats.Length}";
            foreach (var item in formats)
            {
                string label = item.IsDefault ? "已关联盯帧" : item.DisplayName;
                var tile = new CheckBox
                {
                    Style = (Style)FindResource("Tile"),
                    Content = item.Extension,
                    Tag = label,
                    ToolTip = $"{item.Extension}  ·  {label}",
                    IsEnabled = !item.IsDefault,
                    IsChecked = !item.IsDefault && kept.Contains(item.Extension)
                };
                AutomationProperties.SetName(tile, item.Extension);
                AutomationProperties.SetItemStatus(tile, label);
                tile.Checked += (_, _) => UpdateCount();
                tile.Unchecked += (_, _) => UpdateCount();
                _items.Add(tile, item);
                Tiles.Children.Add(tile);
            }
            Scroller.IsEnabled = true;
        }
        catch (Exception ex)
        {
            CountLabel.Text = "未读取";
            Status.Text = ex.GetBaseException().Message;
        }
        Tools.IsEnabled = true;
        UpdateCount();
    }

    private void UpdateCount()
    {
        int n = Selected.Length;
        SelectedLabel.Text = $"已选 {n} 种";
        Apply.IsEnabled = Secondary.IsEnabled = n > 0;
    }

    private void Choose(Func<Association, bool, bool> select)
    {
        foreach (var entry in _items)
            entry.Key.IsChecked = !entry.Value.IsDefault && select(entry.Value, entry.Key.IsChecked == true);
        Status.Text = Ready;
        UpdateCount();
    }

    private void CommonClick(object sender, RoutedEventArgs e) => Choose((item, _) => item.IsCommon);
    private void AllClick(object sender, RoutedEventArgs e) => Choose((_, _) => true);
    private void ClearClick(object sender, RoutedEventArgs e) => Choose((_, _) => false);
    private void InvertClick(object sender, RoutedEventArgs e) => Choose((_, on) => !on);
    private async void RefreshClick(object sender, RoutedEventArgs e)
    {
        Status.Text = Ready;
        await RefreshAsync();
    }

    private void ShowReview(Association[] plan)
    {
        _review = plan;
        bool review = plan != null;
        Tools.Visibility = Scroller.Visibility = review ? Visibility.Collapsed : Visibility.Visible;
        Review.Visibility = review ? Visibility.Visible : Visibility.Collapsed;
        Heading.Text = review ? $"确认更改这 {plan.Length} 种格式？" : "选择用盯帧打开的格式";
        Tip.Text = review ? "关联立即生效，不修改文件内容。运行前会保存原关联清单，恢复时需按记录手动选择。" : Help;
        Secondary.Content = review ? "返回修改" : "预演";
        // Keep confirmation away from the previous button's double-click location.
        Apply.Visibility = review ? Visibility.Collapsed : Visibility.Visible;
        Confirm.Visibility = review ? Visibility.Visible : Visibility.Collapsed;
        Status.Text = review ? Running : Ready;
        Rows.Children.Clear();
        if (!review) return;
        foreach (var item in plan)
        {
            var row = new DockPanel { Margin = new Thickness(16, 6, 16, 6) };
            row.Children.Add(new TextBlock { Text = item.Extension, FontWeight = FontWeights.SemiBold, Width = 92 });
            row.Children.Add(new TextBlock { Text = item.DisplayName, TextWrapping = TextWrapping.Wrap });
            Rows.Children.Add(row);
        }
        Secondary.Focus();
    }

    private void ReviewClick(object sender, RoutedEventArgs e)
    {
        if (_review == null && Selected.Length > 0) ShowReview(Selected);
    }

    private async void ConfirmClick(object sender, RoutedEventArgs e)
    {
        if (_review != null) await RunAsync(_review, false);
    }

    private async void SecondaryClick(object sender, RoutedEventArgs e)
    {
        if (_review != null) ShowReview(null);
        else await RunAsync(Selected, true);
    }

    private void CancelRun()
    {
        _stop?.Cancel();
        Stop.IsEnabled = false;
        Status.Text = "正在停止，已提交的更改仍会核对结果…";
    }

    private void StopClick(object sender, RoutedEventArgs e) => CancelRun();

    private void RecordsClick(object sender, RoutedEventArgs e)
    {
        try { Process.Start(new ProcessStartInfo(History.DirectoryName) { UseShellExecute = true })?.Dispose(); }
        catch (Exception ex) { Status.Text = ex.Message; }
    }

    private async Task RunAsync(Association[] plan, bool preview)
    {
        if (_stop != null || plan.Length == 0) return;
        _stop = new CancellationTokenSource();
        Apply.Visibility = Confirm.Visibility = Secondary.Visibility = Records.Visibility = Visibility.Collapsed;
        Stop.Visibility = Progress.Visibility = Visibility.Visible;
        Stop.IsEnabled = true;
        Tools.IsEnabled = Scroller.IsEnabled = false;
        Progress.Maximum = plan.Length;
        Progress.Value = 0;
        Status.Text = Running;
        string result;
        try
        {
            var token = _stop.Token;
            result = await Task.Run(() => RunBatch(plan, preview, token));
        }
        catch (Exception ex) { result = "操作已停止，请刷新核对。" + ex.GetBaseException().Message; }
        finally
        {
            _stop.Dispose();
            _stop = null;
            ShowReview(null);
            Stop.Visibility = Progress.Visibility = Visibility.Collapsed;
            Apply.Visibility = Secondary.Visibility = Visibility.Visible;
        }
        Status.Text = result;
        await RefreshAsync();
        Activate();
    }

    private string RunBatch(Association[] plan, bool preview, CancellationToken token)
    {
        int done = 0;
        string current = "";
        string action = preview ? "预演通过" : "已关联";
        using var history = preview ? null : new History(plan);
        var picker = new SettingsPicker(token);
        try
        {
            foreach (var item in plan)
            {
                current = item.Extension;
                token.ThrowIfCancellationRequested();
                Dispatcher.Invoke(() =>
                {
                    Progress.Value = done;
                    SelectedLabel.Text = $"{(preview ? "预演" : "关联")}  {done + 1} / {plan.Length}   {current}";
                });
                history?.Record($"准备处理 {current}");
                picker.ProcessItem(item, preview);
                done++;
                history?.Record($"已核实 {current}  {item.CurrentId()}");
                if (done < plan.Length) picker.WaitForReturn();
            }
            return $"{action} {done} / {plan.Length} 种。" +
                (preview ? "未更改任何默认应用。" : "原应用清单和结果已保存。");
        }
        catch (Exception ex)
        {
            string reason = ex is OperationCanceledException ? "已按要求停止。" : ex.GetBaseException().Message;
            string message = $"{action} {done} / {plan.Length} 种。在 {current} 停止。{reason}";
            history?.Record(message);
            return message;
        }
    }
}
