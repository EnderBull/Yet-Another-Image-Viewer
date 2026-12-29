// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Imaging;
using System.Runtime.InteropServices.WindowsRuntime;
using Windows.Foundation;
using Yaiv.App.Interop;
using Driver = Yaiv.App.Interop.PrinterSettings;

namespace Yaiv.App.Controls;

public sealed partial class PhotoPrintDialog : UserControl
{
    private readonly ContentDialog _dialog;
    private readonly WriteableBitmap _bitmap;
    private readonly nint _owner;
    private WriteableBitmap? _gray;
    private Driver.Printer[] _printers = [];
    private Driver.Settings? _settings;
    private bool _busy, _closed;

    private bool FillPage => Sizing.SelectedIndex == 1;
    private int Percent => Sizing.SelectedIndex == 2 ? (int)Zoom.Value : 100;

    internal static async Task ShowAsync(XamlRoot root, ElementTheme theme, nint owner, string title,
        WriteableBitmap bitmap, Action<bool> onDimChanged)
    {
        var dialog = new ContentDialog
        {
            XamlRoot = root, RequestedTheme = theme, Title = "打印照片",
            PrimaryButtonText = "确认打印", CloseButtonText = "取消",
            IsPrimaryButtonEnabled = false, DefaultButton = ContentDialogButton.None
        };
        dialog.Resources["ContentDialogMaxWidth"] = 900.0;
        var view = new PhotoPrintDialog(dialog, owner, title, bitmap);
        dialog.Content = view;
        SettingsDialog.AttachSmoothDim(dialog, onDimChanged);
        dialog.Opened += async (_, _) => await view.ReadPrintersAsync();
        dialog.Closed += (_, _) => view._closed = true;
        dialog.PrimaryButtonClick += (_, args) =>
        {
            // A pending edit (including text not yet committed by NumberBox)
            // must never submit the previously previewed copy count.
            args.Cancel = view._busy || view._settings == null ||
                !int.TryParse(view.Copies.Text, out int copies) || copies != view._settings.Copies;
        };
        if (await dialog.ShowAsync() == ContentDialogResult.Primary && view._settings is { } settings)
            await DesktopPhotoPrinter.PrintAsync(title, bitmap, settings, view.FillPage, view.Percent);
    }

    private PhotoPrintDialog(ContentDialog dialog, nint owner, string title, WriteableBitmap bitmap)
    {
        InitializeComponent();
        _dialog = dialog;
        _owner = owner;
        _bitmap = bitmap;
        FileName.Text = title;
        Width = Math.Clamp(dialog.XamlRoot.Size.Width - 100, 260, 816);
        MaxHeight = Math.Max(130, dialog.XamlRoot.Size.Height - 192);
        LayoutGrid.SizeChanged += (_, e) =>
        {
            bool narrow = e.NewSize.Width < 620;
            OptionsColumn.Width = narrow ? new GridLength(1, GridUnitType.Star) : new GridLength(334);
            Grid.SetColumnSpan(DeviceOptionsContainer, narrow ? 2 : 1);
            Grid.SetColumn(PreviewPanel, narrow ? 0 : 1);
            Grid.SetColumnSpan(PreviewPanel, narrow ? 2 : 1);
            Grid.SetRow(PreviewPanel, narrow ? 1 : 0);
        };
        PrinterList.SelectionChanged += async (_, _) =>
        {
            if (!_busy && !_closed && PrinterList.SelectedIndex >= 0)
            {
                await FinishSelectionAsync();
                if (!_closed) await SelectPrinterAsync();
            }
        };
        Preferences.Click += (_, _) => OpenPreferences();
        PaperList.SelectionChanged += async (_, _) => await ChangeAsync();
        Orientation.SelectionChanged += async (_, _) => await ChangeAsync();
        Monochrome.Click += async (_, _) => await ChangeAsync();
        Copies.ValueChanged += async (_, _) => await ChangeAsync();
        Sizing.SelectionChanged += (_, _) =>
        {
            ZoomPanel.Visibility = Sizing.SelectedIndex == 2 ? Visibility.Visible : Visibility.Collapsed;
            UpdatePreview();
        };
        Zoom.ValueChanged += (_, _) => UpdatePreview();
        PreviewHost.SizeChanged += (_, _) => UpdatePreview();
        SetBusy(true);
    }

    // Let the combo box finish closing (including its accessibility event)
    // before disabling the control for a potentially slow driver call.
    private async Task FinishSelectionAsync()
    {
        _busy = true;
        _dialog.IsPrimaryButtonEnabled = false;
        await Task.Yield();
    }

    private void SetBusy(bool busy)
    {
        _busy = busy;
        Busy.IsActive = busy;
        PrinterList.IsEnabled = !busy && _printers.Length > 0;
        Preferences.IsEnabled = _dialog.IsPrimaryButtonEnabled = !busy && _settings != null;
        DeviceOptionsContainer.IsHitTestVisible = !busy;
        PaperList.IsEnabled = Preferences.IsEnabled;
        Copies.IsEnabled = Preferences.IsEnabled && _settings!.CopyLimit > 1;
        Orientation.IsEnabled = Preferences.IsEnabled && _settings!.CanRotate;
        Monochrome.IsEnabled = Preferences.IsEnabled && _settings!.CanColor;
        if (busy) Status.Text = "";
    }

    private async Task ReadPrintersAsync()
    {
        try
        {
            _printers = await Task.Run(Driver.Installed);
            if (_closed) return;
            PrinterList.ItemsSource = _printers.Select(p => p.Name).ToArray();
            if (_printers.Length == 0) throw new InvalidOperationException();
            PrinterList.SelectedIndex = 0;
            await SelectPrinterAsync();
        }
        catch (Exception)
        {
            if (_closed) return;
            PrinterList.PlaceholderText = "未找到打印机";
            Status.Text = "请检查 Windows 打印服务并确认已安装打印机。";
            SetBusy(false);
        }
    }

    private async Task SelectPrinterAsync()
    {
        var printer = _printers[PrinterList.SelectedIndex];
        SetBusy(true);
        _settings = null;
        Paper.Visibility = Visibility.Collapsed;
        Summary.Text = "";
        PaperList.ItemsSource = null;
        try
        {
            var settings = await Task.Run(() => Driver.Load(printer));
            if (!_closed) Apply(settings);
        }
        catch (Exception)
        {
            if (!_closed) Status.Text = "无法读取打印机设置，请检查驱动或选择其他打印机。";
        }
        finally { if (!_closed) SetBusy(false); }
    }

    private async Task ChangeAsync()
    {
        if (_busy || _closed || _settings is not { } current || PaperList.SelectedIndex < 0) return;
        await FinishSelectionAsync();
        if (_closed) return;
        short paper = current.Papers[PaperList.SelectedIndex].Id;
        bool landscape = Orientation.SelectedIndex == 1, color = Monochrome.IsChecked == false;
        short copies = double.IsFinite(Copies.Value) ? (short)Math.Round(Copies.Value) : current.Copies;
        SetBusy(true);
        try
        {
            var next = await Task.Run(() => Driver.Change(current, paper, landscape, color, copies));
            if (_closed) return;
            Apply(next);
            if (next.PaperId != paper || next.Landscape != landscape || next.Color != color || next.Copies != copies)
                Status.Text = "打印机调整了部分选项，请核对当前设置。";
        }
        catch (Exception)
        {
            if (_closed) return;
            Apply(current);
            Status.Text = "打印机不支持此设置，已恢复上一次预览。";
        }
        finally { if (!_closed) SetBusy(false); }
    }

    private void OpenPreferences()
    {
        if (_busy || _settings is not { } current) return;
        SetBusy(true);
        try { Apply(Driver.Preferences(_owner, current) ?? current); }
        catch (Exception) { Status.Text = "无法打开打印机属性，请检查打印机驱动。"; }
        finally { SetBusy(false); }
    }

    private void Apply(Driver.Settings settings)
    {
        if (settings.Papers != _settings?.Papers)
            PaperList.ItemsSource = settings.Papers.Select(p => p.Name).ToArray();
        _settings = settings;
        PaperList.SelectedIndex = Array.FindIndex(settings.Papers, p => p.Id == settings.PaperId);
        Orientation.SelectedIndex = settings.Landscape ? 1 : 0;
        Copies.Maximum = settings.CopyLimit;
        Copies.Value = settings.Copies;
        Monochrome.IsChecked = !settings.Color;
        Monochrome.Content = settings.CanColor ? "以灰度打印" : "黑白打印（此打印机仅支持黑白）";
        Photo.Source = settings.Color ? _bitmap : _gray ??= GrayPreview(_bitmap);
        UpdatePreview();
    }

    private void UpdatePreview()
    {
        if (_closed || _settings is not { } settings) return;
        var page = settings.Page;
        double width = PreviewHost.ActualWidth - 32, height = PreviewHost.ActualHeight - 32;
        if (width <= 0 || height <= 0) return;
        double inchesX = (double)page.Width / page.DpiX, inchesY = (double)page.Height / page.DpiY;
        double ratio = Math.Min(width / inchesX, height / inchesY);
        double sx = ratio / page.DpiX, sy = ratio / page.DpiY;
        Paper.Width = page.Width * sx;
        Paper.Height = page.Height * sy;
        Paper.Visibility = Visibility.Visible;
        Canvas.SetLeft(Printable, page.Left * sx);
        Canvas.SetTop(Printable, page.Top * sy);
        Printable.Clip = new RectangleGeometry
        {
            Rect = new Rect(0, 0, page.PrintableWidth * sx, page.PrintableHeight * sy)
        };
        var box = DesktopPhotoPrinter.FitPage(_bitmap.PixelWidth, _bitmap.PixelHeight, page, FillPage, Percent);
        Canvas.SetLeft(Photo, box.X * sx);
        Canvas.SetTop(Photo, box.Y * sy);
        Photo.Width = box.Width * sx;
        Photo.Height = box.Height * sy;
        ZoomText.Text = $"{Percent}%";
        Summary.Text = $"{inchesX * 25.4:0} × {inchesY * 25.4:0} 毫米   ·   1 页   ·   {settings.Copies} 份";
        double mmX = 25.4 * Math.Min(box.Width, page.PrintableWidth) / page.DpiX;
        double mmY = 25.4 * Math.Min(box.Height, page.PrintableHeight) / page.DpiY;
        string fit = box.Width > page.PrintableWidth || box.Height > page.PrintableHeight
            ? "边缘将被裁切" : "完整显示";
        Status.Text = $"照片约 {mmX:0.#} × {mmY:0.#} 毫米，{fit}。";
    }

    // Sample a small grayscale preview without allocating a second full-size photo.
    private static WriteableBitmap GrayPreview(WriteableBitmap source)
    {
        int w = source.PixelWidth, h = source.PixelHeight;
        double scale = Math.Min(1.0, 800.0 / Math.Max(w, h));
        int pw = Math.Max(1, (int)(w * scale)), ph = Math.Max(1, (int)(h * scale));
        var preview = new WriteableBitmap(pw, ph);
        using var input = source.PixelBuffer.AsStream();
        using var output = preview.PixelBuffer.AsStream();
        byte[] row = new byte[w * 4];
        for (int y = 0; y < ph; y++)
        {
            input.Position = (long)(y * h / ph) * row.Length;
            input.ReadExactly(row);
            for (int x = 0; x < pw; x++)
            {
                int i = x * w / pw * 4;
                byte gray = DesktopPhotoPrinter.Gray(row[i], row[i + 1], row[i + 2]);
                row[x * 4] = row[x * 4 + 1] = row[x * 4 + 2] = gray;
                row[x * 4 + 3] = row[i + 3];
            }
            output.Write(row, 0, pw * 4);
        }
        preview.Invalidate();
        return preview;
    }
}
