// SPDX-License-Identifier: GPL-3.0-or-later
using System.Collections.Specialized;
using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Media;
using Yaiv.App.Transfers;
using DispatcherQueueTimer = Microsoft.UI.Dispatching.DispatcherQueueTimer;

namespace Yaiv.App.Controls;

/// <summary>
/// Phase 6 (decision Q20): floating, collapsible progress card of the transfer manager.
/// Collapsed it shows only the main active task (progress, files, MB/s, cancel) plus a
/// task-count badge; a click expands the full list with a smooth ease-out height + opacity
/// animation and a rotating chevron, a second click collapses it again. Finished tasks stay
/// briefly (close button) and disappear on their own. Hidden when there is nothing to show.
/// Windows-only UI: statically written, to be verified on Windows 11.
/// </summary>
public sealed partial class TransferProgressTray : UserControl
{
    private const double AnimationSeconds = 0.26;
    private static readonly TimeSpan FinishedLinger = TimeSpan.FromSeconds(6);

    private readonly Dictionary<TransferTask, TaskRow> _rows = new();
    private readonly Stopwatch _clock = new();
    private FileTransferManager? _manager;
    private bool _expanded;
    private bool _animating;
    private double _fromHeight;
    private double _toHeight;
    private double _fromOpacity;
    private double _toOpacity;
    private DispatcherQueueTimer? _lingerTimer;

    public TransferProgressTray()
    {
        InitializeComponent();
        Visibility = Visibility.Collapsed;
        Unloaded += (_, _) => StopAnimation();
    }

    /// <summary>The card's height changed (toasts / other floating UI may move above it).</summary>
    internal event EventHandler? LayoutChanged;

    internal void Attach(FileTransferManager manager)
    {
        _manager = manager;
        manager.Tasks.CollectionChanged += OnTasksChanged;
        _lingerTimer = DispatcherQueue.CreateTimer();
        _lingerTimer.Interval = TimeSpan.FromSeconds(1);
        _lingerTimer.IsRepeating = true;
        _lingerTimer.Tick += (_, _) => DismissExpired();
        Rebuild();
    }

    // ------------------------------------------------------------------ model -> rows

    private void OnTasksChanged(object? sender, NotifyCollectionChangedEventArgs e) => Rebuild();

    private void Rebuild()
    {
        if (_manager is null)
        {
            return;
        }
        foreach (TransferTask gone in _rows.Keys.Where(t => !_manager.Tasks.Contains(t)).ToList())
        {
            gone.PropertyChanged -= OnTaskPropertyChanged;
            TaskList.Children.Remove(_rows[gone].Root);
            _rows.Remove(gone);
        }
        foreach (TransferTask task in _manager.Tasks)
        {
            if (_rows.ContainsKey(task))
            {
                continue;
            }
            var row = new TaskRow(task, () => OnRowButton(task), button => ShowRecovery(task, button));
            _rows[task] = row;
            TaskList.Children.Add(row.Root);
            task.PropertyChanged += OnTaskPropertyChanged;
            row.Update();
        }
        if (_manager.Tasks.Count == 0)
        {
            _expanded = false;
            ExpandedHost.Height = 0;
            ExpandedHost.Opacity = 0;
            Chevron.Rotation = 0;
            Visibility = Visibility.Collapsed;
            _lingerTimer?.Stop();
            LayoutChanged?.Invoke(this, EventArgs.Empty);
            return;
        }
        Visibility = Visibility.Visible;
        _lingerTimer?.Start();
        UpdateSummary();
        if (_expanded)
        {
            AnimateTo(expanded: true);  // the list height changed
        }
        LayoutChanged?.Invoke(this, EventArgs.Empty);
    }

    private void OnTaskPropertyChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (sender is TransferTask task && _rows.TryGetValue(task, out TaskRow? row))
        {
            row.Update();
            if (e.PropertyName == nameof(TransferTask.State) && !task.IsRunning)
            {
                row.FinishedAt = DateTime.UtcNow;
            }
        }
        UpdateSummary();
    }

    private TransferTask? MainTask =>
        _manager?.Tasks.FirstOrDefault(t => t.IsRunning) ?? _manager?.Tasks.LastOrDefault();

    private void UpdateSummary()
    {
        TransferTask? main = MainTask;
        if (main is null || _manager is null)
        {
            return;
        }
        SummaryIcon.Glyph = main.Kind == TransferKind.Copy ? "\uE8C8" : "\uE8DE";
        SummaryTitle.Text = main.Title;
        SummaryProgress.Value = main.Progress;
        SummaryProgress.ShowError = main.State == TransferState.Failed;
        SummaryProgress.ShowPaused = main.State == TransferState.Cancelled;
        SummaryDetail.Text = main.DetailText;
        ToolTipService.SetToolTip(SummaryDetail, main.Error);
        SummaryRecovery.Visibility = main.FailureDetails is null ? Visibility.Collapsed : Visibility.Visible;
        SummaryCancelIcon.Glyph = main.IsRunning ? "\uE711" : "\uE8BB";
        ToolTipService.SetToolTip(SummaryCancel, main.IsRunning ? "取消该任务" : "关闭");
        int count = _manager.Tasks.Count;
        int running = _manager.Tasks.Count(t => t.IsRunning);
        CountText.Text = string.Create(CultureInfo.InvariantCulture, $"共 {count} 个任务");
        CountBadge.Visibility = count > 1 ? Visibility.Visible : Visibility.Collapsed;
        ExpandButton.Visibility = count > 1 || _expanded ? Visibility.Visible : Visibility.Collapsed;
        AutomationProperties_SetName(running);
    }

    private void AutomationProperties_SetName(int running) =>
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(
            this, string.Create(CultureInfo.InvariantCulture, $"传输任务，{running} 个进行中"));

    private void DismissExpired()
    {
        if (_manager is null)
        {
            return;
        }
        DateTime now = DateTime.UtcNow;
        foreach ((TransferTask task, TaskRow row) in _rows.ToList())
        {
            if ((task.State is TransferState.Completed or TransferState.Cancelled) &&
                task.FailureDetails is null && row.FinishedAt is DateTime at && now - at > FinishedLinger && !_expanded)
            {
                _manager.Dismiss(task);
            }
        }
    }

    private void OnRowButton(TransferTask task)
    {
        if (_manager is null)
        {
            return;
        }
        if (task.IsRunning)
        {
            _manager.Cancel(task);
        }
        else
        {
            _manager.Dismiss(task);
        }
    }

    private void SummaryCancel_Click(object sender, RoutedEventArgs e)
    {
        if (MainTask is TransferTask main)
        {
            OnRowButton(main);
        }
    }

    private void SummaryRecovery_Click(object sender, RoutedEventArgs e)
    {
        if (MainTask is TransferTask task && sender is Button button)
        {
            ShowRecovery(task, button);
        }
    }

    private void ShowRecovery(TransferTask task, Button anchor)
    {
        if (_manager is null || task.FailureDetails is not { } details)
        {
            return;
        }
        var content = new StackPanel { Spacing = 10, Width = 360 };
        content.Children.Add(new ListView
        {
            MaxHeight = 250,
            ItemsSource = details,
            ItemTemplate = (DataTemplate)Resources["RecoveryResult"],
            SelectionMode = ListViewSelectionMode.None,
        });
        var flyout = new Flyout { Content = content, Placement = FlyoutPlacementMode.Top };
        if (task.UnverifiedFiles > 0)
        {
            content.Children.Add(new TextBlock
            {
                Text = $"有 {task.UnverifiedFiles} 个文件未能核对来源（含配对文件），重试时将跳过它们。请重新选择这些文件。",
                TextWrapping = TextWrapping.Wrap,
            });
        }
        if (task.CanRetry && task.Remaining is { } remaining)
        {
            var retry = new Button { Content = $"重试未完成的 {remaining.Sum(g => g.Count)} 个文件" };
            retry.Click += (_, _) =>
            {
                flyout.Hide();
                _manager.Retry(task);
            };
            content.Children.Add(retry);
        }
        flyout.ShowAt(anchor);
    }

    // ------------------------------------------------------------------ expand / collapse animation

    private void ExpandButton_Click(object sender, RoutedEventArgs e)
    {
        _expanded = !_expanded;
        AnimateTo(_expanded);
    }

    private void AnimateTo(bool expanded)
    {
        Chevron.Rotation = expanded ? 180f : 0f;
        TaskList.Measure(new Windows.Foundation.Size(Math.Max(1, Card.ActualWidth - 20), double.PositiveInfinity));
        double content = Math.Min(TaskList.DesiredSize.Height, ExpandedScroller.MaxHeight);
        _fromHeight = double.IsNaN(ExpandedHost.Height) ? ExpandedHost.ActualHeight : ExpandedHost.Height;
        _toHeight = expanded ? content : 0;
        _fromOpacity = ExpandedHost.Opacity;
        _toOpacity = expanded ? 1 : 0;
        _clock.Restart();
        if (!_animating)
        {
            _animating = true;
            CompositionTarget.Rendering += OnAnimationRendering;
        }
    }

    private void OnAnimationRendering(object? sender, object e)
    {
        double t = Math.Clamp(_clock.Elapsed.TotalSeconds / AnimationSeconds, 0, 1);
        double eased = 1 - Math.Pow(1 - t, 3);  // non-linear ease-out
        ExpandedHost.Height = _fromHeight + (_toHeight - _fromHeight) * eased;
        ExpandedHost.Opacity = _fromOpacity + (_toOpacity - _fromOpacity) * eased;
        LayoutChanged?.Invoke(this, EventArgs.Empty);
        if (t >= 1)
        {
            StopAnimation();
            UpdateSummary();
        }
    }

    private void StopAnimation()
    {
        if (_animating)
        {
            _animating = false;
            CompositionTarget.Rendering -= OnAnimationRendering;
        }
    }

    // ------------------------------------------------------------------ one task row (expanded list)

    private sealed class TaskRow
    {
        private readonly TransferTask _task;
        private readonly TextBlock _title = new() { FontSize = 12, TextTrimming = TextTrimming.CharacterEllipsis };
        private readonly ProgressBar _progress = new() { Minimum = 0, Maximum = 1 };
        private readonly TextBlock _detail = new() { FontSize = 11, Opacity = 0.75, TextTrimming = TextTrimming.CharacterEllipsis };
        private readonly FontIcon _buttonIcon = new() { FontSize = 11, Glyph = "\uE711" };
        private readonly Button _button;
        private readonly Button _recovery = new() { Content = "详情", Padding = new Thickness(6) };

        public TaskRow(TransferTask task, Action onButton, Action<Button> onRecovery)
        {
            _task = task;
            _button = new Button
            {
                Content = _buttonIcon,
                Padding = new Thickness(6),
                VerticalAlignment = VerticalAlignment.Center,
                Background = new SolidColorBrush(Microsoft.UI.Colors.Transparent),
                BorderThickness = new Thickness(0),
            };
            _button.Click += (_, _) => onButton();
            _recovery.Click += (_, _) => onRecovery(_recovery);
            var text = new StackPanel { Spacing = 3 };
            text.Children.Add(_title);
            text.Children.Add(_progress);
            text.Children.Add(_detail);
            var grid = new Grid { ColumnSpacing = 8 };
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
            grid.Children.Add(text);
            Grid.SetColumn(_recovery, 1);
            grid.Children.Add(_recovery);
            Grid.SetColumn(_button, 2);
            grid.Children.Add(_button);
            Root = grid;
        }

        public Grid Root { get; }

        public DateTime? FinishedAt { get; set; }

        public void Update()
        {
            _title.Text = _task.Title;
            _progress.Value = _task.Progress;
            _progress.ShowError = _task.State == TransferState.Failed;
            _progress.ShowPaused = _task.State == TransferState.Cancelled;
            _detail.Text = string.IsNullOrEmpty(_task.CurrentName) || !_task.IsRunning
                ? _task.DetailText
                : $"{_task.DetailText} · {_task.CurrentName}";
            ToolTipService.SetToolTip(_detail, _task.Error);
            _recovery.Visibility = _task.FailureDetails is null ? Visibility.Collapsed : Visibility.Visible;
            _buttonIcon.Glyph = _task.IsRunning ? "\uE711" : "\uE8BB";
            ToolTipService.SetToolTip(_button, _task.IsRunning ? "取消" : "关闭");
            if (!_task.IsRunning && FinishedAt is null)
            {
                FinishedAt = DateTime.UtcNow;
            }
        }
    }
}
