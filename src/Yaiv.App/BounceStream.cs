// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.WindowsRuntime;
using Windows.Media.Core;
using Windows.Media.MediaProperties;

namespace Yaiv.App;

// Feed successive copies of the same compressed, silent track on one timeline.
// The decoder sees the next keyframe before it consumes the preceding tail.
internal sealed class BounceStream
{
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int Configure(uint width, uint height, uint numerator, uint denominator);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int Attribute(in Guid key, uint value);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int Packet(nint data, uint bytes, long pts, long dts, long duration, uint key);

    [DllImport("Yaiv.Native.dll", CharSet = CharSet.Unicode, ExactSpelling = true, CallingConvention = CallingConvention.Cdecl)]
    private static extern int yaiv_live_packets(string path, Configure configure, Attribute attribute, Packet packet);

    private sealed record Frame(byte[] Bytes, long Time, long Duration, bool Key);
    private readonly List<Frame> _frames = new();
    private long _epoch, _period;
    private int _index;

    internal static MediaStreamSource? Open(string path, CancellationToken token, out long period)
    {
        period = 0;
        try
        {
            var loop = new BounceStream();
            var format = VideoEncodingProperties.CreateH264();
            // No exception can cross a reverse P/Invoke boundary.
            int hr = yaiv_live_packets(path, (w, h, n, d) =>
            {
                try
                {
                    format.Width = w;
                    format.Height = h;
                    format.FrameRate.Numerator = n;
                    format.FrameRate.Denominator = d;
                    return 1;
                }
                catch (Exception) { return 0; }
            }, (in Guid key, uint value) =>
            {
                try { format.Properties[key] = value; return 1; }
                catch (Exception) { return 0; }
            }, (data, size, pts, dts, duration, key) =>
            {
                try
                {
                    if (token.IsCancellationRequested) return 0;
                    // Only the app's bounded, independently decodable I/P track
                    // is eligible. Leave other decode orders to file playback.
                    if (pts != dts || duration <= 0 || duration > TimeSpan.TicksPerSecond * 15 ||
                        (loop._frames.Count == 0 ? pts != 0 || key == 0 : pts <= loop._frames[^1].Time)) return 0;
                    byte[] bytes = new byte[size];
                    Marshal.Copy(data, bytes, 0, bytes.Length);
                    loop._frames.Add(new Frame(bytes, pts, duration, key != 0));
                    loop._period = pts + duration;
                    return 1;
                }
                catch (Exception) { return 0; }
            });
            token.ThrowIfCancellationRequested();
            if (hr < 0 || loop._frames.Count < 2) return null;
            var stream = new MediaStreamSource(new VideoStreamDescriptor(format))
            {
                CanSeek = false,
                BufferTime = TimeSpan.FromMilliseconds(150)
            };
            stream.SampleRequested += loop.Next;
            stream.Closed += loop.Close;
            period = loop._period;
            return stream;
        }
        catch (Exception ex) when (ex is COMException or ArgumentException or NotSupportedException or InvalidOperationException)
        {
            return null;
        }
    }

    private void Close(MediaStreamSource source, MediaStreamSourceClosedEventArgs args)
    {
        lock (_frames) _frames.Clear();
    }

    private void Next(MediaStreamSource source, MediaStreamSourceSampleRequestedEventArgs args)
    {
        lock (_frames)
        {
            if (_frames.Count == 0) return;
            var frame = _frames[_index];
            var sample = MediaStreamSample.CreateFromBuffer(frame.Bytes.AsBuffer(), TimeSpan.FromTicks(_epoch + frame.Time));
            sample.Duration = TimeSpan.FromTicks(frame.Duration);
            sample.KeyFrame = frame.Key;
            try { args.Request.Sample = sample; }
            catch (Exception ex) when (ex is COMException or ObjectDisposedException or InvalidOperationException)
            {
                // A navigation or close can invalidate an outstanding request.
                return;
            }
            if (++_index == _frames.Count)
            {
                _index = 0;
                _epoch += _period;
            }
        }
    }
}
