// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decisions Q6 / Q13 / Q14): secondary editor workspace.
//
// The editor owns a full-resolution decode of the picture (HDR sources as
// RGBA16F scRGB) and an immutable EditState history. Every change renders a
// screen-sized preview through yaiv_edit_render_preview (linear float pipeline,
// HDR kept) and shows it in the main window's ImageViewer, so editing an HDR
// photo is displayed in real HDR with the usual zoom / pan. Renders run one at
// a time off the UI thread; requests arriving meanwhile coalesce into one
// follow-up render (natural throttling while a slider is dragged).
//
// Display per tab:
//   裁剪旋转  the whole straightened canvas + CropOverlay (crop rectangle)
//   基础调色  the cropped result; the viewer handles the pointer directly
//   批注打码  the cropped result + AnnotationOverlay (drawing)
using System.Collections.Immutable;
using Microsoft.UI;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Shapes;
using Windows.Storage;
using Windows.Storage.Pickers;
using Windows.System;
using WinRT.Interop;
using Yaiv.App.Editing;
using Yaiv.App.Interop;
using DispatcherQueueTimer = Microsoft.UI.Dispatching.DispatcherQueueTimer;

namespace Yaiv.App.Controls;

internal enum EditorExitKind
{
    Cancelled = 0,
    Overwritten = 1,
    Exported = 2,
}

internal sealed record EditorExit(EditorExitKind Kind, string? Path);

public sealed partial class EditorOverlay : UserControl
{
    private enum Mode
    {
        Crop,
        Adjust,
        Annotate,
    }

    private static readonly TimeSpan RenderDebounce = TimeSpan.FromMilliseconds(24);
    private static readonly TimeSpan SliderCommitDelay = TimeSpan.FromMilliseconds(700);

    private static readonly (CropAspect Aspect, string Label)[] AspectChoices =
    {
        (CropAspect.Free, "自由"),
        (CropAspect.Original, "原图"),
        (CropAspect.Square, "1:1"),
        (CropAspect.R4x3, "4:3"),
        (CropAspect.R3x2, "3:2"),
        (CropAspect.R16x9, "16:9"),
    };

    private static readonly (AnnotationKind Kind, string Label)[] ToolChoices =
    {
        (AnnotationKind.Brush, "画笔"),
        (AnnotationKind.Arrow, "箭头"),
        (AnnotationKind.Rectangle, "矩形"),
        (AnnotationKind.Ellipse, "椭圆"),
        (AnnotationKind.Text, "文字"),
        (AnnotationKind.Mosaic, "马赛克"),
        (AnnotationKind.Blur, "模糊"),
    };

    private static readonly Rgba8[] Palette =
    {
        new(255, 59, 48, 255),
        new(255, 149, 0, 255),
        new(255, 204, 0, 255),
        new(52, 199, 89, 255),
        new(0, 122, 255, 255),
        new(175, 82, 222, 255),
        new(255, 255, 255, 255),
        new(0, 0, 0, 255),
    };

    private readonly DispatcherQueueTimer _renderTimer;
    private readonly DispatcherQueueTimer _commitTimer;
    private readonly List<ToggleButton> _aspectButtons = new();
    private readonly List<ToggleButton> _toolButtons = new();
    private readonly List<Button> _swatches = new();

    private ImageViewer? _viewer;
    private NativeImage? _source;
    private string _sourcePath = string.Empty;
    private bool _sourceHdr;
    private bool _sourceAnimated;
    private uint _sourceWidth;
    private uint _sourceHeight;
    private readonly EditHistory _history = new(EditState.Identity);
    private EditState _live = EditState.Identity;
    private Mode _mode = Mode.Crop;
    private bool _active;
    private bool _busy;
    private bool _comparing;
    private bool _syncingUi;
    private int _colorIndex;

    // Rendering
    private int _renderRequest;
    private bool _rendering;
    private bool _renderQueued;
    private DecodeCancellation? _renderCancel;
    private int _clearPendingAfter = int.MaxValue;
    private NativeImage? _lastPreview;
    private (uint W, uint H) _lastKey;
    private NativeImage? _original;
    private (uint W, uint H) _shownKey;
    private bool _detailRendering;

    public EditorOverlay()
    {
        InitializeComponent();
        _renderTimer = DispatcherQueue.CreateTimer();
        _renderTimer.IsRepeating = false;
        _renderTimer.Interval = RenderDebounce;
        _renderTimer.Tick += (_, _) => RequestRender();
        _commitTimer = DispatcherQueue.CreateTimer();
        _commitTimer.IsRepeating = false;
        _commitTimer.Interval = SliderCommitDelay;
        _commitTimer.Tick += (_, _) => CommitLive();

        BuildAspectButtons();
        BuildToolButtons();
        BuildSwatches();

        foreach (Slider s in new[] { BrightnessSlider, ContrastSlider, SaturationSlider, StraightenSlider })
        {
            s.ValueChanged += OnLiveSliderChanged;
            // "松手压入撤销栈": commit when the thumb is released (the timer covers keyboard changes).
            s.AddHandler(PointerReleasedEvent, new PointerEventHandler((_, _) => CommitLive()), handledEventsToo: true);
            s.AddHandler(PointerCaptureLostEvent, new PointerEventHandler((_, _) => CommitLive()), handledEventsToo: true);
        }
        SizeSlider.Value = 35;
        SizeSlider.ValueChanged += (_, _) => ApplyToolSettings();
        StrengthSlider.ValueChanged += (_, _) => ApplyToolSettings();
        foreach (ToggleButton t in new[] { RegionToggle, FillToggle, OutlineToggle, BackgroundToggle })
        {
            t.Click += (_, _) => ApplyToolSettings();
        }

        CompareButton.AddHandler(PointerPressedEvent, new PointerEventHandler((_, _) => SetCompare(true)), handledEventsToo: true);
        CompareButton.AddHandler(PointerReleasedEvent, new PointerEventHandler((_, _) => SetCompare(false)), handledEventsToo: true);
        CompareButton.AddHandler(PointerCaptureLostEvent, new PointerEventHandler((_, _) => SetCompare(false)), handledEventsToo: true);
        CompareButton.PointerExited += (_, _) => SetCompare(false);

        CropLayer.CropChanging += rect => _live = _live with { Crop = rect };
        CropLayer.CropCommitted += rect =>
        {
            CommitLive();
            Commit(_history.Current with { Crop = rect });
        };
        AnnotationLayer.AnnotationCreated += OnAnnotationCreated;

        TopBar.SizeChanged += (_, _) => UpdateViewerMargins();
        BottomBar.SizeChanged += (_, _) => UpdateViewerMargins();
        Visibility = Visibility.Collapsed;
    }

    // ------------------------------------------------------------------ host API

    /// <summary>Hint toast of the main window.</summary>
    internal Action<string>? HintRequested { get; set; }

    /// <summary>ModalScrim fade of the main window (SettingsDialog.AttachSmoothDim).</summary>
    internal Action<bool>? DimChanged { get; set; }

    /// <summary>HWND for the save picker (unpackaged app).</summary>
    internal Func<nint>? WindowHandleProvider { get; set; }

    /// <summary>Raised once the editor has closed (saved, exported or cancelled).</summary>
    internal event EventHandler<EditorExit>? Exited;

    internal bool IsActive => _active;

    /// <summary>
    /// Starts a session on <paramref name="source"/> (a full-resolution decode the editor
    /// now owns) shown in <paramref name="viewer"/>.
    /// </summary>
    internal void Begin(ImageViewer viewer, NativeImage source, string sourcePath, bool animated)
    {
        _viewer = viewer;
        _source = source;
        _sourcePath = sourcePath;
        _sourceHdr = source.IsHdr && source.Info.PixelFormat == NativePixelFormat.Rgba16FloatPremultiplied;
        _sourceAnimated = animated;
        _sourceWidth = source.Info.Width;
        _sourceHeight = source.Info.Height;
        _history.Reset(EditState.Identity);
        _live = EditState.Identity;
        _comparing = false;
        _shownKey = default;
        _lastKey = default;
        _clearPendingAfter = int.MaxValue;
        _active = true;
        Visibility = Visibility.Visible;
        CompareBadge.Visibility = Visibility.Collapsed;
        CropLayer.Attach(viewer);
        AnnotationLayer.Attach(viewer);
        _mode = Mode.Crop;
        ModeBar.SelectedItem = CropModeItem;
        SelectTool(0);
        SelectColor(0);
        SyncControls();
        UpdateHistoryButtons();
        ApplyMode();
        UpdateViewerMargins();
        RenderOriginal();
        RequestRender();
    }

    /// <summary>Keyboard routed by the main window while editing. True = handled.</summary>
    internal bool HandleKeyDown(VirtualKey key, bool ctrl, bool shift, bool repeat)
    {
        if (!_active)
        {
            return false;
        }
        if (XamlRoot is not null && FocusManager.GetFocusedElement(XamlRoot) is TextBox)
        {
            return false;  // typing a text annotation
        }
        if (_busy)
        {
            return true;
        }
        switch (key)
        {
            case VirtualKey.Z when ctrl:
                if (shift)
                {
                    Redo();
                }
                else
                {
                    Undo();
                }
                return true;
            case VirtualKey.Y when ctrl:
                Redo();
                return true;
            case VirtualKey.S when ctrl:
                if (!repeat)
                {
                    _ = SaveAsync();
                }
                return true;
            case VirtualKey.Space:
                if (!repeat)
                {
                    SetCompare(true);
                }
                return true;
            case VirtualKey.Escape:
                if (!repeat)
                {
                    _ = RequestCloseAsync();
                }
                return true;
            default:
                return false;
        }
    }

    internal bool HandleKeyUp(VirtualKey key)
    {
        if (!_active || key != VirtualKey.Space)
        {
            return false;
        }
        SetCompare(false);
        return true;
    }

    /// <summary>The viewer is zoomed past the preview: render the current state at full size.</summary>
    internal async void OnFullResolutionWanted()
    {
        if (!_active || _detailRendering || _source is null || _viewer is null || _comparing)
        {
            return;
        }
        _detailRendering = true;
        int request = _renderRequest;
        EditState state = DisplayState();
        NativeImage source = _source;
        (int Status, NativeImage? Image) result;
        try
        {
            result = await Task.Run(() =>
            {
                int st = NativeEdit.RenderPreview(source, state, 8192, false, null, out NativeImage? img);
                return (st, img);
            });
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            result = (NativeStatus.Failed, null);
        }
        finally
        {
            _detailRendering = false;
        }
        using (result.Image)
        {
            if (result.Status == NativeStatus.Ok && result.Image is not null && _active && !_comparing &&
                request == _renderRequest && _viewer is not null && ReferenceEquals(source, _source))
            {
                _viewer.SetFull(result.Image);
            }
        }
    }

    // ------------------------------------------------------------------ toolbar construction

    private void BuildAspectButtons()
    {
        foreach ((CropAspect aspect, string label) in AspectChoices)
        {
            var b = new ToggleButton { Content = label, MinWidth = 44, Padding = new Thickness(8, 4, 8, 4) };
            CropAspect value = aspect;
            b.Click += (_, _) => OnAspectChosen(value);
            _aspectButtons.Add(b);
            AspectPanel.Children.Add(b);
        }
    }

    private void BuildToolButtons()
    {
        for (int i = 0; i < ToolChoices.Length; ++i)
        {
            int index = i;
            var b = new ToggleButton { Content = ToolChoices[i].Label, Padding = new Thickness(10, 4, 10, 4) };
            b.Click += (_, _) => SelectTool(index);
            _toolButtons.Add(b);
            ToolPanel.Children.Add(b);
        }
    }

    private void BuildSwatches()
    {
        for (int i = 0; i < Palette.Length; ++i)
        {
            int index = i;
            var b = new Button
            {
                Width = 26,
                Height = 26,
                Padding = new Thickness(0),
                CornerRadius = new CornerRadius(13),
                Background = new SolidColorBrush(Colors.Transparent),
                BorderThickness = new Thickness(2),
                Content = new Ellipse
                {
                    Width = 16,
                    Height = 16,
                    Fill = new SolidColorBrush(Palette[i].ToColor()),
                    Stroke = new SolidColorBrush(Windows.UI.Color.FromArgb(0x55, 0x80, 0x80, 0x80)),
                    StrokeThickness = 1,
                },
            };
            ToolTipService.SetToolTip(b, "批注颜色");
            b.Click += (_, _) => SelectColor(index);
            _swatches.Add(b);
            SwatchPanel.Children.Add(b);
        }
    }

    private void SelectTool(int index)
    {
        AnnotationLayer.CommitText();
        for (int i = 0; i < _toolButtons.Count; ++i)
        {
            _toolButtons[i].IsChecked = i == index;
        }
        AnnotationLayer.Tool = ToolChoices[Math.Clamp(index, 0, ToolChoices.Length - 1)].Kind;
        ApplyToolSettings();
    }

    private void SelectColor(int index)
    {
        _colorIndex = Math.Clamp(index, 0, Palette.Length - 1);
        Brush accent = Application.Current.Resources.TryGetValue("AccentFillColorDefaultBrush", out object? a) && a is Brush ab
            ? ab
            : new SolidColorBrush(Colors.DodgerBlue);
        for (int i = 0; i < _swatches.Count; ++i)
        {
            _swatches[i].BorderBrush = i == _colorIndex ? accent : new SolidColorBrush(Colors.Transparent);
        }
        AnnotationLayer.Color = Palette[_colorIndex];
    }

    private void ApplyToolSettings()
    {
        AnnotationKind tool = AnnotationLayer.Tool;
        bool region = tool is AnnotationKind.Mosaic or AnnotationKind.Blur;
        bool shape = tool is AnnotationKind.Rectangle or AnnotationKind.Ellipse;
        bool text = tool == AnnotationKind.Text;
        double v = SizeSlider.Value / 100.0;
        AnnotationLayer.StrokeSize = (float)(0.0015 * Math.Pow(40.0, v));     // 0.15 % .. 6 % of the long edge
        AnnotationLayer.FontSizeFraction = (float)(0.012 * Math.Pow(15.0, v)); // 1.2 % .. 18 %
        AnnotationLayer.Strength = (float)(0.004 * Math.Pow(12.0, StrengthSlider.Value / 100.0));
        AnnotationLayer.RegionStroke = RegionToggle.IsChecked == true;
        AnnotationLayer.Filled = FillToggle.IsChecked == true;
        AnnotationLayer.TextOutline = OutlineToggle.IsChecked == true;
        AnnotationLayer.TextBackground = BackgroundToggle.IsChecked == true;
        SizeLabel.Text = text ? "字号" : "粗细";
        bool showSize = !region || RegionToggle.IsChecked == true;
        SizeLabel.Visibility = showSize ? Visibility.Visible : Visibility.Collapsed;
        SizeSlider.Visibility = showSize ? Visibility.Visible : Visibility.Collapsed;
        StrengthLabel.Visibility = region ? Visibility.Visible : Visibility.Collapsed;
        StrengthSlider.Visibility = region ? Visibility.Visible : Visibility.Collapsed;
        RegionToggle.Visibility = region ? Visibility.Visible : Visibility.Collapsed;
        FillToggle.Visibility = shape ? Visibility.Visible : Visibility.Collapsed;
        OutlineToggle.Visibility = text ? Visibility.Visible : Visibility.Collapsed;
        BackgroundToggle.Visibility = text ? Visibility.Visible : Visibility.Collapsed;
        SwatchPanel.Visibility = region ? Visibility.Collapsed : Visibility.Visible;
    }

    // ------------------------------------------------------------------ state & history

    /// <summary>State rendered for the current tab (crop tab: the whole canvas).</summary>
    private EditState DisplayState() => _mode == Mode.Crop ? _live with { Crop = NormRect.Full } : _live;

    private (uint W, uint H) Oriented => EditGeometry.OrientedSize(_sourceWidth, _sourceHeight, _live.RotateQuarter);

    private void Commit(EditState next)
    {
        _commitTimer.Stop();
        _history.Push(next);
        _live = _history.Current;
        UpdateHistoryButtons();
        SyncControls();
        RequestRender();
    }

    /// <summary>Records an uncommitted slider / drag value as one undo step.</summary>
    private void CommitLive()
    {
        _commitTimer.Stop();
        if (!_active || _live.Equals(_history.Current))
        {
            return;
        }
        _history.Push(_live);
        _live = _history.Current;
        UpdateHistoryButtons();
    }

    private void Apply(Func<EditState, EditState> operation)
    {
        CommitLive();
        Commit(operation(_history.Current));
    }

    private void Undo()
    {
        AnnotationLayer.CancelInteraction();
        CommitLive();
        if (_history.Undo())
        {
            _live = _history.Current;
            AfterHistoryMove();
        }
    }

    private void Redo()
    {
        AnnotationLayer.CancelInteraction();
        CommitLive();
        if (_history.Redo())
        {
            _live = _history.Current;
            AfterHistoryMove();
        }
    }

    private void AfterHistoryMove()
    {
        AnnotationLayer.ClearPending();
        UpdateHistoryButtons();
        SyncControls();
        RequestRender();
    }

    private void UpdateHistoryButtons()
    {
        UndoButton.IsEnabled = _history.CanUndo;
        RedoButton.IsEnabled = _history.CanRedo;
    }

    /// <summary>Pushes the live state into every control (without feedback loops).</summary>
    private void SyncControls()
    {
        _syncingUi = true;
        try
        {
            BrightnessSlider.Value = Math.Round(_live.Brightness * 100.0);
            ContrastSlider.Value = Math.Round(_live.Contrast * 100.0);
            SaturationSlider.Value = Math.Round(_live.Saturation * 100.0);
            StraightenSlider.Value = _live.StraightenDeg;
            UpdateSliderTexts();
            for (int i = 0; i < _aspectButtons.Count; ++i)
            {
                _aspectButtons[i].IsChecked = AspectChoices[i].Aspect == _live.Aspect;
            }
        }
        finally
        {
            _syncingUi = false;
        }
        UpdateOverlayGeometry();
    }

    private void UpdateSliderTexts()
    {
        BrightnessText.Text = ((int)Math.Round(BrightnessSlider.Value)).ToString("+0;-0;0");
        ContrastText.Text = ((int)Math.Round(ContrastSlider.Value)).ToString("+0;-0;0");
        SaturationText.Text = ((int)Math.Round(SaturationSlider.Value)).ToString("+0;-0;0");
        StraightenText.Text = $"{StraightenSlider.Value:0.0}°";
    }

    private void OnLiveSliderChanged(object sender, RangeBaseValueChangedEventArgs e)
    {
        UpdateSliderTexts();
        if (_syncingUi || !_active)
        {
            return;
        }
        if (ReferenceEquals(sender, StraightenSlider))
        {
            float deg = (float)Math.Clamp(e.NewValue, -EditGeometry.MaxStraightenDeg, EditGeometry.MaxStraightenDeg);
            // Keep "no transparent corner": the crop follows the largest inscribed rectangle.
            CropAspect fit = _live.Aspect == CropAspect.Free ? CropAspect.Original : _live.Aspect;
            NormRect crop = NativeEdit.InscribedCrop(_sourceWidth, _sourceHeight, _live.RotateQuarter, deg, fit);
            _live = _live with { StraightenDeg = deg, Crop = crop };
            CropLayer.Crop = crop;
        }
        else if (ReferenceEquals(sender, BrightnessSlider))
        {
            _live = _live with { Brightness = (float)(e.NewValue / 100.0) };
        }
        else if (ReferenceEquals(sender, ContrastSlider))
        {
            _live = _live with { Contrast = (float)(e.NewValue / 100.0) };
        }
        else if (ReferenceEquals(sender, SaturationSlider))
        {
            _live = _live with { Saturation = (float)(e.NewValue / 100.0) };
        }
        ScheduleRender();
        _commitTimer.Stop();
        _commitTimer.Start();
    }

    private void OnAspectChosen(CropAspect aspect)
    {
        Apply(s =>
        {
            NormRect crop = aspect == CropAspect.Free
                ? s.Crop
                : NativeEdit.InscribedCrop(_sourceWidth, _sourceHeight, s.RotateQuarter, s.StraightenDeg, aspect);
            return s with { Aspect = aspect, Crop = crop };
        });
        SyncControls();  // the clicked toggle may have unchecked itself
    }

    private void OnAnnotationCreated(EditAnnotation annotation)
    {
        CommitLive();
        _clearPendingAfter = _renderRequest + 1;  // the next render contains it
        Commit(_history.Current with { Annotations = _history.Current.Annotations.Add(annotation) });
    }

    // ------------------------------------------------------------------ tabs

    private void ModeBar_SelectionChanged(SelectorBar sender, SelectorBarSelectionChangedEventArgs args)
    {
        Mode next = ReferenceEquals(sender.SelectedItem, AdjustModeItem) ? Mode.Adjust
                  : ReferenceEquals(sender.SelectedItem, AnnotateModeItem) ? Mode.Annotate
                  : Mode.Crop;
        if (next == _mode || !_active)
        {
            _mode = next;
            ApplyMode();
            return;
        }
        AnnotationLayer.CommitText();
        CommitLive();
        _mode = next;
        ApplyMode();
        RequestRender();
    }

    private void ApplyMode()
    {
        CropTools.Visibility = _mode == Mode.Crop ? Visibility.Visible : Visibility.Collapsed;
        AdjustTools.Visibility = _mode == Mode.Adjust ? Visibility.Visible : Visibility.Collapsed;
        AnnotateTools.Visibility = _mode == Mode.Annotate ? Visibility.Visible : Visibility.Collapsed;
        bool overlays = _active && !_comparing;
        CropLayer.Visibility = overlays && _mode == Mode.Crop ? Visibility.Visible : Visibility.Collapsed;
        AnnotationLayer.Visibility = overlays && _mode == Mode.Annotate ? Visibility.Visible : Visibility.Collapsed;
        if (_mode != Mode.Annotate)
        {
            AnnotationLayer.CancelInteraction();
        }
        UpdateOverlayGeometry();
    }

    /// <summary>Tells the overlays how the displayed picture maps to canvas space.</summary>
    private void UpdateOverlayGeometry()
    {
        (uint ow, uint oh) = Oriented;
        CropLayer.AspectRatio = EditGeometry.AspectRatio(_live.Aspect, ow, oh);
        CropLayer.SetImageSize(ow, oh);
        CropLayer.Crop = _live.Crop;
        NormRect c = _live.Crop;
        AnnotationLayer.LongEdgePixels = Math.Max(ow, oh);
        AnnotationLayer.ImageWidth = Math.Max(1.0, Math.Round(c.W * ow));
        AnnotationLayer.ImageHeight = Math.Max(1.0, Math.Round(c.H * oh));
        AnnotationLayer.OutputToCanvas = p => new NormPoint(c.X + p.X * c.W, c.Y + p.Y * c.H);
    }

    private void UpdateViewerMargins()
    {
        if (_active && _viewer is not null)
        {
            _viewer.Margin = new Thickness(0, TopBar.ActualHeight, 0, BottomBar.ActualHeight);
        }
    }

    // ------------------------------------------------------------------ rendering

    private void ScheduleRender()
    {
        _renderTimer.Stop();
        _renderTimer.Start();
    }

    private uint PreviewEdge()
    {
        if (_viewer is null)
        {
            return 2048;
        }
        (uint w, uint h) = _viewer.PhysicalViewSize;
        return (uint)Math.Clamp(Math.Max(w, h), 512u, 4096u);
    }

    private void RequestRender()
    {
        _renderTimer.Stop();
        if (!_active)
        {
            return;
        }
        _renderRequest++;
        if (_rendering)
        {
            _renderQueued = true;  // one follow-up render with the latest state
            return;
        }
        StartRender();
    }

    private async void StartRender()
    {
        if (_source is null || _viewer is null)
        {
            return;
        }
        _rendering = true;
        _renderQueued = false;
        int request = _renderRequest;
        EditState state = DisplayState();
        uint edge = PreviewEdge();
        NativeImage source = _source;
        var cancel = new DecodeCancellation();
        _renderCancel = cancel;
        (int Status, NativeImage? Image) result;
        try
        {
            result = await Task.Run(() =>
            {
                int st = NativeEdit.RenderPreview(source, state, edge, false, cancel, out NativeImage? img);
                return (st, img);
            });
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            result = (NativeStatus.Failed, null);
            HintRequested?.Invoke("当前 Yaiv.Native.dll 不支持编辑，请重新编译原生模块");
        }
        finally
        {
            if (ReferenceEquals(_renderCancel, cancel))
            {
                _renderCancel = null;
            }
            cancel.Dispose();
            _rendering = false;
        }
        if (!_active || !ReferenceEquals(source, _source))
        {
            result.Image?.Dispose();
            return;
        }
        if (result.Status == NativeStatus.Ok && result.Image is not null)
        {
            Present(result.Image, request);
        }
        else
        {
            result.Image?.Dispose();
            if (result.Status != NativeStatus.Cancelled && result.Status != NativeStatus.Ok)
            {
                HintRequested?.Invoke($"预览失败：{NativeMethods.StatusMessage(result.Status)}");
            }
        }
        if (_renderQueued)
        {
            StartRender();
        }
    }

    /// <summary>Shows a rendered preview (takes ownership).</summary>
    private void Present(NativeImage image, int request)
    {
        NativeImageInfo info = image.Info;
        (uint W, uint H) key = (info.SourceWidth, info.SourceHeight);
        _lastPreview?.Dispose();
        _lastPreview = image;
        _lastKey = key;
        if (!_comparing)
        {
            Show(image, key);
        }
        if (request >= _clearPendingAfter)
        {
            AnnotationLayer.ClearPending();
            _clearPendingAfter = int.MaxValue;
        }
        UpdateOverlayGeometry();
    }

    private void Show(NativeImage image, (uint W, uint H) key)
    {
        if (_viewer is null)
        {
            return;
        }
        if (key != _shownKey || !_viewer.HasImage)
        {
            _viewer.BeginImage(key.W, key.H);  // new geometry: fit the new size
            _viewer.SetPreview(image);
            _shownKey = key;
        }
        else
        {
            _viewer.ReplaceRendition(image);  // same size: keep zoom / pan
        }
    }

    private async void RenderOriginal()
    {
        if (_source is null)
        {
            return;
        }
        NativeImage source = _source;
        uint edge = PreviewEdge();
        (int Status, NativeImage? Image) result;
        try
        {
            result = await Task.Run(() =>
            {
                int st = NativeEdit.RenderPreview(source, EditState.Identity, edge, true, null, out NativeImage? img);
                return (st, img);
            });
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return;
        }
        if (!_active || !ReferenceEquals(source, _source) || result.Status != NativeStatus.Ok)
        {
            result.Image?.Dispose();
            return;
        }
        _original?.Dispose();
        _original = result.Image;
    }

    private void SetCompare(bool on)
    {
        if (!_active || on == _comparing || (on && _original is null) || _viewer is null)
        {
            return;
        }
        _comparing = on;
        CompareBadge.Visibility = on ? Visibility.Visible : Visibility.Collapsed;
        if (on && _original is not null)
        {
            NativeImageInfo info = _original.Info;
            Show(_original, (info.SourceWidth, info.SourceHeight));
        }
        else if (!on && _lastPreview is not null)
        {
            Show(_lastPreview, _lastKey);
        }
        ApplyMode();
    }

    // ------------------------------------------------------------------ toolbar handlers

    private void BackButton_Click(object sender, RoutedEventArgs e) => _ = RequestCloseAsync();

    private void UndoButton_Click(object sender, RoutedEventArgs e) => Undo();

    private void RedoButton_Click(object sender, RoutedEventArgs e) => Redo();

    private void SaveButton_Click(object sender, RoutedEventArgs e) => _ = SaveAsync();

    private void RotateLeft_Click(object sender, RoutedEventArgs e) => Apply(s => EditGeometry.RotateQuarterTurn(s, -1));

    private void RotateRight_Click(object sender, RoutedEventArgs e) => Apply(s => EditGeometry.RotateQuarterTurn(s, +1));

    private void FlipH_Click(object sender, RoutedEventArgs e) => Apply(EditGeometry.FlipHorizontal);

    private void FlipV_Click(object sender, RoutedEventArgs e) => Apply(EditGeometry.FlipVertical);

    private void ResetGeometry_Click(object sender, RoutedEventArgs e) => Apply(EditGeometry.ResetGeometry);

    private void ResetColor_Click(object sender, RoutedEventArgs e) => Apply(EditGeometry.ResetColor);

    private void UndoAnnotation_Click(object sender, RoutedEventArgs e)
    {
        AnnotationLayer.CancelInteraction();
        if (_history.Current.Annotations.Count > 0)
        {
            Apply(s => s with { Annotations = s.Annotations.RemoveAt(s.Annotations.Count - 1) });
        }
    }

    private void ClearAnnotations_Click(object sender, RoutedEventArgs e)
    {
        AnnotationLayer.CancelInteraction();
        if (_history.Current.Annotations.Count > 0)
        {
            Apply(s => s with { Annotations = ImmutableList<EditAnnotation>.Empty });
        }
    }

    // ------------------------------------------------------------------ save / close

    private void SetBusy(bool busy)
    {
        _busy = busy;
        BusyRing.IsActive = busy;
        BusyRing.Visibility = busy ? Visibility.Visible : Visibility.Collapsed;
        SaveButton.IsEnabled = !busy;
        BackButton.IsEnabled = !busy;
        ModeBar.IsEnabled = !busy;
        BottomBar.IsHitTestVisible = !busy;
        CanvasArea.IsHitTestVisible = !busy;
    }

    private static string Describe(int status) => status switch
    {
        NativeStatus.ProtectedSource => "专业原片格式受保护，请使用“另存为…”导出",
        NativeStatus.FileExists => "目标文件已存在",
        NativeStatus.Unsupported => "当前构建不支持该导出格式",
        NativeStatus.NotFound => "目标文件夹不存在",
        NativeStatus.IoError => "写入失败（磁盘已满、文件被占用或没有权限？）",
        NativeStatus.OutOfMemory => "内存不足",
        NativeStatus.Cancelled => "已取消",
        NativeStatus.InvalidArg => "参数无效",
        _ => "未知错误",
    };

    private async Task SaveAsync()
    {
        if (_busy || !_active || _source is null || XamlRoot is null)
        {
            return;
        }
        AnnotationLayer.CommitText();
        CommitLive();
        SetCompare(false);
        _busy = true;  // blocks re-entrance while the dialogs are open
        SaveDialogResult? choice;
        string? dest = null;
        try
        {
            choice = await SaveExportDialog.ShowAsync(XamlRoot, ActualTheme, _sourcePath, _sourceHdr, _sourceAnimated,
                                                      DimChanged);
            if (choice is null || choice.Action == SaveAction.Cancel)
            {
                return;
            }
            if (choice.Action == SaveAction.Overwrite)
            {
                if (!await SaveExportDialog.ConfirmOverwriteAsync(XamlRoot, ActualTheme,
                                                                  System.IO.Path.GetFileName(_sourcePath), DimChanged))
                {
                    return;
                }
                dest = _sourcePath;
            }
            else
            {
                dest = await PickDestinationAsync(choice.Format);
                if (dest is null)
                {
                    return;
                }
            }
        }
        finally
        {
            _busy = false;
            DimChanged?.Invoke(false);  // safety net: every dialog is closed here
        }
        await ExportAsync(choice, dest);
    }

    private async Task ExportAsync(SaveDialogResult choice, string dest)
    {
        if (_source is null)
        {
            return;
        }
        // The picker / confirmation already approved replacing an existing file.
        var request = new ExportRequest(choice.Format, choice.Hdr, choice.Quality, choice.KeepExif, AllowOverwrite: true);
        EditState state = _history.Current;
        NativeImage source = _source;
        string sourcePath = _sourcePath;
        SetBusy(true);
        HintRequested?.Invoke("正在保存…");
        int status;
        try
        {
            status = await Task.Run(() => NativeEdit.Export(source, sourcePath, dest, state, request, null));
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            status = NativeStatus.Failed;
        }
        finally
        {
            SetBusy(false);
        }
        if (status == NativeStatus.Ok)
        {
            _history.MarkSaved();
            Finish(new EditorExit(choice.Action == SaveAction.Overwrite ? EditorExitKind.Overwritten : EditorExitKind.Exported,
                                  dest));
            return;
        }
        if (choice.Action == SaveAction.SaveAs)
        {
            RemoveEmptyPlaceholder(dest);
        }
        HintRequested?.Invoke($"保存失败：{Describe(status)}");
    }

    /// <summary>
    /// The save picker may leave an empty placeholder file; drop it when the export failed
    /// (the atomic writer never leaves a partial file, so a 0-byte file can only be that).
    /// </summary>
    private static void RemoveEmptyPlaceholder(string path)
    {
        try
        {
            var info = new FileInfo(path);
            if (info.Exists && info.Length == 0)
            {
                info.Delete();
            }
        }
        catch (IOException)
        {
        }
        catch (UnauthorizedAccessException)
        {
        }
    }

    private async Task<string?> PickDestinationAsync(ExportFormat format)
    {
        string extension = NativeEdit.Extension(format);
        var picker = new FileSavePicker
        {
            SuggestedStartLocation = PickerLocationId.PicturesLibrary,
            SuggestedFileName = System.IO.Path.GetFileNameWithoutExtension(_sourcePath) + "_edited",
            DefaultFileExtension = extension,
            SettingsIdentifier = "yaiv-editor-export",
        };
        string label = format switch
        {
            ExportFormat.Jpeg => "JPEG 图像",
            ExportFormat.Png => "PNG 图像",
            ExportFormat.Webp => "WebP 图像",
            ExportFormat.Tiff => "TIFF 图像",
            ExportFormat.Bmp => "BMP 图像",
            ExportFormat.Jxl => "JPEG XL 图像",
            _ => "图像",
        };
        picker.FileTypeChoices.Add(label, new List<string> { extension });
        nint hwnd = WindowHandleProvider?.Invoke() ?? nint.Zero;
        if (hwnd != nint.Zero)
        {
            InitializeWithWindow.Initialize(picker, hwnd);
        }
        StorageFile? file = await picker.PickSaveFileAsync();
        return file is null || string.IsNullOrEmpty(file.Path) ? null : file.Path;
    }

    private async Task RequestCloseAsync()
    {
        if (_busy || !_active || XamlRoot is null)
        {
            return;
        }
        AnnotationLayer.CancelInteraction();
        CommitLive();
        SetCompare(false);
        if (_history.IsDirty)
        {
            _busy = true;
            bool discard;
            try
            {
                discard = await SaveExportDialog.ConfirmDiscardAsync(XamlRoot, ActualTheme, DimChanged);
            }
            finally
            {
                _busy = false;
                DimChanged?.Invoke(false);
            }
            if (!discard)
            {
                return;
            }
        }
        Finish(new EditorExit(EditorExitKind.Cancelled, null));
    }

    private void Finish(EditorExit exit)
    {
        End();
        Exited?.Invoke(this, exit);
    }

    /// <summary>Tears the session down and gives every native buffer back.</summary>
    private void End()
    {
        _active = false;
        _renderTimer.Stop();
        _commitTimer.Stop();
        _renderCancel?.Cancel();
        _renderQueued = false;
        _comparing = false;
        CropLayer.Detach();
        AnnotationLayer.Detach();
        CropLayer.Visibility = Visibility.Collapsed;
        AnnotationLayer.Visibility = Visibility.Collapsed;
        CompareBadge.Visibility = Visibility.Collapsed;
        _lastPreview?.Dispose();
        _lastPreview = null;
        _original?.Dispose();
        _original = null;
        _source?.Dispose();
        _source = null;
        if (_viewer is not null)
        {
            _viewer.Margin = new Thickness(0);
            _viewer = null;
        }
        NativeEdit.Trim();
        Visibility = Visibility.Collapsed;
    }
}
