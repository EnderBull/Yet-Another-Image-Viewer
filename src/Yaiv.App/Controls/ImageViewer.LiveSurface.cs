// SPDX-License-Identifier: GPL-3.0-or-later
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Windows.Graphics.DirectX.Direct3D11;
using Windows.Media.Playback;
using System.Runtime.InteropServices;
using WinRT;

namespace Yaiv.App.Controls;

public sealed partial class ImageViewer
{
    [DllImport("Yaiv.Native.dll")]
    private static extern int yaiv_live_attach(nint panel, uint width, uint height, out nint chain, out nint surface);
    [DllImport("Yaiv.Native.dll")]
    private static extern int yaiv_live_present(nint chain);
    [DllImport("Yaiv.Native.dll")]
    private static extern void yaiv_live_detach(nint panel);

    private LiveSurface? _frontSurface, _backSurface;

    // Unlike MediaPlayerElement, the frame server lets the playback clock run
    // without a second presentation queue at initial play and native loop restart.
    private sealed class LiveSurface(ImageViewer viewer, MediaPlayer player, bool backup) : IDisposable
    {
        private readonly object _gate = new();
        private SwapChainPanel? _panel;
        private nint _chain;
        private IDirect3DSurface? _surface;
        private volatile bool _closed, _failed;
        private bool _presented;
        private Canvas Layer => backup ? viewer.LiveLayerB : viewer.LiveLayer;
        private MediaPlayerElement Element => backup ? viewer.LivePlayerB : viewer.LivePlayer;

        public void Prepare()
        {
            try
            {
                player.IsVideoFrameServerEnabled = true;
                player.MediaOpened += Opened;
            }
            catch (Exception ex) when (ex is COMException or NotSupportedException)
            {
                Element.SetMediaPlayer(player);
                player.AutoPlay = !backup;
            }
        }

        private void Opened(MediaPlayer sender, object args) =>
            viewer.DispatcherQueue.TryEnqueue(Attach);

        private void Attach()
        {
            if (_closed || _failed || _panel != null) return;
            try
            {
                if (player.Source is MediaPlaybackItem item && item.VideoTracks.Count > 0)
                {
                    var properties = item.VideoTracks[0].GetEncodingProperties().Properties;
                    // Keep PQ and HLG on the system HDR presentation path.
                    if (properties.TryGetValue(new Guid("5fb0fce9-be5c-4935-a811-ec838f8eed93"), out var transfer)
                        && transfer is uint value && value is 15 or 16)
                    {
                        UseSystemPlayer();
                        return;
                    }
                }
                uint w = player.PlaybackSession.NaturalVideoWidth, h = player.PlaybackSession.NaturalVideoHeight;
                if (w == 0 || h == 0) { UseSystemPlayer(); return; }
                // The swap chain uses video pixels. The outer layer already
                // follows the photograph's zoom, rotation and pan.
                double fit = Math.Min(Layer.Width / w, Layer.Height / h);
                var panel = new SwapChainPanel
                {
                    Width = w, Height = h, Opacity = 0,
                    RenderTransform = new Microsoft.UI.Xaml.Media.CompositeTransform
                    {
                        ScaleX = fit, ScaleY = fit,
                        TranslateX = (Layer.Width - w * fit) / 2,
                        TranslateY = (Layer.Height - h * fit) / 2
                    }
                };
                _panel = panel;
                Layer.Children.Add(panel);
                Marshal.ThrowExceptionForHR(yaiv_live_attach(((IWinRTObject)panel).NativeObject.ThisPtr,
                    w, h, out _chain, out var abi));
                try { _surface = MarshalInterface<IDirect3DSurface>.FromAbi(abi); }
                finally { Marshal.Release(abi); }
                player.VideoFrameAvailable += CopyVideo;
                if (!backup && !viewer.LivePaused) player.Play();
            }
            catch (Exception ex)
            {
                System.Diagnostics.Debug.WriteLine(ex);
                UseSystemPlayer();
            }
        }

        private void CopyVideo(MediaPlayer sender, object args)
        {
            lock (_gate)
            {
                if (_surface == null || _failed || _closed) return;
                try
                {
                    sender.CopyFrameToVideoSurface(_surface);
                    Marshal.ThrowExceptionForHR(yaiv_live_present(_chain));
                    if (!_presented)
                    {
                        _presented = true;
                        viewer.DispatcherQueue.TryEnqueue(() => { if (_panel != null) _panel.Opacity = 1; });
                    }
                }
                catch (Exception ex)
                {
                    System.Diagnostics.Debug.WriteLine(ex);
                    _failed = true;
                    viewer.DispatcherQueue.TryEnqueue(UseSystemPlayer);
                }
            }
        }

        private void UseSystemPlayer()
        {
            if (_closed) return;
            _failed = true;
            Release();
            try
            {
                player.IsVideoFrameServerEnabled = false;
                Element.SetMediaPlayer(player);
                if (!viewer.LivePaused && (viewer._liveActiveIsB == backup || viewer._liveCrossfadeActive)) player.Play();
            }
            catch (Exception ex)
            {
                if (backup) viewer.FallbackToHardLoop();
                else
                {
                    viewer.StopLivePhoto();
                    viewer.LivePlaybackFailed?.Invoke(ex.Message);
                }
            }
        }

        private void Release()
        {
            player.MediaOpened -= Opened;
            player.VideoFrameAvailable -= CopyVideo;
            lock (_gate)
            {
                if (_panel != null)
                {
                    yaiv_live_detach(((IWinRTObject)_panel).NativeObject.ThisPtr);
                    Layer.Children.Remove(_panel);
                    _panel = null;
                }
                _surface?.Dispose();
                _surface = null;
                if (_chain != 0) Marshal.Release(_chain);
                _chain = 0;
            }
        }

        public void Dispose()
        {
            _closed = true;
            Release();
        }
    }
}
