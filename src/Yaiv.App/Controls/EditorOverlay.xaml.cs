// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 / 5.1 (decisions Q6 / Q13 / Q14): unified secondary editor workspace.
//
// All three tool groups (Crop/Rotate, Basic Colour, Annotations/Redaction) live
// together in the fixed right sidebar and operate simultaneously on one unified
// full-canvas HDR preview (ImageViewer reserves right margin for SidePanel so
// the picture is never covered). Existing annotations & mosaics can be clicked
// on the canvas to select, move, resize via 8 handles, or re-edit properties
// (colour, thickness, strength, font size, toggles, text content).
using System.Collections.Immutable;
using Microsoft.UI;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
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
    private static readonly TimeSpan RenderDebounce = TimeSpan.FromMilliseconds(24);
    private static readonly TimeSpan SliderCommitDelay = TimeSpan.FromMilliseconds(650);

    private static readonly (CropAspect Aspect, string Label)[] AspectChoices =
    {
        (CropAspect.Free, "自由"),
        (CropAspect.Original, "原图"),
        (CropAspect.Square, "1:1"),
        (CropAspect.R4x3, "4:3"),
        (CropAspect.R3x2, "3:2"),
        (CropAspect.R16x9, "16:9"),
    };

    // Index 0 = Select / Crop mode (Kind is null); indices 1..7 = drawing tools.
    private static readonly (AnnotationKind? Kind, string Label, string Glyph, string Tip)[] ToolChoices =
    {
        (null, "选择裁剪", "\uE7A8", "裁剪与选中已有批注/马赛克 (V)"),
        (AnnotationKind.Brush, "画笔", "\uEE56", "自由画笔"),
        (AnnotationKind.Arrow, "箭头", "\uE72A", "绘制箭头"),
        (AnnotationKind.Rectangle, "矩形", "\uE739", "绘制矩形框"),
        (AnnotationKind.Ellipse, "椭圆", "\uEA3A", "绘制椭圆框"),
        (AnnotationKind.Text, "文字", "\uE8D2", "添加文字标注"),
        (AnnotationKind.Mosaic, "马赛克", "\uF0E2", "马赛克打码"),
        (AnnotationKind.Blur, "模糊", "\uE81E", "模糊打码"),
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
    private int _activeToolIndex;          // 0 = Select/Crop, 1..7 = draw tools
    private int _selectedAnnotation = -1;  // index in _live.Annotations, or -1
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
            s.AddHandler(PointerReleasedEvent, new PointerEventHandler((_, _) => CommitLive()), handledEventsToo: true);
            s.AddHandler(PointerCaptureLostEvent, new PointerEventHandler((_, _) => CommitLive()), handledEventsToo: true);
        }

        SizeSlider.Value = 35;
        SizeSlider.ValueChanged += OnAnnotationSliderChanged;
        SizeSlider.AddHandler(PointerReleasedEvent, new PointerEventHandler((_, _) => CommitLive()), handledEventsToo: true);
        SizeSlider.AddHandler(PointerCaptureLostEvent, new PointerEventHandler((_, _) => CommitLive()), handledEventsToo: true);

        StrengthSlider.Value = 35;
        StrengthSlider.ValueChanged += OnAnnotationSliderChanged;
        StrengthSlider.AddHandler(PointerReleasedEvent, new PointerEventHandler((_, _) => CommitLive()), handledEventsToo: true);
        StrengthSlider.AddHandler(PointerCaptureLostEvent, new PointerEventHandler((_, _) => CommitLive()), handledEventsToo: true);

        foreach (ToggleButton t in new[] { RegionToggle, FillToggle, OutlineToggle, BackgroundToggle })
        {
            t.Click += OnAnnotationToggleClicked;
        }

        SelectedTextBox.TextChanged += OnSelectedTextChanged;
        SelectedTextBox.LostFocus += (_, _) => CommitLive();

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

        AnnotationLayer.SetCropDelegate(CropLayer);
        AnnotationLayer.AnnotationCreated += OnAnnotationCreated;
        AnnotationLayer.SelectionChanged += OnAnnotationSelectionChanged;
        AnnotationLayer.AnnotationChanging += OnAnnotationChanging;
        AnnotationLayer.AnnotationCommitted += OnAnnotationCommitted;

        TopBar.SizeChanged += (_, _) => UpdateViewerMargins();
        SidePanel.SizeChanged += (_, _) => UpdateViewerMargins();
        Visibility = Visibility.Collapsed;
    }

    // ------------------------------------------------------------------ host API

    internal Action<string>? HintRequested { get; set; }

    internal Action<bool>? DimChanged { get; set; }

    internal Func<nint>? WindowHandleProvider { get; set; }

    internal event EventHandler<EditorExit>? Exited;

    internal bool IsActive => _active;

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
        _selectedAnnotation = -1;
        _comparing = false;
        _shownKey = default;
        _lastKey = default;
        _clearPendingAfter = int.MaxValue;
        _active = true;
        Visibility = Visibility.Visible;
        CompareBadge.Visibility = Visibility.Collapsed;
        CropLayer.Attach(viewer);
        AnnotationLayer.Attach(viewer);
        SelectTool(0);   // Start in unified Select / Crop mode
        SelectColor(0, applyToSelected: false);
        SyncControls();
        UpdateHistoryButtons();
        UpdateOverlayVisibility();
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
            if (key == VirtualKey.Escape)
            {
                CommitLive();
                return false;
            }
            return false;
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
            case VirtualKey.V when !ctrl:
                SelectTool(0);
                return true;
            case VirtualKey.Delete when !ctrl && _selectedAnnotation >= 0:
                if (!repeat)
                {
                    DeleteSelectedAnnotation();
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
                    if (_selectedAnnotation >= 0)
                    {
                        SetSelectedAnnotation(-1);
                    }
                    else if (_activeToolIndex != 0)
                    {
                        SelectTool(0);
                    }
                    else
                    {
                        _ = RequestCloseAsync();
                    }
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

    // ------------------------------------------------------------------ sidebar construction

    private void BuildAspectButtons()
    {
        for (int i = 0; i < AspectChoices.Length; ++i)
        {
            (CropAspect aspect, string label) = AspectChoices[i];
            var b = new ToggleButton
            {
                Content = label,
                HorizontalAlignment = HorizontalAlignment.Stretch,
                Padding = new Thickness(4, 5, 4, 5),
                FontSize = 12,
            };
            Grid.SetRow(b, i / 3);
            Grid.SetColumn(b, i % 3);
            CropAspect value = aspect;
            b.Click += (_, _) => OnAspectChosen(value);
            _aspectButtons.Add(b);
            AspectGrid.Children.Add(b);
        }
    }

    private void BuildToolButtons()
    {
        for (int i = 0; i < ToolChoices.Length; ++i)
        {
            int index = i;
            var (_, label, glyph, tip) = ToolChoices[i];
            var content = new StackPanel
            {
                Spacing = 3,
                HorizontalAlignment = HorizontalAlignment.Center,
                VerticalAlignment = VerticalAlignment.Center,
            };
            content.Children.Add(new FontIcon
            {
                Glyph = glyph,
                FontSize = 14,
                HorizontalAlignment = HorizontalAlignment.Center,
            });
            content.Children.Add(new TextBlock
            {
                Text = label,
                FontSize = 11,
                HorizontalAlignment = HorizontalAlignment.Center,
            });

            var b = new ToggleButton
            {
                Content = content,
                HorizontalAlignment = HorizontalAlignment.Stretch,
                Padding = new Thickness(2, 6, 2, 5),
            };
            ToolTipService.SetToolTip(b, tip);
            AutomationProperties.SetName(b, label);
            b.Click += (_, _) => SelectTool(index);
            Grid.SetRow(b, i / 4);
            Grid.SetColumn(b, i % 4);
            _toolButtons.Add(b);
            ToolGrid.Children.Add(b);
        }
    }

    private void BuildSwatches()
    {
        for (int i = 0; i < Palette.Length; ++i)
        {
            int index = i;
            var b = new Button
            {
                Width = 28,
                Height = 28,
                Padding = new Thickness(0),
                CornerRadius = new CornerRadius(14),
                Background = new SolidColorBrush(Colors.Transparent),
                BorderThickness = new Thickness(2),
                Content = new Ellipse
                {
                    Width = 17,
                    Height = 17,
                    Fill = new SolidColorBrush(Palette[i].ToColor()),
                    Stroke = new SolidColorBrush(Windows.UI.Color.FromArgb(0x66, 0x80, 0x80, 0x80)),
                    StrokeThickness = 1,
                },
            };
            ToolTipService.SetToolTip(b, "批注颜色");
            b.Click += (_, _) => SelectColor(index, applyToSelected: true);
            _swatches.Add(b);
            SwatchPanel.Children.Add(b);
        }
    }

    private void SelectTool(int index)
    {
        AnnotationLayer.CommitText();
        int clamped = Math.Clamp(index, 0, ToolChoices.Length - 1);
        _activeToolIndex = clamped;
        for (int i = 0; i < _toolButtons.Count; ++i)
        {
            _toolButtons[i].IsChecked = i == clamped;
        }
        AnnotationKind? kind = ToolChoices[clamped].Kind;
        AnnotationLayer.IsSelectMode = kind is null;
        if (kind is AnnotationKind drawKind)
        {
            AnnotationLayer.Tool = drawKind;
            // Choosing a draw tool deselects an existing item so the user can immediately draw.
            if (_selectedAnnotation >= 0)
            {
                _selectedAnnotation = -1;
                AnnotationLayer.SelectedIndex = -1;
            }
        }
        SyncAnnotationControls();
    }

    private void SelectColor(int index, bool applyToSelected)
    {
        _colorIndex = Math.Clamp(index, 0, Palette.Length - 1);
        HighlightSwatch(_colorIndex);
        AnnotationLayer.Color = Palette[_colorIndex];
        if (applyToSelected && !_syncingUi && _selectedAnnotation >= 0 && _selectedAnnotation < _live.Annotations.Count)
        {
            EditAnnotation cur = _live.Annotations[_selectedAnnotation];
            if (cur.Color != Palette[_colorIndex])
            {
                CommitSelectedAnnotationEdit(cur with { Color = Palette[_colorIndex] }, immediateCommit: true);
            }
        }
    }

    private void HighlightSwatch(int index)
    {
        Brush accent = Application.Current.Resources.TryGetValue("AccentFillColorDefaultBrush", out object? a) && a is Brush ab
            ? ab
            : new SolidColorBrush(Colors.DodgerBlue);
        for (int i = 0; i < _swatches.Count; ++i)
        {
            _swatches[i].BorderBrush = i == index ? accent : new SolidColorBrush(Colors.Transparent);
        }
    }

    private static float SliderToStroke(double sliderVal) =>
        (float)(0.0015 * Math.Pow(40.0, Math.Clamp(sliderVal, 1.0, 100.0) / 100.0));

    private static double StrokeToSlider(float stroke) =>
        Math.Clamp(Math.Log(Math.Max(stroke, 0.0005f) / 0.0015) / Math.Log(40.0) * 100.0, 1.0, 100.0);

    private static float SliderToFont(double sliderVal) =>
        (float)(0.012 * Math.Pow(15.0, Math.Clamp(sliderVal, 1.0, 100.0) / 100.0));

    private static double FontToSlider(float font) =>
        Math.Clamp(Math.Log(Math.Max(font, 0.005f) / 0.012) / Math.Log(15.0) * 100.0, 1.0, 100.0);

    private static float SliderToStrength(double sliderVal) =>
        (float)(0.004 * Math.Pow(12.0, Math.Clamp(sliderVal, 1.0, 100.0) / 100.0));

    private static double StrengthToSlider(float strength) =>
        Math.Clamp(Math.Log(Math.Max(strength, 0.002f) / 0.004) / Math.Log(12.0) * 100.0, 1.0, 100.0);

    private static string DescribeKind(AnnotationKind kind) => kind switch
    {
        AnnotationKind.Brush => "画笔",
        AnnotationKind.Arrow => "箭头",
        AnnotationKind.Rectangle => "矩形",
        AnnotationKind.Ellipse => "椭圆",
        AnnotationKind.Text => "文字",
        AnnotationKind.Mosaic => "马赛克",
        AnnotationKind.Blur => "模糊",
        _ => "批注",
    };

    private static int FindClosestSwatch(Rgba8 color)
    {
        int best = 0;
        int bestD = int.MaxValue;
        for (int i = 0; i < Palette.Length; ++i)
        {
            int dr = color.R - Palette[i].R;
            int dg = color.G - Palette[i].G;
            int db = color.B - Palette[i].B;
            int d = dr * dr + dg * dg + db * db;
            if (d < bestD)
            {
                bestD = d;
                best = i;
            }
        }
        return best;
    }

    private void SyncAnnotationControls()
    {
        bool hasSelection = _selectedAnnotation >= 0 && _selectedAnnotation < _live.Annotations.Count;
        EditAnnotation? sel = hasSelection ? _live.Annotations[_selectedAnnotation] : null;
        AnnotationKind? effectiveKind = sel is not null ? sel.Kind : ToolChoices[_activeToolIndex].Kind;

        _syncingUi = true;
        try
        {
            SelectedBanner.Visibility = hasSelection ? Visibility.Visible : Visibility.Collapsed;
            if (sel is not null)
            {
                SelectedTitle.Text = $"已选中：{DescribeKind(sel.Kind)} ({_selectedAnnotation + 1}/{_live.Annotations.Count})";
                bool multi = _live.Annotations.Count > 1;
                PrevAnnotButton.Visibility = multi ? Visibility.Visible : Visibility.Collapsed;
                NextAnnotButton.Visibility = multi ? Visibility.Visible : Visibility.Collapsed;

                SelectedTextPanel.Visibility = sel.Kind == AnnotationKind.Text ? Visibility.Visible : Visibility.Collapsed;
                if (sel.Kind == AnnotationKind.Text && !string.Equals(SelectedTextBox.Text, sel.Text, StringComparison.Ordinal))
                {
                    SelectedTextBox.Text = sel.Text;
                }

                int swatch = FindClosestSwatch(sel.Color);
                _colorIndex = swatch;
                HighlightSwatch(swatch);

                SizeSlider.Value = Math.Round(sel.Kind == AnnotationKind.Text ? FontToSlider(sel.FontSize) : StrokeToSlider(sel.Size));
                StrengthSlider.Value = Math.Round(StrengthToSlider(sel.Strength));
                RegionToggle.IsChecked = sel.StrokeRegion;
                FillToggle.IsChecked = sel.Filled;
                OutlineToggle.IsChecked = sel.TextOutline;
                BackgroundToggle.IsChecked = sel.TextBackground;
            }
            else
            {
                SelectedTextPanel.Visibility = Visibility.Collapsed;
            }

            SizeValueText.Text = $"{(int)Math.Round(SizeSlider.Value)}%";
            StrengthValueText.Text = $"{(int)Math.Round(StrengthSlider.Value)}%";

            bool showAnyProps = effectiveKind is not null;
            if (effectiveKind is AnnotationKind kind)
            {
                bool region = kind is AnnotationKind.Mosaic or AnnotationKind.Blur;
                bool shape = kind is AnnotationKind.Rectangle or AnnotationKind.Ellipse;
                bool text = kind == AnnotationKind.Text;

                ColorSection.Visibility = region ? Visibility.Collapsed : Visibility.Visible;
                SizeLabel.Text = text ? "字号" : "粗细";
                bool showSize = !region || RegionToggle.IsChecked == true;
                SizeSection.Visibility = showSize ? Visibility.Visible : Visibility.Collapsed;
                StrengthSection.Visibility = region ? Visibility.Visible : Visibility.Collapsed;

                // Existing rectangle/stroke region mode is fixed by point structure; hide toggle while editing an existing item.
                RegionToggle.Visibility = region && !hasSelection ? Visibility.Visible : Visibility.Collapsed;
                FillToggle.Visibility = shape ? Visibility.Visible : Visibility.Collapsed;
                OutlineToggle.Visibility = text ? Visibility.Visible : Visibility.Collapsed;
                BackgroundToggle.Visibility = text ? Visibility.Visible : Visibility.Collapsed;
                TogglePanel.Visibility = (RegionToggle.Visibility == Visibility.Visible ||
                                          FillToggle.Visibility == Visibility.Visible ||
                                          OutlineToggle.Visibility == Visibility.Visible ||
                                          BackgroundToggle.Visibility == Visibility.Visible)
                    ? Visibility.Visible
                    : Visibility.Collapsed;
            }
            else
            {
                ColorSection.Visibility = Visibility.Collapsed;
                SizeSection.Visibility = Visibility.Collapsed;
                StrengthSection.Visibility = Visibility.Collapsed;
                TogglePanel.Visibility = Visibility.Collapsed;
            }

            if (!showAnyProps)
            {
                AnnotateHint.Text = _live.Annotations.Count > 0
                    ? $"提示：可直接拖裁剪框，或点击画布上已有的 {_live.Annotations.Count} 项批注/马赛克拖拽 8 个手柄调整大小与属性。"
                    : "提示：可直接拖动裁剪框或选择上方批注工具绘制，已有批注可点击选中并拖拽 8 个手柄调整大小。";
            }
            else if (hasSelection)
            {
                AnnotateHint.Text = "提示：拖动选中框的 8 个手柄可缩放大小，拖动内部可移动位置，按 Delete 可删除。";
            }
            else
            {
                AnnotateHint.Text = "提示：在画布上左键绘制，中键/右键拖动平移，滚轮缩放，按 V 或 Esc 回到裁剪/选择模式。";
            }
        }
        finally
        {
            _syncingUi = false;
        }

        // Push current drawing defaults into AnnotationLayer.
        AnnotationLayer.Color = Palette[_colorIndex];
        AnnotationLayer.StrokeSize = SliderToStroke(SizeSlider.Value);
        AnnotationLayer.FontSizeFraction = SliderToFont(SizeSlider.Value);
        AnnotationLayer.Strength = SliderToStrength(StrengthSlider.Value);
        AnnotationLayer.RegionStroke = RegionToggle.IsChecked == true;
        AnnotationLayer.Filled = FillToggle.IsChecked == true;
        AnnotationLayer.TextOutline = OutlineToggle.IsChecked == true;
        AnnotationLayer.TextBackground = BackgroundToggle.IsChecked == true;
    }

    private void OnAnnotationSliderChanged(object sender, RangeBaseValueChangedEventArgs e)
    {
        SizeValueText.Text = $"{(int)Math.Round(SizeSlider.Value)}%";
        StrengthValueText.Text = $"{(int)Math.Round(StrengthSlider.Value)}%";
        if (_syncingUi || !_active)
        {
            return;
        }
        AnnotationLayer.StrokeSize = SliderToStroke(SizeSlider.Value);
        AnnotationLayer.FontSizeFraction = SliderToFont(SizeSlider.Value);
        AnnotationLayer.Strength = SliderToStrength(StrengthSlider.Value);

        if (_selectedAnnotation >= 0 && _selectedAnnotation < _live.Annotations.Count)
        {
            EditAnnotation cur = _live.Annotations[_selectedAnnotation];
            EditAnnotation next = ReferenceEquals(sender, StrengthSlider)
                ? cur with { Strength = SliderToStrength(StrengthSlider.Value) }
                : cur.Kind == AnnotationKind.Text
                    ? cur with { FontSize = SliderToFont(SizeSlider.Value) }
                    : cur with { Size = SliderToStroke(SizeSlider.Value) };
            CommitSelectedAnnotationEdit(next, immediateCommit: false);
        }
    }

    private void OnAnnotationToggleClicked(object sender, RoutedEventArgs e)
    {
        if (_syncingUi || !_active)
        {
            return;
        }
        SyncToggleVisibilitiesAndDefaults();
        if (_selectedAnnotation >= 0 && _selectedAnnotation < _live.Annotations.Count)
        {
            EditAnnotation cur = _live.Annotations[_selectedAnnotation];
            EditAnnotation next = cur with
            {
                Filled = FillToggle.IsChecked == true && cur.Kind is AnnotationKind.Rectangle or AnnotationKind.Ellipse,
                TextOutline = OutlineToggle.IsChecked == true,
                TextBackground = BackgroundToggle.IsChecked == true,
            };
            CommitSelectedAnnotationEdit(next, immediateCommit: true);
        }
    }

    private void SyncToggleVisibilitiesAndDefaults()
    {
        AnnotationLayer.RegionStroke = RegionToggle.IsChecked == true;
        AnnotationLayer.Filled = FillToggle.IsChecked == true;
        AnnotationLayer.TextOutline = OutlineToggle.IsChecked == true;
        AnnotationLayer.TextBackground = BackgroundToggle.IsChecked == true;
        AnnotationKind? kind = _selectedAnnotation >= 0 && _selectedAnnotation < _live.Annotations.Count
            ? _live.Annotations[_selectedAnnotation].Kind
            : ToolChoices[_activeToolIndex].Kind;
        if (kind is AnnotationKind.Mosaic or AnnotationKind.Blur)
        {
            SizeSection.Visibility = RegionToggle.IsChecked == true ? Visibility.Visible : Visibility.Collapsed;
        }
    }

    private void OnSelectedTextChanged(object sender, TextChangedEventArgs e)
    {
        if (_syncingUi || !_active || _selectedAnnotation < 0 || _selectedAnnotation >= _live.Annotations.Count)
        {
            return;
        }
        EditAnnotation cur = _live.Annotations[_selectedAnnotation];
        if (cur.Kind != AnnotationKind.Text)
        {
            return;
        }
        string text = SelectedTextBox.Text.Replace("\r\n", "\n").Replace('\r', '\n');
        if (string.Equals(text, cur.Text, StringComparison.Ordinal))
        {
            return;
        }
        CommitSelectedAnnotationEdit(cur with { Text = text }, immediateCommit: false);
    }

    private void CommitSelectedAnnotationEdit(EditAnnotation updated, bool immediateCommit)
    {
        if (_selectedAnnotation < 0 || _selectedAnnotation >= _live.Annotations.Count)
        {
            return;
        }
        if (immediateCommit)
        {
            CommitLive();
            int idx = _selectedAnnotation;
            if (idx >= 0 && idx < _history.Current.Annotations.Count)
            {
                Commit(_history.Current with { Annotations = _history.Current.Annotations.SetItem(idx, updated) });
            }
            return;
        }
        _live = _live with { Annotations = _live.Annotations.SetItem(_selectedAnnotation, updated) };
        AnnotationLayer.SetAnnotations(_live.Annotations, _selectedAnnotation);
        ScheduleRender();
        _commitTimer.Stop();
        _commitTimer.Start();
    }

    private void SetSelectedAnnotation(int index)
    {
        CommitLive();
        _selectedAnnotation = index >= 0 && index < _live.Annotations.Count ? index : -1;
        AnnotationLayer.SetAnnotations(_live.Annotations, _selectedAnnotation);
        SyncAnnotationControls();
    }

    // ------------------------------------------------------------------ state & history

    /// <summary>Unified preview always renders the full straightened canvas with annotations and colour.</summary>
    private EditState DisplayState() => _live with { Crop = NormRect.Full };

    private (uint W, uint H) Oriented => EditGeometry.OrientedSize(_sourceWidth, _sourceHeight, _live.RotateQuarter);

    private void Commit(EditState next)
    {
        _commitTimer.Stop();
        _history.Push(next);
        _live = _history.Current;
        if (_selectedAnnotation >= _live.Annotations.Count)
        {
            _selectedAnnotation = _live.Annotations.Count - 1;
        }
        UpdateHistoryButtons();
        SyncControls();
        RequestRender();
    }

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
        if (_selectedAnnotation >= _live.Annotations.Count)
        {
            _selectedAnnotation = _live.Annotations.Count - 1;
        }
        UpdateHistoryButtons();
        SyncControls();
        RequestRender();
    }

    private void UpdateHistoryButtons()
    {
        UndoButton.IsEnabled = _history.CanUndo;
        RedoButton.IsEnabled = _history.CanRedo;
    }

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
        SyncAnnotationControls();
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
        if (_activeToolIndex != 0)
        {
            SelectTool(0);
        }
        Apply(s =>
        {
            NormRect crop = aspect == CropAspect.Free
                ? s.Crop
                : NativeEdit.InscribedCrop(_sourceWidth, _sourceHeight, s.RotateQuarter, s.StraightenDeg, aspect);
            return s with { Aspect = aspect, Crop = crop };
        });
        SyncControls();
    }

    private void OnAnnotationCreated(EditAnnotation annotation)
    {
        CommitLive();
        _clearPendingAfter = _renderRequest + 1;
        EditState next = _history.Current with { Annotations = _history.Current.Annotations.Add(annotation) };
        _selectedAnnotation = next.Annotations.Count - 1;
        Commit(next);
    }

    private void OnAnnotationSelectionChanged(int index)
    {
        SetSelectedAnnotation(index);
    }

    private void OnAnnotationChanging(int index, EditAnnotation updated)
    {
        if (index < 0 || index >= _live.Annotations.Count)
        {
            return;
        }
        _live = _live with { Annotations = _live.Annotations.SetItem(index, updated) };
        if (index == _selectedAnnotation && updated.Kind == AnnotationKind.Text)
        {
            _syncingUi = true;
            try
            {
                SizeSlider.Value = Math.Round(FontToSlider(updated.FontSize));
                SizeValueText.Text = $"{(int)Math.Round(SizeSlider.Value)}%";
            }
            finally
            {
                _syncingUi = false;
            }
        }
        ScheduleRender();
    }

    private void OnAnnotationCommitted(int index, EditAnnotation updated)
    {
        if (index < 0 || index >= _live.Annotations.Count)
        {
            return;
        }
        _live = _live with { Annotations = _live.Annotations.SetItem(index, updated) };
        CommitLive();
        SyncControls();
        RequestRender();
    }

    private void UpdateOverlayVisibility()
    {
        bool overlays = _active && !_comparing;
        CropLayer.Visibility = overlays ? Visibility.Visible : Visibility.Collapsed;
        AnnotationLayer.Visibility = overlays ? Visibility.Visible : Visibility.Collapsed;
        UpdateOverlayGeometry();
    }

    private void UpdateOverlayGeometry()
    {
        (uint ow, uint oh) = Oriented;
        CropLayer.AspectRatio = EditGeometry.AspectRatio(_live.Aspect, ow, oh);
        CropLayer.SetImageSize(ow, oh);
        CropLayer.Crop = _live.Crop;

        AnnotationLayer.LongEdgePixels = Math.Max(ow, oh);
        AnnotationLayer.ImageWidth = Math.Max(1.0, ow);
        AnnotationLayer.ImageHeight = Math.Max(1.0, oh);
        AnnotationLayer.OutputToCanvas = p => p;
        AnnotationLayer.SetAnnotations(_live.Annotations, _selectedAnnotation);
    }

    private void UpdateViewerMargins()
    {
        if (_active && _viewer is not null)
        {
            double sideW = SidePanel.ActualWidth > 0 ? SidePanel.ActualWidth : SidePanel.Width;
            double topH = TopBar.ActualHeight > 0 ? TopBar.ActualHeight : TopBar.Height;
            _viewer.Margin = new Thickness(0, topH, sideW, 0);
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
            _renderQueued = true;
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
            _viewer.BeginImage(key.W, key.H);
            _viewer.SetPreview(image);
            _shownKey = key;
        }
        else
        {
            _viewer.ReplaceRendition(image);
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
        UpdateOverlayVisibility();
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
            _selectedAnnotation = -1;
            Apply(s => s with { Annotations = ImmutableList<EditAnnotation>.Empty });
        }
    }

    private void PrevAnnotation_Click(object sender, RoutedEventArgs e)
    {
        int count = _live.Annotations.Count;
        if (count <= 0)
        {
            return;
        }
        int next = _selectedAnnotation <= 0 ? count - 1 : _selectedAnnotation - 1;
        SetSelectedAnnotation(next);
    }

    private void NextAnnotation_Click(object sender, RoutedEventArgs e)
    {
        int count = _live.Annotations.Count;
        if (count <= 0)
        {
            return;
        }
        int next = (_selectedAnnotation + 1) % count;
        SetSelectedAnnotation(next);
    }

    private void DeleteSelectedAnnotation_Click(object sender, RoutedEventArgs e) => DeleteSelectedAnnotation();

    private void DeleteSelectedAnnotation()
    {
        if (_selectedAnnotation < 0 || _selectedAnnotation >= _live.Annotations.Count)
        {
            return;
        }
        AnnotationLayer.CancelInteraction();
        CommitLive();
        int idx = _selectedAnnotation;
        if (idx >= 0 && idx < _history.Current.Annotations.Count)
        {
            EditState next = _history.Current with { Annotations = _history.Current.Annotations.RemoveAt(idx) };
            _selectedAnnotation = Math.Min(idx, next.Annotations.Count - 1);
            Commit(next);
        }
    }

    private void DeselectAnnotation_Click(object sender, RoutedEventArgs e) => SetSelectedAnnotation(-1);

    // ------------------------------------------------------------------ save / close

    private void SetBusy(bool busy)
    {
        _busy = busy;
        BusyRing.IsActive = busy;
        BusyRing.Visibility = busy ? Visibility.Visible : Visibility.Collapsed;
        SaveButton.IsEnabled = !busy;
        BackButton.IsEnabled = !busy;
        SidePanel.IsHitTestVisible = !busy;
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
        _busy = true;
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
            DimChanged?.Invoke(false);
        }
        await ExportAsync(choice, dest);
    }

    private async Task ExportAsync(SaveDialogResult choice, string dest)
    {
        if (_source is null)
        {
            return;
        }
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

    private void End()
    {
        _active = false;
        _selectedAnnotation = -1;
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
