// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using Microsoft.UI.Xaml;
using Yaiv.App.Controls;
using Yaiv.App.Settings;

namespace Yaiv.App;

public sealed partial class MainWindow
{
    private MotionSource? _liveSource;
    private CancellationTokenSource? _liveProbe;
    private CancellationTokenSource? _liveEffect;
    private bool _livePlaying, _liveMuted, _liveForcesSdr, _hdrBeforeLive;
    private LivePhotoMode _liveMode;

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
        _liveMode = (LivePhotoMode)Math.Clamp(AppConfig.Browse.LivePhotoEffect, 0, 4);
    }

    private void SaveLiveMode()
    {
        AppConfig.Browse.LivePhotoEffect = (int)_liveMode;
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
        _liveProbe?.Cancel();
        _liveProbe = null;
        StopLivePhotoPlayback(refresh: false);
        _liveSource = null;
    }

    private async void StartLivePhotoProbe(string path)
    {
        if (_book != null || !AppConfig.Browse.DetectLivePhotos || !MotionSource.Supported(path)) return;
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
        }
        catch (OperationCanceledException) { }
        finally { if (_liveProbe == pending) _liveProbe = null; }
    }

    private void ToggleLivePhotoPlayback()
    {
        if (_liveSource is null || _editing || _editorStarting || _liveMode == LivePhotoMode.Off)
        {
            return;
        }
        if (_livePlaying)
        {
            StopLivePhotoPlayback();
        }
        else
        {
            StartLiveEffect();
        }
    }

    private void LiveButton_Click(object sender, RoutedEventArgs e) => ToggleLivePhotoPlayback();

    /// <summary>Right-click menu: switches the effect (or Live Off) for the current Live Photo.</summary>
    private void LiveModeItem_Click(object sender, RoutedEventArgs e)
    {
        if (ReferenceEquals(sender, LiveModeOffItem))
        {
            _liveMode = LivePhotoMode.Off;
            SaveLiveMode();
            StopLivePhotoPlayback(refresh: false);
            UpdateImageTools();
            return;
        }
        _liveMode = ReferenceEquals(sender, LiveModeLoopItem) ? LivePhotoMode.Loop
            : ReferenceEquals(sender, LiveModeBounceItem) ? LivePhotoMode.Bounce
            : ReferenceEquals(sender, LiveModeLongItem) ? LivePhotoMode.LongExposure
            : LivePhotoMode.Live;
        SaveLiveMode();
        if (_liveSource is null)
        {
            UpdateImageTools();
            return;
        }
        StopLivePhotoPlayback(refresh: false);
        StartLiveEffect();
    }

    private async void StartLiveEffect()
    {
        if (_liveSource is not { } source || _editing || _editorStarting || !Viewer.HasPresentedImage ||
            _animation != null || _liveMode == LivePhotoMode.Off) return;
        StopLivePhotoPlayback(refresh: false);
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
            var stream = play == LivePhotoPlayMode.BounceLoop
                ? await Task.Run(() => BounceStream.Open(movie, token), token) : null;
            if (!Ready()) return;
            if (!Viewer.PlayLivePhoto(movie, _liveMuted, play, stream)) OnLivePlaybackFailed("视频无法打开");
            else UpdateImageTools();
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
        _liveEffect?.Cancel();
        _liveEffect = null;
        if (!_livePlaying && !Viewer.IsLivePhotoPlaying) return;
        _livePlaying = false;
        Viewer.StopLivePhoto();
        SyncLiveSdrOverride();
        if (refresh) UpdateImageTools();
    }

    private void ToggleLivePhotoMuted()
    {
        _liveMuted = !_liveMuted;
        Viewer.SetLiveMuted(_liveMuted);
        AppConfig.Browse.LivePhotoMuted = _liveMuted;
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
        _livePlaying = false;
        UpdateImageTools();
    }

    private void OnLivePlaybackFailed(string message)
    {
        Debug.WriteLine($"[LivePhoto] playback failed: {message}");
        bool wasPlaying = _livePlaying;
        _livePlaying = false;
        if (wasPlaying)
        {
            UpdateImageTools();
        }
        ShowHint("实况不可用，已保留静图。请检查视频文件和系统 HEVC 支持");
    }

    private void UpdateLiveModeChecks()
    {
        LiveModeLiveItem.IsChecked = _liveMode == LivePhotoMode.Live;
        LiveModeLoopItem.IsChecked = _liveMode == LivePhotoMode.Loop;
        LiveModeBounceItem.IsChecked = _liveMode == LivePhotoMode.Bounce;
        LiveModeLongItem.IsChecked = _liveMode == LivePhotoMode.LongExposure;
        LiveModeOffItem.IsChecked = _liveMode == LivePhotoMode.Off;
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
