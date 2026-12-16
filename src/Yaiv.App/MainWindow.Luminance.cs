// SPDX-License-Identifier: GPL-3.0-or-later
using Windows.System;
using Yaiv.App.Interop;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private const int LuminanceCacheCapacity = 24;
    private static readonly SemaphoreSlim LuminanceWorker = new(1);
    private readonly List<LuminanceCacheEntry> _recentLuminance = [];
    private CancellationTokenSource? _luminanceWork;
    private int _luminanceWorkSequence = -1;
    private LuminanceRendition _luminanceWorkRendition;
    private int _luminanceSequence = -1;
    private string? _luminancePath;
    private NativeLuminanceStats? _luminanceResult;
    private LuminanceRendition _luminanceRendition;

    private readonly record struct LuminanceRendition(bool Astronomical, uint Width, uint Height,
        NativePixelFormat PixelFormat, NativeImageFlags Flags, int TextureIndex = 0)
    {
        public bool Preview => (Flags & (NativeImageFlags.Downscaled | NativeImageFlags.EmbeddedPreview |
            NativeImageFlags.DocumentPreview | NativeImageFlags.Vector)) != 0;

        public bool CoveredBy(LuminanceRendition other) =>
            this == other || (TextureIndex == other.TextureIndex && Preview && !other.Preview);

        public string? Qualifier => Astronomical ? "原亮度" : Preview ? "预览" : null;
    }

    private readonly record struct LuminanceFileStamp(long Length, DateTime WrittenUtc, DateTime CreatedUtc);
    private readonly record struct LuminanceCacheEntry(string Path, LuminanceFileStamp Stamp,
        LuminanceRendition Rendition, NativeLuminanceStats Stats);

    private bool CanMeasureLuminance => _infoOpen && _viewerMode && !_editing && !_playing &&
        _heldKey == VirtualKey.None && _shownSequence == _sequence && Viewer.HasImage;

    private void CancelLuminance(bool clear = false)
    {
        _luminanceWork?.Cancel();
        _luminanceWork = null;
        if (clear)
        {
            _info?.SetLuminance(null);
        }
    }

    private void ResumeLuminance()
    {
        if (CanMeasureLuminance && _currentPath is { } path)
        {
            using var image = RetainInfoFrame();
            RefreshLuminance(path, image, ImageIsAstronomical, _shownSequence);
        }
    }

    private async void RefreshLuminance(string path, NativeImage? image, bool astronomical, int sequence)
    {
        if (!CanMeasureLuminance || (!astronomical && image is null))
        {
            return;
        }
        var info = image?.Info ?? default;
        var rendition = astronomical ? new LuminanceRendition(true, 0, 0, default, default) :
            new LuminanceRendition(false, info.Width, info.Height, info.PixelFormat, info.Flags, _ddsIndex);
        bool samePicture = _luminanceSequence == sequence && _luminanceResult.HasValue &&
            string.Equals(path, _luminancePath, StringComparison.OrdinalIgnoreCase);
        if (samePicture && rendition.CoveredBy(_luminanceRendition))
        {
            _info?.SetLuminance(_luminanceResult, _luminanceRendition.Qualifier);
            return;
        }
        if (_luminanceWork is not null && _luminanceWorkSequence == sequence &&
            rendition.CoveredBy(_luminanceWorkRendition))
        {
            return;
        }

        CancelLuminance();
        bool keepPreview = samePicture && rendition.TextureIndex == _luminanceRendition.TextureIndex &&
            _luminanceRendition.Preview && !rendition.Preview;
        _info?.SetLuminance(keepPreview ? _luminanceResult : null, keepPreview ? _luminanceRendition.Qualifier : "计算中");
        using var work = new CancellationTokenSource();
        using var nativeCancel = new DecodeCancellation();
        using var registration = work.Token.Register(nativeCancel.Cancel);
        using var frame = astronomical ? null : image?.Retain();
        _luminanceWork = work;
        _luminanceWorkSequence = sequence;
        _luminanceWorkRendition = rendition;
        try
        {
            var stats = await Task.Run(() => MeasureLuminanceAsync(path, rendition, frame, nativeCancel, work.Token), work.Token);
            if (ReferenceEquals(_luminanceWork, work) && !work.IsCancellationRequested && CanMeasureLuminance &&
                sequence == _shownSequence && string.Equals(path, _currentPath, StringComparison.OrdinalIgnoreCase) &&
                (stats is not null || !keepPreview))
            {
                _luminanceSequence = sequence;
                _luminancePath = path;
                _luminanceRendition = rendition;
                _luminanceResult = stats;
                _info?.SetLuminance(stats, stats is null ? "无可用数据" : rendition.Qualifier);
            }
        }
        catch (OperationCanceledException) when (work.IsCancellationRequested)
        {
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException or InvalidOperationException)
        {
            if (ReferenceEquals(_luminanceWork, work) && !keepPreview)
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

    private async Task<NativeLuminanceStats?> MeasureLuminanceAsync(string path, LuminanceRendition rendition,
        NativeImage? frame, DecodeCancellation nativeCancel, CancellationToken cancellation)
    {
        // File stamps are checked off the UI thread. A hit can skip the native decode queue.
        var stamp = ReadLuminanceStamp(path);
        cancellation.ThrowIfCancellationRequested();
        if (stamp is { } version)
        {
            lock (_recentLuminance)
            {
                int index = _recentLuminance.FindIndex(entry => entry.Rendition == rendition && entry.Stamp == version &&
                    string.Equals(entry.Path, path, StringComparison.OrdinalIgnoreCase));
                if (index >= 0)
                {
                    var hit = _recentLuminance[index];
                    _recentLuminance.RemoveAt(index);
                    _recentLuminance.Add(hit);
                    return hit.Stats;
                }
            }
        }

        await LuminanceWorker.WaitAsync(cancellation).ConfigureAwait(false);
        NativeLuminanceStats? stats;
        try
        {
            cancellation.ThrowIfCancellationRequested();
            var thread = Thread.CurrentThread;
            var priority = thread.Priority;
            try
            {
                thread.Priority = ThreadPriority.BelowNormal;
                stats = NativeImage.MeasureLuminance(frame, rendition.Astronomical ? path : null, nativeCancel);
            }
            finally
            {
                thread.Priority = priority;
            }
        }
        finally
        {
            LuminanceWorker.Release();
        }
        cancellation.ThrowIfCancellationRequested();
        if (stats is { } result && stamp is { } measuredVersion && ReadLuminanceStamp(path) == measuredVersion)
        {
            lock (_recentLuminance)
            {
                _recentLuminance.RemoveAll(entry => entry.Rendition == rendition &&
                    string.Equals(entry.Path, path, StringComparison.OrdinalIgnoreCase));
                if (_recentLuminance.Count == LuminanceCacheCapacity)
                {
                    _recentLuminance.RemoveAt(0);
                }
                _recentLuminance.Add(new LuminanceCacheEntry(path, measuredVersion, rendition, result));
            }
        }
        return stats;
    }

    private static LuminanceFileStamp? ReadLuminanceStamp(string path)
    {
        try
        {
            var file = new FileInfo(path);
            return new LuminanceFileStamp(file.Length, file.LastWriteTimeUtc, file.CreationTimeUtc);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return null;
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
