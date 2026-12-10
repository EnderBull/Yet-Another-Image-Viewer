// SPDX-License-Identifier: GPL-3.0-or-later
using Yaiv.App.Interop;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private static readonly SemaphoreSlim LuminanceWorker = new(1);
    private CancellationTokenSource? _luminanceWork;
    private int _luminanceWorkSequence = -1;
    private int _luminanceSequence = -1;
    private string? _luminancePath;
    private NativeLuminanceStats? _luminanceResult;
    private bool _luminancePreview;

    private void CancelLuminance(bool clear = false)
    {
        _luminanceWork?.Cancel();
        _luminanceWork = null;
        if (clear)
        {
            _info?.SetLuminance(null);
        }
    }

    private async void RefreshLuminance(string path, NativeImage? image, bool astronomical, int sequence)
    {
        if (astronomical && _luminanceWork is not null && _luminanceWorkSequence == sequence)
        {
            return;  // changing stretch or texture quality does not change the source pixels
        }
        bool preview = !astronomical && image is not null &&
            (image.Info.Flags & (NativeImageFlags.Downscaled | NativeImageFlags.EmbeddedPreview |
                NativeImageFlags.DocumentPreview | NativeImageFlags.Vector)) != 0;
        if (_luminanceSequence == sequence && _luminanceResult is { } result &&
            string.Equals(path, _luminancePath, StringComparison.OrdinalIgnoreCase) &&
            (astronomical || preview == _luminancePreview))
        {
            _info?.SetLuminance(result, astronomical ? "原亮度" : preview ? "预览" : null);
            return;
        }

        CancelLuminance();
        if ((!astronomical && image is null) || !_infoOpen || _playing || _shownSequence != _sequence)
        {
            _info?.SetLuminance(null);
            return;
        }

        _info?.SetLuminance(null, "计算中");
        using var work = new CancellationTokenSource();
        using var nativeCancel = new DecodeCancellation();
        using var registration = work.Token.Register(nativeCancel.Cancel);
        using var frame = astronomical ? null : image?.Retain();
        _luminanceWork = work;
        _luminanceWorkSequence = sequence;
        try
        {
            await Task.Delay(240, work.Token);
            await LuminanceWorker.WaitAsync(work.Token);
            NativeLuminanceStats? stats;
            try
            {
                stats = await Task.Run(() =>
                {
                    var thread = Thread.CurrentThread;
                    var priority = thread.Priority;
                    try
                    {
                        thread.Priority = ThreadPriority.BelowNormal;
                        return NativeImage.MeasureLuminance(frame, astronomical ? path : null, nativeCancel);
                    }
                    finally
                    {
                        thread.Priority = priority;
                    }
                }, work.Token);
            }
            finally
            {
                LuminanceWorker.Release();
            }
            if (!work.IsCancellationRequested && _infoOpen && !_playing && sequence == _shownSequence &&
                sequence == _sequence && string.Equals(path, _currentPath, StringComparison.OrdinalIgnoreCase))
            {
                _luminanceSequence = sequence;
                _luminancePath = path;
                _luminancePreview = preview;
                _luminanceResult = stats;
                _info?.SetLuminance(stats, stats is null ? "无可用数据" : astronomical ? "原亮度" : preview ? "预览" : null);
            }
        }
        catch (OperationCanceledException) when (work.IsCancellationRequested)
        {
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException or InvalidOperationException)
        {
            if (ReferenceEquals(_luminanceWork, work))
            {
                _info?.SetLuminance(null, "无可用数据");
            }
        }
        finally
        {
            if (ReferenceEquals(_luminanceWork, work))
            {
                _luminanceWork = null;
            }
        }
    }

    private void RefreshFullInfo(NativeImage image)
    {
        if (_infoOpen && !_playing)
        {
            _infoRenderedSequence = -1;
            KeepInfoImage(image);
            RefreshInfoDrawer();
        }
    }
}
