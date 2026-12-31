// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using Microsoft.UI.Xaml;
using Yaiv.App.Controls;
using Yaiv.App.Settings;
using Yaiv.App.Interop;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private MotionSource? _liveSource;
    private CancellationTokenSource? _liveProbe;
    private CancellationTokenSource? _liveEffect;
    private bool _livePlaying, _liveMuted, _liveForcesSdr, _hdrBeforeLive;
    private LivePhotoMode _liveMode, _manualMode;
    private enum LiveTrigger { Manual, Automatic, Hold }
    private LiveTrigger _liveTrigger;
    private bool _skipAuto, _pendingPlay;
    private Microsoft.UI.Dispatching.DispatcherQueueTimer? _liveProgressTimer;

    private bool CanPreviewLive => _viewerMode && !_closing && !_editing && !_editorStarting &&
        !_playing && !AnyDialogOpen && !HasViewerPopup && !Viewer.Pannable && !Viewer.HoldingZoom && !Viewer.ShowingAstroGrid &&
        (_frameDrag == null || _frameDrag.PointerId == _holdPointer) && _turnAnimation == null && _outgoingPicture == null &&
        _shownSequence == _sequence && Viewer.HasPresentedImage && WindowChrome.IsForeground(Viewer.WindowHandle);

    private void CancelLiveAuto()
    {
        _skipAuto = true;
        _pendingPlay = false;
        if (_livePlaying && _liveTrigger == LiveTrigger.Automatic) StopLivePhotoPlayback();
    }

    private void ResetLiveState()
    {
        _liveProgressTimer?.Stop();
        _livePlaying = false;
        _liveTrigger = LiveTrigger.Manual;
        _liveMode = _manualMode;
        _liveMuted = AppConfig.Browse.LivePhotoMuted;
    }

    private void TrackLiveProgress()
    {
        if (_liveProgressTimer == null)
        {
            _liveProgressTimer = DispatcherQueue.CreateTimer();
            _liveProgressTimer.Interval = TimeSpan.FromMilliseconds(100);
            _liveProgressTimer.Tick += (_, _) => LiveProgress.Value = Viewer.LiveProgress;
        }
        LiveProgress.Value = 0;
        _liveProgressTimer.Start();
    }

    private async Task<bool> WouldDiscardMotionAsync(string path, string? dest)
    {
        if (!string.Equals(path, dest, StringComparison.OrdinalIgnoreCase) ||
            await MotionSource.FindAsync(path, CancellationToken.None) is not { Offset: > 0 }) return false;
        ShowHint("请另存为新的静态图片，以保留原图中的实况视频");
        return true;
    }

    private void ReadLiveSettings()
    {
        _liveMuted = AppConfig.Browse.LivePhotoMuted;
        _manualMode = _liveMode = (LivePhotoMode)Math.Clamp(AppConfig.Browse.LivePhotoEffect, 0, 4);
    }

    private void SaveLiveMode(object sender, RoutedEventArgs e)
    {
        AppConfig.Browse.LivePhotoEffect = (int)_manualMode;
        if (!AppConfig.TrySave(out string? error)) ShowHint($"设置保存失败：{error}");
    }

    private static string LiveModeLabel(LivePhotoMode mode) => mode switch
    {
        LivePhotoMode.Loop => "循环播放",
        LivePhotoMode.Bounce => "来回播放",
        LivePhotoMode.LongExposure => "长曝光",
        LivePhotoMode.Off => "关闭实况",
        _ => "Live",
    };


    private void ResetLivePhoto()
    {
        CancelLiveHold();
        _liveProbe?.Cancel();
        _liveProbe = null;
        _pendingPlay = false;
        _skipAuto = false;
        StopLivePhotoPlayback(refresh: false);
        _liveSource = null;
        ReadLiveSettings();
    }

    private async void StartLivePhotoProbe(string path)
    {
        if (_book != null || !AppConfig.Browse.DetectLivePhotos || !MotionSource.Supported(path)) return;
        if (_manualMode == LivePhotoMode.Off) return;
        long started = Environment.TickCount64;
        int sequence = _shownSequence;
        _liveProbe?.Cancel();
        using var pending = new CancellationTokenSource();
        _liveProbe = pending;
        try
        {
            // Skip intermediate frames during key repeat, including same-directory lookups on NAS.
            await Task.Delay(230, pending.Token);
            var source = await MotionSource.FindAsync(path, pending.Token);
            if (source == null || pending.IsCancellationRequested || _closing || !_viewerMode ||
                sequence != _shownSequence || sequence != _sequence || _playing) return;
            _liveSource = source;
            UpdateImageTools();
            if (_pendingPlay) { if (WindowChrome.IsForeground(Viewer.WindowHandle)) ToggleLivePhotoPlayback(); return; }
            if (_holdDue) { BeginLiveHold(); return; }
            if (_skipAuto || !AppConfig.Browse.LiveAutoPlay) return;
            int remaining = (int)(500 - (Environment.TickCount64 - started));
            if (remaining > 0) await Task.Delay(remaining, pending.Token);
            if (!_skipAuto && !pending.IsCancellationRequested && !_livePlaying && _liveSource == source &&
                _pictureDrag == null && _picturePress == null && _holdPointer == null && CanPreviewLive)
                StartLiveEffect(LiveTrigger.Automatic);
        }
        catch (OperationCanceledException) { }
        finally { if (_liveProbe == pending) _liveProbe = null; }
    }

    private void ToggleLivePhotoPlayback()
    {
        _skipAuto = true;
        if (_liveSource == null)
        {
            _pendingPlay = _liveProbe != null && !_pendingPlay;
            return;
        }
        _pendingPlay = false;
        if (!_livePlaying) StartLiveEffect();
        else if (!Viewer.ToggleLivePause()) StopLivePhotoPlayback();
        else UpdateImageTools();
    }

    private void LiveButton_Click(object sender, RoutedEventArgs e) => ToggleLivePhotoPlayback();

    private void LiveStop_Click(object sender, RoutedEventArgs e) => StopLivePhotoPlayback();

    private void LiveModeItem_Click(object sender, RoutedEventArgs e) =>
        SelectLiveMode(ReferenceEquals(sender, LiveModeLoopItem) ? LivePhotoMode.Loop
            : ReferenceEquals(sender, LiveModeBounceItem) ? LivePhotoMode.Bounce
            : ReferenceEquals(sender, LiveModeLongItem) ? LivePhotoMode.LongExposure : LivePhotoMode.Live);

    private void SelectLiveMode(LivePhotoMode mode)
    {
        if (_liveSource == null) return;
        CancelLiveHold();
        _manualMode = mode;
        StartLiveEffect();
    }

    private async void StartLiveEffect(LiveTrigger trigger = LiveTrigger.Manual)
    {
        if (_liveSource is not { } source || _editing || _editorStarting || !Viewer.HasPresentedImage ||
            _animation != null || _manualMode == LivePhotoMode.Off) return;
        StopLivePhotoPlayback(refresh: false);
        _skipAuto = true;
        _liveTrigger = trigger;
        _liveMuted = trigger == LiveTrigger.Automatic ? AppConfig.Browse.LiveAutoMuted : AppConfig.Browse.LivePhotoMuted;
        _liveMode = trigger == LiveTrigger.Manual ? _manualMode : LivePhotoMode.Live;
        using var operation = new CancellationTokenSource();
        _liveEffect = operation;
        var token = operation.Token;
        var mode = _liveMode;
        _livePlaying = true;
        UpdateImageTools();
        bool Ready() => !token.IsCancellationRequested && !_closing && _liveSource == source && _liveEffect == operation;
        var progress = new Progress<int>(percent =>
        {
            if (Ready()) ShowHint($"正在生成{LiveModeLabel(mode)} {percent}% · 再次点击可取消");
        });
        try
        {
            string folder = Path.Combine(AppSettings.DataDirectory, "LiveMotion");
            string movie = await Task.Run(() => source.MaterializeAsync(folder, false, null, token), token);
            if (!Ready()) return;
            var play = mode == LivePhotoMode.Loop ? LivePhotoPlayMode.Loop : LivePhotoPlayMode.Once;
            if (mode is LivePhotoMode.LongExposure or LivePhotoMode.Bounce)
            {
                ShowHint($"正在准备{LiveModeLabel(mode)} · 再次点击可取消");
                await LivePhoto.EffectGate.WaitAsync(token);
                try
                {
                    if (mode == LivePhotoMode.LongExposure)
                    {
                        var result = await Task.Run(() => LivePhoto.RenderLongExposureAsync(movie, token, progress), token);
                        if (!Ready()) return;
                        if (result is not { } image || !Viewer.ShowLiveStill(image.Pixels, image.Width, image.Height))
                            OnLivePlaybackFailed("长曝光生成失败");
                        else UpdateImageTools();
                        return;
                    }
                    movie = await source.MaterializeAsync(folder, true,
                        (input, output, ct) => LivePhoto.RenderBounceAsync(input, output, ct, progress), token);
                    play = LivePhotoPlayMode.BounceLoop;
                }
                finally { LivePhoto.EffectGate.Release(); }
            }
            long period = 0;
            var stream = play == LivePhotoPlayMode.BounceLoop
                ? await Task.Run(() => BounceStream.Open(movie, token, out period), token) : null;
            if (!Ready()) return;
            if (!Viewer.PlayLivePhoto(movie, _liveMuted, play, stream, period)) OnLivePlaybackFailed("视频无法打开");
            else
            {
                Viewer.HoldLiveEnd = _liveTrigger == LiveTrigger.Hold;
                TrackLiveProgress();
                UpdateImageTools();
            }
        }
        catch (OperationCanceledException) when (token.IsCancellationRequested) { }
        catch (Exception ex)
        {
            if (Ready()) OnLivePlaybackFailed(ex.Message);
        }
        finally { if (_liveEffect == operation) _liveEffect = null; }
    }

    private void StopLivePhotoPlayback(bool refresh = true)
    {
        if (refresh) _skipAuto = true;
        _pendingPlay = false;
        _liveEffect?.Cancel();
        _liveEffect = null;
        if (!_livePlaying && !Viewer.IsLivePhotoPlaying) return;
        ResetLiveState();
        Viewer.StopLivePhoto();
        SyncLiveSdrOverride();
        if (refresh) UpdateImageTools();
    }

    private void ToggleLivePhotoMuted()
    {
        if (_liveSource == null || _liveMode != LivePhotoMode.Live) return;
        _liveMuted = !_liveMuted;
        Viewer.SetLiveMuted(_liveMuted);
        if (_liveTrigger == LiveTrigger.Automatic) AppConfig.Browse.LiveAutoMuted = _liveMuted;
        else AppConfig.Browse.LivePhotoMuted = _liveMuted;
        if (!AppConfig.TrySave(out string? error))
        {
            ShowHint($"设置保存失败：{error}");
        }
        UpdateImageTools();
    }

    private void OnLivePlaybackEnded()
    {
        if (!_livePlaying)
        {
            return;
        }
        ResetLiveState();
        UpdateImageTools();
    }

    private void OnLivePlaybackFailed(string message)
    {
        Debug.WriteLine($"[LivePhoto] playback failed: {message}");
        bool wasPlaying = _livePlaying;
        ResetLiveState();
        if (wasPlaying)
        {
            UpdateImageTools();
        }
        ShowHint("实况不可用，已保留静图。请检查视频文件和系统 HEVC 支持");
    }

    private void UpdateLiveModeChecks()
    {
        LiveModeLiveItem.IsChecked = _manualMode == LivePhotoMode.Live;
        LiveModeLoopItem.IsChecked = _manualMode == LivePhotoMode.Loop;
        LiveModeBounceItem.IsChecked = _manualMode == LivePhotoMode.Bounce;
        LiveModeLongItem.IsChecked = _manualMode == LivePhotoMode.LongExposure;
    }

    /// <summary>Loop / Bounce / Long Exposure show SDR only; restores the user's HDR setting afterwards.</summary>
    private void SyncLiveSdrOverride()
    {
        bool force = _livePlaying && Viewer.IsLivePhotoPlaying &&
            _liveMode is LivePhotoMode.Loop or LivePhotoMode.Bounce or LivePhotoMode.LongExposure;
        if (force == _liveForcesSdr)
        {
            return;
        }
        _liveForcesSdr = force;
        if (force)
        {
            _hdrBeforeLive = Viewer.HdrOutputEnabled;
            Viewer.HdrOutputEnabled = false;
        }
        else
        {
            Viewer.HdrOutputEnabled = _hdrBeforeLive;
        }
    }

    private void LiveMuteButton_Click(object sender, RoutedEventArgs e) => ToggleLivePhotoMuted();

}
