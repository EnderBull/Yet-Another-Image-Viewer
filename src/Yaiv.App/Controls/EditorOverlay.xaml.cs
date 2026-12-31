// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 / 5.2 (decisions Q6 / Q13 / Q14): unified secondary editor workspace.
//
// All three tool groups (Crop/Rotate, Basic Colour, Annotations/Redaction) live
// together in the fixed right sidebar and operate simultaneously on one unified
// full-canvas HDR preview (ImageViewer reserves right margin for SidePanel so
// the picture is never covered). Existing annotations & mosaics can be clicked
// on the canvas to select, move, resize via 8 handles, or re-edit properties
// (colour, thickness, strength, font size, outline width/colour, background
// opacity/lightness, text content).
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
using Windows.System;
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

    private static readonly (CropAspect Aspect, string LandscapeLabel, string PortraitLabel, double IconW, double IconH)[] AspectChoices =
    {
        (CropAspect.Free,     "自由", "自由",  0,    0),
        (CropAspect.Original, "原图", "原图",  0,    0),
        (CropAspect.Square,   "1:1",  "1:1",   11.0, 11.0),
        (CropAspect.R4x3,     "4:3",  "3:4",   13.0, 10.0),
        (CropAspect.R3x2,     "3:2",  "2:3",   14.0,  9.5),
        (CropAspect.R16x9,    "16:9", "9:16",  15.0,  8.5),
    };

    // Index 0 = Select mode (pointing finger icon + "选择"); indices 1..7 = drawing tools.
    private static readonly (AnnotationKind? Kind, string Label, string Glyph, string Tip)[] ToolChoices =
    {
        (null, "选择", "\uE815", "选择已有批注/马赛克或拖动裁剪框 (V)"),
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
    private readonly List<Border?> _aspectIcons = new();
    private readonly List<TextBlock> _aspectLabels = new();
    private readonly List<ToggleButton> _toolButtons = new();
    private readonly List<Button> _swatches = new();
    private readonly List<Button> _outlineSwatches = new();

    private ImageViewer? _viewer;
    private NativeImage? _source;
    private string _sourcePath = string.Empty;
    private bool _sourceHdr;
    private bool _sourceAnimated;
    private uint _sourceWidth;
    private uint _sourceHeight;
    private readonly EditHistory _history = new(EditState.Identity);
    private EditState _live = EditState.Identity;
    private int _activeToolIndex;          // 0 = Select, 1..7 = draw tools
    private int _selectedAnnotation = -1;  // index in _live.Annotations, or -1
    private bool _active;
    private bool _busy;
    private bool _comparing;
    private bool _syncingUi;
    private int _colorIndex;
    private int _outlineColorIndex = 7;    // default black outline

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
        BuildOutlineSwatches();

        foreach (Slider s in new[] { BrightnessSlider, ContrastSlider, SaturationSlider, StraightenSlider })
        {
            s.ValueChanged += OnLiveSliderChanged;
            s.AddHandler(PointerReleasedEvent, new PointerEventHandler((_, _) => CommitLive()), handledEventsToo: true);
            s.AddHandler(PointerCaptureLostEvent, new PointerEventHandler((_, _) => CommitLive()), handledEventsToo: true);
        }

        foreach (Slider s in new[] { SizeSlider, StrengthSlider, OutlineWidthSlider, BgOpacitySlider, BgLightnessSlider })
        {
            s.ValueChanged += OnAnnotationSliderChanged;
            s.AddHandler(PointerReleasedEvent, new PointerEventHandler((_, _) => CommitLive()), handledEventsToo: true);
            s.AddHandler(PointerCaptureLostEvent, new PointerEventHandler((_, _) => CommitLive()), handledEventsToo: true);
        }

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
        ActualThemeChanged += (_, _) => RefreshAspectButtonVisuals();
        Visibility = Visibility.Collapsed;
    }

    // ------------------------------------------------------------------ host API

    internal Action<string>? HintRequested { get; set; }

    internal Action<bool>? DimChanged { get; set; }

    internal Func<nint>? WindowHandleProvider { get; set; }

    internal event EventHandler<EditorExit>? Exited;

    internal bool IsActive => _active;

    internal bool IsBusy => _busy;

    internal bool HasPendingChanges()
    {
        if (!_active)
        {
            return false;
        }
        AnnotationLayer.CommitText();
        CommitLive();
        return _history.IsDirty;
    }

    internal void Begin(ImageViewer viewer, NativeImage source, string sourcePath, bool animated, int turns = 0)
    {
        _viewer = viewer;
        _source = source;
        _sourcePath = sourcePath;
        _sourceHdr = source.IsHdr && source.Info.PixelFormat == NativePixelFormat.Rgba16FloatPremultiplied;
        _sourceAnimated = animated;
        _sourceWidth = source.Info.Width;
        _sourceHeight = source.Info.Height;
        _history.Reset(EditState.Identity);
        _live = EditState.Identity with { RotateQuarter = turns };
        if (turns != 0) _history.Push(_live);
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
        SelectTool(0);
        SelectColor(0, applyToSelected: false);
        SelectOutlineColor(7, applyToSelected: false);
        SyncControls();
        UpdateHistoryButtons();
        UpdateOverlayVisibility();
        UpdateViewerMargins();
        RenderOriginal();
        RequestRender();
    }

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
        int request = _renderRequest;
        EditState state = DisplayState();
        NativeImage source = _source;
        NativeImage? retained = source.Retain();
        if (retained is null)
        {
            return;
        }
        _detailRendering = true;
        (int Status, NativeImage? Image) result;
        try
        {
            result = await Task.Run(() =>
            {
                using (retained)
                {
                    int st = NativeEdit.RenderPreview(retained, state, 8192, false, null, out NativeImage? img);
                    return (st, img);
                }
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
            var (aspect, landLabel, _, iconW, iconH) = AspectChoices[i];
            var stack = new StackPanel
            {
                Orientation = Orientation.Horizontal,
                Spacing = 5,
                HorizontalAlignment = HorizontalAlignment.Center,
                VerticalAlignment = VerticalAlignment.Center,
            };
            Border? iconRect = null;
            if (iconW > 0 && iconH > 0)
            {
                iconRect = new Border
                {
                    Width = iconW,
                    Height = iconH,
                    BorderThickness = new Thickness(1.4),
                    CornerRadius = new CornerRadius(1.5),
                    VerticalAlignment = VerticalAlignment.Center,
                };
                stack.Children.Add(iconRect);
            }
            var labelBlock = new TextBlock
            {
                Text = landLabel,
                FontSize = 12,
                VerticalAlignment = VerticalAlignment.Center,
            };
            stack.Children.Add(labelBlock);

            var b = new ToggleButton
            {
                Content = stack,
                HorizontalAlignment = HorizontalAlignment.Stretch,
                Padding = new Thickness(4, 6, 4, 6),
            };
            if (IsRotatableAspect(aspect))
            {
                ToolTipService.SetToolTip(b, "再次点击切换横构图 / 竖构图");
            }
            Grid.SetRow(b, i / 3);
            Grid.SetColumn(b, i % 3);
            CropAspect value = aspect;
            b.Click += (_, _) => OnAspectChosen(value);
            _aspectButtons.Add(b);
            _aspectIcons.Add(iconRect);
            _aspectLabels.Add(labelBlock);
            AspectGrid.Children.Add(b);
        }
    }

    private static bool IsRotatableAspect(CropAspect aspect) =>
        aspect is CropAspect.R4x3 or CropAspect.R3x2 or CropAspect.R16x9;

    private void RefreshAspectButtonVisuals()
    {
        Brush normalBrush = Application.Current.Resources.TryGetValue("TextFillColorPrimaryBrush", out object? nb) && nb is Brush b1
            ? b1
            : new SolidColorBrush(Colors.White);
        Brush checkedBrush = Application.Current.Resources.TryGetValue("TextOnAccentFillColorPrimaryBrush", out object? cb) && cb is Brush b2
            ? b2
            : new SolidColorBrush(Colors.Black);

        (uint ow, uint oh) = Oriented;
        bool imgPortrait = oh > ow;

        for (int i = 0; i < AspectChoices.Length; ++i)
        {
            var (aspect, landLabel, portLabel, iconW, iconH) = AspectChoices[i];
            bool selected = _live.Aspect == aspect;
            _aspectButtons[i].IsChecked = selected;

            bool showPortrait = IsRotatableAspect(aspect) && (selected ? _live.AspectPortrait : imgPortrait);
            _aspectLabels[i].Text = showPortrait ? portLabel : landLabel;

            if (_aspectIcons[i] is Border icon)
            {
                icon.Width = showPortrait ? iconH : iconW;
                icon.Height = showPortrait ? iconW : iconH;
                icon.BorderBrush = selected ? checkedBrush : normalBrush;
            }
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
                Padding = new Thickness(2, 7, 2, 6),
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
            Button b = CreateSwatchButton(Palette[i], "批注颜色", () => SelectColor(index, applyToSelected: true));
            _swatches.Add(b);
            SwatchPanel.Children.Add(b);
        }
    }

    private void BuildOutlineSwatches()
    {
        for (int i = 0; i < Palette.Length; ++i)
        {
            int index = i;
            Button b = CreateSwatchButton(Palette[i], "描边颜色", () => SelectOutlineColor(index, applyToSelected: true), size: 25, dot: 15);
            _outlineSwatches.Add(b);
            OutlineSwatchPanel.Children.Add(b);
        }
    }

    private static Button CreateSwatchButton(Rgba8 color, string tooltip, Action onClick, double size = 28, double dot = 17)
    {
        var b = new Button
        {
            Width = size,
            Height = size,
            Padding = new Thickness(0),
            CornerRadius = new CornerRadius(size * 0.5),
            Background = new SolidColorBrush(Colors.Transparent),
            BorderThickness = new Thickness(2),
            Content = new Ellipse
            {
                Width = dot,
                Height = dot,
                Fill = new SolidColorBrush(color.ToColor()),
                Stroke = new SolidColorBrush(Windows.UI.Color.FromArgb(0x66, 0x80, 0x80, 0x80)),
                StrokeThickness = 1,
            },
        };
        ToolTipService.SetToolTip(b, tooltip);
        b.Click += (_, _) => onClick();
        return b;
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
        HighlightSwatches(_swatches, _colorIndex);
        AnnotationLayer.Color = Palette[_colorIndex];
        AnnotationLayer.UpdateLiveTextBoxStyle();
        if (applyToSelected && !_syncingUi && _selectedAnnotation >= 0 && _selectedAnnotation < _live.Annotations.Count)
        {
            EditAnnotation cur = _live.Annotations[_selectedAnnotation];
            if (cur.Color != Palette[_colorIndex])
            {
                CommitSelectedAnnotationEdit(cur with { Color = Palette[_colorIndex] }, immediateCommit: true);
            }
        }
    }

    private void SelectOutlineColor(int index, bool applyToSelected)
    {
        _outlineColorIndex = Math.Clamp(index, 0, Palette.Length - 1);
        HighlightSwatches(_outlineSwatches, _outlineColorIndex);
        Rgba8 oc = Palette[_outlineColorIndex];
        AnnotationLayer.OutlineColor = oc;
        if (applyToSelected && !_syncingUi && _selectedAnnotation >= 0 && _selectedAnnotation < _live.Annotations.Count)
        {
            EditAnnotation cur = _live.Annotations[_selectedAnnotation];
            if (cur.Kind == AnnotationKind.Text && cur.OutlineColor != oc)
            {
                CommitSelectedAnnotationEdit(cur with { OutlineColor = oc }, immediateCommit: true);
            }
        }
    }

    private static void HighlightSwatches(List<Button> list, int index)
    {
        Brush accent = Application.Current.Resources.TryGetValue("AccentFillColorDefaultBrush", out object? a) && a is Brush ab
            ? ab
            : new SolidColorBrush(Colors.DodgerBlue);
        for (int i = 0; i < list.Count; ++i)
        {
            list[i].BorderBrush = i == index ? accent : new SolidColorBrush(Colors.Transparent);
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

    // Outline width fraction of fontPx: 5%..100% -> 0.015..0.22
    private static float SliderToOutlineWidth(double sliderVal) =>
        (float)(0.015 + (Math.Clamp(sliderVal, 5.0, 100.0) - 5.0) / 95.0 * 0.205);

    private static double OutlineWidthToSlider(float frac)
    {
        float effective = frac > 0f ? frac : 0.06f;
        return Math.Clamp(5.0 + (effective - 0.015) / 0.205 * 95.0, 5.0, 100.0);
    }

    private Rgba8 CurrentBackgroundColor()
    {
        byte luma = (byte)Math.Clamp(Math.Round(BgLightnessSlider.Value * 2.55), 0, 255);
        byte alpha = (byte)Math.Clamp(Math.Round(BgOpacitySlider.Value * 2.55), 25, 255);
        return new Rgba8(luma, luma, luma, alpha);
    }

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
                HighlightSwatches(_swatches, swatch);

                SizeSlider.Value = Math.Round(sel.Kind == AnnotationKind.Text ? FontToSlider(sel.FontSize) : StrokeToSlider(sel.Size));
                StrengthSlider.Value = Math.Round(StrengthToSlider(sel.Strength));
                RegionToggle.IsChecked = sel.StrokeRegion;
                FillToggle.IsChecked = sel.Filled;
                OutlineToggle.IsChecked = sel.TextOutline;
                BackgroundToggle.IsChecked = sel.TextBackground;

                if (sel.Kind == AnnotationKind.Text)
                {
                    OutlineWidthSlider.Value = Math.Round(OutlineWidthToSlider(sel.TextOutlineWidth));
                    if (sel.OutlineColor.A > 0)
                    {
                        _outlineColorIndex = FindClosestSwatch(sel.OutlineColor);
                        HighlightSwatches(_outlineSwatches, _outlineColorIndex);
                    }
                    BgOpacitySlider.Value = Math.Clamp(Math.Round(sel.BackgroundColor.A / 2.55), 10, 100);
                    double bgLuma = (sel.BackgroundColor.R + sel.BackgroundColor.G + sel.BackgroundColor.B) / 3.0;
                    BgLightnessSlider.Value = Math.Clamp(Math.Round(bgLuma / 2.55), 0, 100);
                }
            }
            else
            {
                SelectedTextPanel.Visibility = Visibility.Collapsed;
            }

            UpdateAnnotationSliderLabels();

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

                TextOutlineOptions.Visibility = text && OutlineToggle.IsChecked == true ? Visibility.Visible : Visibility.Collapsed;
                TextBgOptions.Visibility = text && BackgroundToggle.IsChecked == true ? Visibility.Visible : Visibility.Collapsed;
            }
            else
            {
                ColorSection.Visibility = Visibility.Collapsed;
                SizeSection.Visibility = Visibility.Collapsed;
                StrengthSection.Visibility = Visibility.Collapsed;
                TogglePanel.Visibility = Visibility.Collapsed;
                TextOutlineOptions.Visibility = Visibility.Collapsed;
                TextBgOptions.Visibility = Visibility.Collapsed;
            }

            if (!showAnyProps)
            {
                AnnotateHint.Text = _live.Annotations.Count > 0
                    ? $"提示：可直接拖裁剪框，或点击画布上已有的 {_live.Annotations.Count} 项批注/马赛克拖拽 8 个手柄调整大小与属性。"
                    : "提示：选择模式下可直接拖动裁剪框，或点选已有批注/马赛克拖拽 8 个手柄调整大小。";
            }
            else if (hasSelection)
            {
                AnnotateHint.Text = "提示：拖动选中框的 8 个手柄可缩放大小，拖动内部可移动位置，按 Delete 可删除。";
            }
            else
            {
                AnnotateHint.Text = "提示：左键绘制，中键/右键拖动平移，滚轮缩放，按 V 或 Esc 回到选择模式。";
            }
        }
        finally
        {
            _syncingUi = false;
        }

        PushAnnotationDefaultsToLayer();
    }

    private void UpdateAnnotationSliderLabels()
    {
        SizeValueText.Text = $"{(int)Math.Round(SizeSlider.Value)}%";
        StrengthValueText.Text = $"{(int)Math.Round(StrengthSlider.Value)}%";
        OutlineWidthText.Text = $"{(int)Math.Round(OutlineWidthSlider.Value)}%";
        BgOpacityText.Text = $"{(int)Math.Round(BgOpacitySlider.Value)}%";
        BgLightnessText.Text = $"{(int)Math.Round(BgLightnessSlider.Value)}%";
    }

    private void PushAnnotationDefaultsToLayer()
    {
        AnnotationLayer.Color = Palette[_colorIndex];
        AnnotationLayer.StrokeSize = SliderToStroke(SizeSlider.Value);
        AnnotationLayer.FontSizeFraction = SliderToFont(SizeSlider.Value);
        AnnotationLayer.Strength = SliderToStrength(StrengthSlider.Value);
        AnnotationLayer.RegionStroke = RegionToggle.IsChecked == true;
        AnnotationLayer.Filled = FillToggle.IsChecked == true;
        AnnotationLayer.TextOutline = OutlineToggle.IsChecked == true;
        AnnotationLayer.TextOutlineWidth = SliderToOutlineWidth(OutlineWidthSlider.Value);
        AnnotationLayer.OutlineColor = Palette[_outlineColorIndex];
        AnnotationLayer.TextBackground = BackgroundToggle.IsChecked == true;
        AnnotationLayer.BackgroundColor = CurrentBackgroundColor();
        AnnotationLayer.UpdateLiveTextBoxStyle();
    }

    private void OnAnnotationSliderChanged(object sender, RangeBaseValueChangedEventArgs e)
    {
        UpdateAnnotationSliderLabels();
        if (_syncingUi || !_active)
        {
            return;
        }
        PushAnnotationDefaultsToLayer();

        if (_selectedAnnotation >= 0 && _selectedAnnotation < _live.Annotations.Count)
        {
            EditAnnotation cur = _live.Annotations[_selectedAnnotation];
            EditAnnotation? next = null;
            if (ReferenceEquals(sender, StrengthSlider))
            {
                next = cur with { Strength = SliderToStrength(StrengthSlider.Value) };
            }
            else if (ReferenceEquals(sender, SizeSlider))
            {
                next = cur.Kind == AnnotationKind.Text
                    ? cur with { FontSize = SliderToFont(SizeSlider.Value) }
                    : cur with { Size = SliderToStroke(SizeSlider.Value) };
            }
            else if (ReferenceEquals(sender, OutlineWidthSlider) && cur.Kind == AnnotationKind.Text)
            {
                next = cur with { TextOutlineWidth = SliderToOutlineWidth(OutlineWidthSlider.Value) };
            }
            else if ((ReferenceEquals(sender, BgOpacitySlider) || ReferenceEquals(sender, BgLightnessSlider)) &&
                     cur.Kind == AnnotationKind.Text)
            {
                next = cur with { BackgroundColor = CurrentBackgroundColor() };
            }

            if (next is not null)
            {
                CommitSelectedAnnotationEdit(next, immediateCommit: false);
            }
        }
    }

    private void OnAnnotationToggleClicked(object sender, RoutedEventArgs e)
    {
        if (_syncingUi || !_active)
        {
            return;
        }
        PushAnnotationDefaultsToLayer();
        AnnotationKind? kind = _selectedAnnotation >= 0 && _selectedAnnotation < _live.Annotations.Count
            ? _live.Annotations[_selectedAnnotation].Kind
            : ToolChoices[_activeToolIndex].Kind;
        if (kind is AnnotationKind.Mosaic or AnnotationKind.Blur)
        {
            SizeSection.Visibility = RegionToggle.IsChecked == true ? Visibility.Visible : Visibility.Collapsed;
        }
        if (kind == AnnotationKind.Text)
        {
            TextOutlineOptions.Visibility = OutlineToggle.IsChecked == true ? Visibility.Visible : Visibility.Collapsed;
            TextBgOptions.Visibility = BackgroundToggle.IsChecked == true ? Visibility.Visible : Visibility.Collapsed;
        }

        if (_selectedAnnotation >= 0 && _selectedAnnotation < _live.Annotations.Count)
        {
            EditAnnotation cur = _live.Annotations[_selectedAnnotation];
            EditAnnotation next = cur with
            {
                Filled = FillToggle.IsChecked == true && cur.Kind is AnnotationKind.Rectangle or AnnotationKind.Ellipse,
                TextOutline = OutlineToggle.IsChecked == true,
                TextOutlineWidth = SliderToOutlineWidth(OutlineWidthSlider.Value),
                OutlineColor = Palette[_outlineColorIndex],
                TextBackground = BackgroundToggle.IsChecked == true,
                BackgroundColor = CurrentBackgroundColor(),
            };
            CommitSelectedAnnotationEdit(next, immediateCommit: true);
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
            RefreshAspectButtonVisuals();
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
            (uint ow, uint oh) = Oriented;
            CropAspect fit = _live.Aspect == CropAspect.Free ? CropAspect.Original : _live.Aspect;
            double ratio = EditGeometry.AspectRatio(fit, ow, oh, _live.AspectPortrait);
            NormRect crop = EditGeometry.InscribedCropForRatio(ow, oh, deg, ratio);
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
            (uint ow, uint oh) = EditGeometry.OrientedSize(_sourceWidth, _sourceHeight, s.RotateQuarter);
            bool portrait = false;
            if (IsRotatableAspect(aspect))
            {
                // Re-clicking the active 4:3 / 3:2 / 16:9 button flips between landscape and portrait!
                portrait = s.Aspect == aspect ? !s.AspectPortrait : oh > ow;
            }
            NormRect crop = aspect == CropAspect.Free
                ? s.Crop
                : EditGeometry.InscribedCropForRatio(ow, oh, s.StraightenDeg,
                                                     EditGeometry.AspectRatio(aspect, ow, oh, portrait));
            return s with { Aspect = aspect, AspectPortrait = portrait, Crop = crop };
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
        CropLayer.AspectRatio = EditGeometry.AspectRatio(_live.Aspect, ow, oh, _live.AspectPortrait);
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
        int request = _renderRequest;
        EditState state = DisplayState();
        uint edge = PreviewEdge();
        NativeImage source = _source;
        NativeImage? retained = source.Retain();
        if (retained is null)
        {
            return;
        }
        var cancel = new DecodeCancellation();
        _rendering = true;
        _renderQueued = false;
        _renderCancel = cancel;
        (int Status, NativeImage? Image) result;
        try
        {
            result = await Task.Run(() =>
            {
                using (retained)
                {
                    int st = NativeEdit.RenderPreview(retained, state, edge, false, cancel, out NativeImage? img);
                    return (st, img);
                }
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
        NativeImage? retained = source.Retain();
        if (retained is null)
        {
            return;
        }
        (int Status, NativeImage? Image) result;
        try
        {
            result = await Task.Run(() =>
            {
                using (retained)
                {
                    int st = NativeEdit.RenderPreview(retained, EditState.Identity, edge, true, null, out NativeImage? img);
                    return (st, img);
                }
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
        NativeStatus.ProtectedSource => "目标文件受保护，请另存为新文件以保留原始数据",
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
            // A static re-encode would silently discard a video appended to the image.
            bool embedded = Imaging.ArchiveBook.For(_sourcePath) == null &&
                await MotionSource.FindAsync(_sourcePath, CancellationToken.None) is { Offset: > 0 };
            choice = await SaveExportDialog.ShowAsync(XamlRoot, ActualTheme, _sourcePath, _sourceHdr, _sourceAnimated,
                                                      DimChanged, allowOverwriteOption: !embedded && Imaging.ArchiveBook.For(_sourcePath) == null);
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
                dest = NativeEdit.PickSavePath(WindowHandleProvider?.Invoke() ?? nint.Zero,
                    Imaging.ArchiveBook.ExportFolder(_sourcePath), System.IO.Path.GetFileNameWithoutExtension(_sourcePath) + "_edited",
                    choice.Format);
                if (embedded && string.Equals(dest, _sourcePath, StringComparison.OrdinalIgnoreCase))
                {
                    HintRequested?.Invoke("请另存为新的静态图片，以保留原图中的实况视频");
                    return;
                }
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
        NativeImage? retained = source.Retain();
        if (retained is null)
        {
            return;
        }
        SetBusy(true);
        HintRequested?.Invoke("正在保存…");
        int status;
        try
        {
            status = await Task.Run(() =>
            {
                using (retained)
                {
                    return NativeEdit.Export(retained, sourcePath, dest, state, request, null);
                }
            });
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            status = NativeStatus.Failed;
        }
        finally
        {
            SetBusy(false);
        }
        if (!_active || !ReferenceEquals(source, _source))
        {
            return;
        }
        if (status == NativeStatus.Ok)
        {
            _history.MarkSaved();
            Finish(new EditorExit(choice.Action == SaveAction.Overwrite ? EditorExitKind.Overwritten : EditorExitKind.Exported,
                                  dest));
            return;
        }
        HintRequested?.Invoke($"保存失败：{Describe(status)}");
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
