// SPDX-License-Identifier: GPL-3.0-or-later
using System.Buffers;
using System.Runtime.InteropServices;
using System.Text;
using Windows.Graphics.Imaging;
using Windows.Media.Editing;
using Windows.Media.MediaProperties;
using Windows.Media.Transcoding;
using Windows.Storage;

namespace Yaiv.App;

/// <summary>Live Photo effects selectable on the bottom-bar Live button.</summary>
internal enum LivePhotoMode
{
    Live,
    Loop,
    Bounce,
    LongExposure,
    Off,
}

/// <summary>
/// iPhone Live Photo pairing. iOS stores the still (HEIC / JPEG) next to its short
/// QuickTime movie with the same base name; the movie carries Apple's Live Photo
/// timed metadata (<c>com.apple.quicktime.still-image-time</c>) and content
/// identifier (<c>com.apple.quicktime.content.identifier</c>). The still's XMP may
/// or may not repeat the identifier (transferred / processed HEICs often drop it),
/// so pairing is by sibling name plus the movie's own Live Photo markers.
/// </summary>
internal static class LivePhoto
{
    private static ReadOnlySpan<byte> ContentIdentifier => "com.apple.quicktime.content.identifier"u8;
    private static ReadOnlySpan<byte> StillImageTime => "com.apple.quicktime.still-image-time"u8;

    /// <summary>
    /// Returns the paired <c>.MOV</c> path when <paramref name="imagePath"/> has a
    /// same-name sibling movie that is a Live Photo, otherwise null. Safe to call
    /// from a background thread.
    /// </summary>
    internal static string? FindPairedMovie(string imagePath)
    {
        try
        {
            string? directory = Path.GetDirectoryName(imagePath);
            string? stem = Path.GetFileNameWithoutExtension(imagePath);
            if (string.IsNullOrEmpty(directory) || string.IsNullOrEmpty(stem))
            {
                return null;
            }
            // Windows file systems are case-insensitive: one probe covers .MOV / .mov.
            string movie = Path.Combine(directory, stem + ".MOV");
            if (!File.Exists(movie) || string.Equals(movie, imagePath, StringComparison.OrdinalIgnoreCase))
            {
                return null;
            }
            return HasLivePhotoMarkers(movie) ? movie : null;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException or NotSupportedException)
        {
            return null;
        }
    }

    private static bool HasLivePhotoMarkers(string path)
    {
        const int ChunkSize = 1 << 20;
        const int Overlap = 64;  // longer than either marker
        byte[] buffer = ArrayPool<byte>.Shared.Rent(ChunkSize + Overlap);
        try
        {
            using var stream = new FileStream(path, FileMode.Open, FileAccess.Read,
                FileShare.ReadWrite | FileShare.Delete, 1 << 16, FileOptions.SequentialScan);
            int head = stream.Read(buffer, 0, 12);
            // ISO BMFF / QuickTime: a box header with the 'ftyp' fourcc at offset 4.
            if (head < 12 || buffer[4] != (byte)'f' || buffer[5] != (byte)'t' ||
                buffer[6] != (byte)'y' || buffer[7] != (byte)'p')
            {
                return false;
            }
            bool identifier = false;
            bool stillTime = false;
            int carry = head;
            while (true)
            {
                int read = stream.Read(buffer, carry, ChunkSize);
                if (read <= 0)
                {
                    break;
                }
                ReadOnlySpan<byte> span = buffer.AsSpan(0, carry + read);
                if (!identifier && span.IndexOf(ContentIdentifier) >= 0)
                {
                    identifier = true;
                }
                if (!stillTime && span.IndexOf(StillImageTime) >= 0)
                {
                    stillTime = true;
                }
                if (identifier && stillTime)
                {
                    return true;
                }
                carry = Math.Min(Overlap, span.Length);
                span[^carry..].CopyTo(buffer);
            }
            return identifier && stillTime;
        }
        finally
        {
            ArrayPool<byte>.Shared.Return(buffer);
        }
    }

    /// <summary>Aligned Long Exposure result: 8-bit BGRA pixels plus their canvas size.</summary>
    internal readonly record struct LongExposureResult(byte[] Pixels, int Width, int Height);

    /// <summary>
    /// Renders the iPhone-style Long Exposure still: decodes evenly spaced frames from
    /// the paired movie, estimates per-frame rotation (hand-held roll) and translation
    /// with phase correlation (to cancel hand shake), then averages the aligned frames into one
    /// 8-bit BGRA image (only SDR). Returns null on failure. Safe to call from a
    /// background thread.
    /// </summary>
    /// <param name="longSide">Longest side used for the frames and the output canvas;
    /// the movie's own (rotation-aware) aspect ratio is preserved, so portrait Live
    /// Photos produce a portrait still instead of a letterboxed landscape one. The
    /// default 1920 keeps iPhone Live Photos (1920x1440 / 1440x1920) at native size.</param>
    internal static async Task<LongExposureResult?> RenderLongExposureAsync(string moviePath, int longSide = 1920, int frames = 12)
    {
        try
        {
            StorageFile file = await StorageFile.GetFileFromPathAsync(moviePath);
            MediaClip clip = await MediaClip.CreateFromFileAsync(file);
            var composition = new MediaComposition();
            composition.Clips.Add(clip);
            double seconds = clip.OriginalDuration.TotalSeconds;
            if (seconds <= 0 || frames <= 0 || longSide <= 0)
            {
                return null;
            }
            // Thumbnails already honour the movie's rotation, so a portrait Live Photo
            // (natural thumbnail 1440x1920) needs a portrait canvas. Requesting a fixed
            // 960x720 would letterbox every portrait frame inside a landscape canvas with
            // black side bars. Probe the natural size once, then scale it to `longSide`.
            int naturalWidth, naturalHeight;
            using (var probeStream = await composition.GetThumbnailAsync(
                TimeSpan.FromSeconds(seconds * 0.5), 0, 0, VideoFramePrecision.NearestFrame))
            {
                BitmapDecoder probe = await BitmapDecoder.CreateAsync(probeStream);
                naturalWidth = (int)probe.PixelWidth;
                naturalHeight = (int)probe.PixelHeight;
            }
            if (naturalWidth <= 0 || naturalHeight <= 0)
            {
                return null;
            }
            int naturalLong = Math.Max(naturalWidth, naturalHeight);
            double scale = naturalLong > longSide ? (double)longSide / naturalLong : 1.0;
            int width = Math.Max(2, ((int)Math.Round(naturalWidth * scale)) & ~1);
            int height = Math.Max(2, ((int)Math.Round(naturalHeight * scale)) & ~1);
            int stride = width * height * 4;
            var captured = new List<byte[]>(frames);
            for (int i = 0; i < frames; i++)
            {
                TimeSpan at = TimeSpan.FromSeconds(seconds * (i + 0.5) / frames);
                using var stream = await composition.GetThumbnailAsync(at, width, height, VideoFramePrecision.NearestFrame);
                BitmapDecoder decoder = await BitmapDecoder.CreateAsync(stream);
                PixelDataProvider pixels = await decoder.GetPixelDataAsync(
                    BitmapPixelFormat.Bgra8, BitmapAlphaMode.Ignore, new BitmapTransform(),
                    ExifOrientationMode.IgnoreExifOrientation, ColorManagementMode.DoNotColorManage);
                byte[] data = pixels.DetachPixelData();
                if (data.Length != stride)
                {
                    continue;  // aspect mismatch: ignore this frame
                }
                captured.Add(data);
            }
            if (captured.Count == 0)
            {
                return null;
            }
            if (captured.Count == 1)
            {
                byte[] single = captured[0];
                byte[] copy = new byte[stride];
                Array.Copy(single, copy, stride);
                for (int k = 3; k < stride; k += 4)
                {
                    copy[k] = 255;
                }
                return new LongExposureResult(copy, width, height);
            }
            FrameTransform[] transforms = ComputeAlignmentTransforms(captured, width, height);
            return new LongExposureResult(CompositeAligned(captured, transforms, width, height), width, height);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException
            or NotSupportedException or InvalidOperationException or COMException)
        {
            return null;
        }
    }

    /// <summary>
    /// Renders a forward + reverse "bounce" video (H.264 MP4, no audio) for the paired movie.
    /// The reversed half is built from one-frame trimmed clones of the source clip placed in
    /// reverse timeline order, so the bounce can be played as ordinary forward playback —
    /// smooth at the source frame rate, with no negative-rate playback or seek stepping.
    /// Returns true when <paramref name="outputPath"/> was written.
    /// </summary>
    internal static async Task<bool> RenderBounceAsync(string moviePath, string outputPath)
    {
        try
        {
            StorageFile sourceFile = await StorageFile.GetFileFromPathAsync(moviePath);
            MediaClip clip = await MediaClip.CreateFromFileAsync(sourceFile);
            VideoEncodingProperties properties = clip.GetVideoEncodingProperties();
            double fps = properties.FrameRate.Denominator > 0
                ? (double)properties.FrameRate.Numerator / properties.FrameRate.Denominator
                : 30.0;
            if (fps < 1.0 || fps > 240.0)
            {
                fps = 30.0;
            }
            double seconds = clip.OriginalDuration.TotalSeconds;
            if (seconds <= 0 || properties.Width == 0 || properties.Height == 0)
            {
                return false;
            }
            int frames = Math.Max(2, (int)Math.Round(seconds * fps));
            double ticksPerFrame = clip.OriginalDuration.Ticks / (double)frames;
            var composition = new MediaComposition();
            composition.Clips.Add(clip);
            // Reversed half: frames N-2 … 0 (frame N-1 already shows at the end of the forward clip).
            for (int i = frames - 2; i >= 0; i--)
            {
                MediaClip part = clip.Clone();
                long start = (long)Math.Round(i * ticksPerFrame);
                long end = (long)Math.Round((i + 1) * ticksPerFrame);
                part.TrimTimeFromStart = TimeSpan.FromTicks(start);
                part.TrimTimeFromEnd = clip.OriginalDuration - TimeSpan.FromTicks(end);
                composition.Clips.Add(part);
            }
            string? folder = Path.GetDirectoryName(outputPath);
            if (string.IsNullOrEmpty(folder))
            {
                return false;
            }
            Directory.CreateDirectory(folder);
            StorageFolder outFolder = await StorageFolder.GetFolderFromPathAsync(folder);
            StorageFile outFile = await outFolder.CreateFileAsync(Path.GetFileName(outputPath), CreationCollisionOption.ReplaceExisting);
            MediaEncodingProfile profile = MediaEncodingProfile.CreateMp4(VideoEncodingQuality.HD1080p);
            profile.Audio = null;  // Bounce is always muted
            // Keep the movie's displayed aspect; cap the long side at 1920 and keep even sizes for H.264.
            double scale = Math.Min(1.0, 1920.0 / Math.Max(properties.Width, properties.Height));
            profile.Video.Width = (uint)Math.Max(2, (int)Math.Round(properties.Width * scale) & ~1);
            profile.Video.Height = (uint)Math.Max(2, (int)Math.Round(properties.Height * scale) & ~1);
            profile.Video.Bitrate = (uint)Math.Max(8_000_000u, properties.Bitrate);
            TranscodeFailureReason reason = await composition.RenderToFileAsync(outFile, MediaTrimmingPreference.Precise, profile);
            if (reason != TranscodeFailureReason.None)
            {
                try { await outFile.DeleteAsync(); } catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or COMException) { }
                return false;
            }
            PruneBounceCache(folder, outputPath);
            return true;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException
            or NotSupportedException or InvalidOperationException or COMException)
        {
            return false;
        }
    }

    /// <summary>Drops cached bounce videos older than 30 days (never the one just written).</summary>
    private static void PruneBounceCache(string folder, string keepPath)
    {
        try
        {
            DateTime cutoff = DateTime.UtcNow.AddDays(-30);
            foreach (string file in Directory.EnumerateFiles(folder, "*.bounce.mp4"))
            {
                if (string.Equals(file, keepPath, StringComparison.OrdinalIgnoreCase))
                {
                    continue;
                }
                if (File.GetLastWriteTimeUtc(file) < cutoff)
                {
                    File.Delete(file);
                }
            }
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
        }
    }

    private const double MaxRotationDegrees = 3.0;
    private const double CoarseRotationStepDegrees = 0.6;
    private const double FineRotationStepDegrees = 0.15;

    /// <summary>Per-frame alignment: small rotation about the image centre plus translation.</summary>
    private readonly record struct FrameTransform(double Angle, double Dx, double Dy);

    /// <summary>Per-worker scratch buffers so frames can be aligned in parallel without sharing state.</summary>
    private sealed class AlignmentScratch
    {
        public readonly float[] QBuf;
        public readonly float[] CandidateRe;
        public readonly float[] CandidateIm;
        public readonly float[] CrossRe;
        public readonly float[] CrossIm;
        public readonly float[] RotatedHalf;
        public readonly float[] FrameRe;
        public readonly float[] FrameIm;
        public readonly float[] FullCrossRe;
        public readonly float[] FullCrossIm;
        public readonly double[] FinePeaks;

        public AlignmentScratch(int qw, int qh, int qn, int w, int h, int n, int fineSteps)
        {
            QBuf = new float[qw * qh];
            CandidateRe = new float[qn * qn];
            CandidateIm = new float[qn * qn];
            CrossRe = new float[qn * qn];
            CrossIm = new float[qn * qn];
            RotatedHalf = new float[w * h];
            FrameRe = new float[n * n];
            FrameIm = new float[n * n];
            FullCrossRe = new float[n * n];
            FullCrossIm = new float[n * n];
            FinePeaks = new double[fineSteps + 1];
        }
    }

    /// <summary>
    /// Estimates, for every frame relative to the middle frame, a rotation about the image
    /// centre (hand-held roll) plus a translation (hand-held shake). The sample mapping is
    /// <c>source = centre + Rot(angle) * (target + (dx, dy) - centre)</c>: rotating a frame
    /// by <c>angle</c> and shifting it by <c>(dx, dy)</c> lines it up with the reference.
    /// Rotation is searched by maximising the phase-correlation peak of quarter-resolution
    /// luminance; translation then comes from the half-resolution phase correlation run on
    /// the de-rotated luminance. Frames are processed in parallel (one scratch set per worker).
    /// </summary>
    private static FrameTransform[] ComputeAlignmentTransforms(List<byte[]> frames, int width, int height)
    {
        int len = frames.Count;
        int refIdx = len / 2;
        var transforms = new FrameTransform[len];
        if (len <= 1)
        {
            return transforms;
        }
        transforms[refIdx] = new FrameTransform(0, 0, 0);

        // Half-resolution luminance: translation via phase correlation.
        int w = Math.Max(1, width / 2);
        int h = Math.Max(1, height / 2);
        int n = 1;
        while (n < Math.Max(w, h))
        {
            n <<= 1;
        }
        float[] window = HannWindow(w, h);
        var lum = new float[len][];
        for (int f = 0; f < len; f++)
        {
            lum[f] = DownsampleLuminance(frames[f], width, height, w, h, 2);
        }
        float[] refRe = new float[n * n];
        float[] refIm = new float[n * n];
        PrepareSpectrum(lum[refIdx], w, h, n, window, refRe, refIm);

        // Quarter-resolution luminance: rotation search (cheaper FFTs, still enough for roll).
        int qw = Math.Max(8, width / 4);
        int qh = Math.Max(8, height / 4);
        int qn = 1;
        while (qn < Math.Max(qw, qh))
        {
            qn <<= 1;
        }
        float[] qwindow = HannWindow(qw, qh);
        var qlum = new float[len][];
        for (int f = 0; f < len; f++)
        {
            qlum[f] = DownsampleLuminance(frames[f], width, height, qw, qh, 4);
        }
        float[] qRefRe = new float[qn * qn];
        float[] qRefIm = new float[qn * qn];
        PrepareSpectrum(qlum[refIdx], qw, qh, qn, qwindow, qRefRe, qRefIm);

        int coarseCount = (int)Math.Round(2 * MaxRotationDegrees / CoarseRotationStepDegrees);
        int fineSteps = (int)Math.Round(2 * CoarseRotationStepDegrees / FineRotationStepDegrees);
        double maxShift = Math.Min(width, height) * 0.25;

        Parallel.For(
            0,
            len,
            () => new AlignmentScratch(qw, qh, qn, w, h, n, fineSteps),
            (f, _, scratch) =>
            {
                if (f != refIdx)
                {
                    transforms[f] = EstimateFrameTransform(
                        lum[f], qlum[f], width, height, w, h, n, window,
                        qw, qh, qn, qwindow, qRefRe, qRefIm, refRe, refIm,
                        coarseCount, fineSteps, maxShift, scratch);
                }
                return scratch;
            },
            _ => { });
        return transforms;
    }

    private static FrameTransform EstimateFrameTransform(
        float[] halfLum, float[] quarterLum, int width, int height,
        int w, int h, int n, float[] window,
        int qw, int qh, int qn, float[] qwindow, float[] qRefRe, float[] qRefIm, float[] refRe, float[] refIm,
        int coarseCount, int fineSteps, double maxShift, AlignmentScratch scratch)
    {
        // 1) rotation: coarse sweep, fine sweep, then parabolic refinement.
        double bestAngle = 0;
        double bestPeak = double.NegativeInfinity;
        for (int i = 0; i <= coarseCount; i++)
        {
            double a = -MaxRotationDegrees + i * CoarseRotationStepDegrees;
            double peak = RotationPeak(quarterLum, qw, qh, qn, qwindow, qRefRe, qRefIm, scratch, a * Math.PI / 180.0);
            if (peak > bestPeak)
            {
                bestPeak = peak;
                bestAngle = a;
            }
        }
        double fineStart = bestAngle - CoarseRotationStepDegrees;
        int bestFine = fineSteps / 2;
        double bestFinePeak = double.NegativeInfinity;
        for (int i = 0; i <= fineSteps; i++)
        {
            double a = fineStart + i * FineRotationStepDegrees;
            scratch.FinePeaks[i] = RotationPeak(quarterLum, qw, qh, qn, qwindow, qRefRe, qRefIm, scratch, a * Math.PI / 180.0);
            if (scratch.FinePeaks[i] > bestFinePeak)
            {
                bestFinePeak = scratch.FinePeaks[i];
                bestFine = i;
            }
        }
        double angleDeg = fineStart + bestFine * FineRotationStepDegrees;
        if (bestFine > 0 && bestFine < fineSteps)
        {
            double left = scratch.FinePeaks[bestFine - 1];
            double center = scratch.FinePeaks[bestFine];
            double right = scratch.FinePeaks[bestFine + 1];
            double den = left - 2 * center + right;
            if (Math.Abs(den) > 1e-9)
            {
                double off = Math.Clamp(0.5 * (left - right) / den, -1, 1);
                angleDeg += off * FineRotationStepDegrees;
            }
        }
        double angle = angleDeg * Math.PI / 180.0;

        // 2) translation on the de-rotated half-resolution luminance.
        double mean = RotateLuminance(halfLum, w, h, angle, scratch.RotatedHalf);
        PrepareSpectrum(scratch.RotatedHalf, w, h, n, window, mean, scratch.FrameRe, scratch.FrameIm);
        CrossPower(refRe, refIm, scratch.FrameRe, scratch.FrameIm, scratch.FullCrossRe, scratch.FullCrossIm, n * n);
        Fft2D(scratch.FullCrossRe, scratch.FullCrossIm, n, true);
        int bestX = 0, bestY = 0;
        float best = float.NegativeInfinity;
        for (int y = 0; y < n; y++)
        {
            int off = y * n;
            for (int x = 0; x < n; x++)
            {
                float v = scratch.FullCrossRe[off + x];
                if (v > best)
                {
                    best = v;
                    bestX = x;
                    bestY = y;
                }
            }
        }
        double subX = ParabolicSubpixel(scratch.FullCrossRe, n, bestX, bestY, true);
        double subY = ParabolicSubpixel(scratch.FullCrossRe, n, bestX, bestY, false);
        double peakX = WrapSigned(bestX + subX, n);
        double peakY = WrapSigned(bestY + subY, n);
        // Correlation peak sits at the negated content shift, so negate to get the
        // sample offset that brings the frame back onto the reference grid.
        double dx = -peakX * 2.0;
        double dy = -peakY * 2.0;
        if (Math.Abs(dx) > maxShift || Math.Abs(dy) > maxShift || double.IsNaN(dx) || double.IsNaN(dy))
        {
            dx = 0;
            dy = 0;
        }
        return new FrameTransform(angle, dx, dy);
    }

    private static double RotationPeak(
        float[] quarterLum, int qw, int qh, int qn, float[] qwindow, float[] qRefRe, float[] qRefIm,
        AlignmentScratch scratch, double angleRadians)
    {
        double mean = RotateLuminance(quarterLum, qw, qh, angleRadians, scratch.QBuf);
        PrepareSpectrum(scratch.QBuf, qw, qh, qn, qwindow, mean, scratch.CandidateRe, scratch.CandidateIm);
        CrossPower(qRefRe, qRefIm, scratch.CandidateRe, scratch.CandidateIm, scratch.CrossRe, scratch.CrossIm, qn * qn);
        Fft2D(scratch.CrossRe, scratch.CrossIm, qn, true);
        float peak = float.NegativeInfinity;
        for (int k = 0; k < qn * qn; k++)
        {
            if (scratch.CrossRe[k] > peak)
            {
                peak = scratch.CrossRe[k];
            }
        }
        return peak;
    }

    private static double WrapSigned(double v, int n) => v > n / 2.0 ? v - n : v;

    private static double ParabolicSubpixel(float[] data, int n, int px, int py, bool xAxis)
    {
        int xm = xAxis ? (px - 1 + n) % n : px;
        int xp = xAxis ? (px + 1) % n : px;
        int ym = xAxis ? py : (py - 1 + n) % n;
        int yp = xAxis ? py : (py + 1) % n;
        float left = data[ym * n + xm];
        float right = data[yp * n + xp];
        float center = data[py * n + px];
        float den = left - 2 * center + right;
        if (MathF.Abs(den) < 1e-9f)
        {
            return 0;
        }
        double d = 0.5 * (left - right) / den;
        return Math.Clamp(d, -1, 1);
    }

    private static float[] HannWindow(int w, int h)
    {
        var window = new float[w * h];
        for (int y = 0; y < h; y++)
        {
            float wy = 0.5f - 0.5f * MathF.Cos(2f * MathF.PI * y / Math.Max(1, h - 1));
            for (int x = 0; x < w; x++)
            {
                float wx = 0.5f - 0.5f * MathF.Cos(2f * MathF.PI * x / Math.Max(1, w - 1));
                window[y * w + x] = wx * wy;
            }
        }
        return window;
    }

    private static float[] DownsampleLuminance(byte[] px, int width, int height, int outW, int outH, int factor)
    {
        var lum = new float[outW * outH];
        for (int y = 0; y < outH; y++)
        {
            int sy = y * factor;
            for (int x = 0; x < outW; x++)
            {
                int sx = x * factor;
                float sum = 0;
                for (int dy = 0; dy < factor; dy++)
                {
                    int yy = Math.Min(sy + dy, height - 1);
                    for (int dx = 0; dx < factor; dx++)
                    {
                        int xx = Math.Min(sx + dx, width - 1);
                        int i = (yy * width + xx) * 4;
                        sum += 0.114f * px[i] + 0.587f * px[i + 1] + 0.299f * px[i + 2];
                    }
                }
                lum[y * outW + x] = sum / (factor * factor);
            }
        }
        return lum;
    }

    private static void PrepareSpectrum(float[] lum, int w, int h, int n, float[] window, float[] re, float[] im)
    {
        double mean = 0;
        int count = w * h;
        for (int i = 0; i < count; i++)
        {
            mean += lum[i];
        }
        PrepareSpectrum(lum, w, h, n, window, mean / count, re, im);
    }

    private static void PrepareSpectrum(float[] lum, int w, int h, int n, float[] window, double mean, float[] re, float[] im)
    {
        Array.Clear(re, 0, n * n);
        Array.Clear(im, 0, n * n);
        for (int y = 0; y < h; y++)
        {
            int row = y * w;
            int dst = y * n;
            for (int x = 0; x < w; x++)
            {
                re[dst + x] = (lum[row + x] - (float)mean) * window[row + x];
            }
        }
        Fft2D(re, im, n, false);
    }

    private static void CrossPower(float[] ar, float[] ai, float[] br, float[] bi, float[] outRe, float[] outIm, int count)
    {
        for (int k = 0; k < count; k++)
        {
            float xr = ar[k], xi = ai[k], yr = br[k], yi = bi[k];
            // A * conj(B), phase-normalised.
            float x = xr * yr + xi * yi;
            float y = xi * yr - xr * yi;
            float mag = MathF.Sqrt(x * x + y * y) + 1e-6f;
            outRe[k] = x / mag;
            outIm[k] = y / mag;
        }
    }

    /// <summary>
    /// Bilinear-samples <paramref name="src"/> (w×h) at <c>centre + Rot(angle) * (target - centre)</c>
    /// into <paramref name="dst"/>; returns the mean of the in-bounds samples (out-of-bounds = 0).
    /// </summary>
    private static double RotateLuminance(float[] src, int w, int h, double angleRadians, float[] dst)
    {
        double cx = w * 0.5;
        double cy = h * 0.5;
        double ca = Math.Cos(angleRadians);
        double sa = Math.Sin(angleRadians);
        double sum = 0;
        int count = 0;
        for (int y = 0; y < h; y++)
        {
            double dy = y - cy;
            int row = y * w;
            for (int x = 0; x < w; x++)
            {
                double dx = x - cx;
                double sx = cx + ca * dx - sa * dy;
                double sy = cy + sa * dx + ca * dy;
                if (sx < 0 || sy < 0 || sx > w - 1 || sy > h - 1)
                {
                    dst[row + x] = 0;
                    continue;
                }
                int x0 = (int)sx;
                int y0 = (int)sy;
                int x1 = Math.Min(x0 + 1, w - 1);
                int y1 = Math.Min(y0 + 1, h - 1);
                double ax = sx - x0;
                double ay = sy - y0;
                float v = (float)((src[y0 * w + x0] * (1 - ax) + src[y0 * w + x1] * ax) * (1 - ay)
                    + (src[y1 * w + x0] * (1 - ax) + src[y1 * w + x1] * ax) * ay);
                dst[row + x] = v;
                sum += v;
                count++;
            }
        }
        return count > 0 ? sum / count : 0;
    }

    private static byte[] CompositeAligned(List<byte[]> frames, FrameTransform[] transforms, int width, int height)
    {
        int len = frames.Count;
        int pixels = width * height;
        float[] accB = new float[pixels];
        float[] accG = new float[pixels];
        float[] accR = new float[pixels];
        float[] weight = new float[pixels];
        double cx = width * 0.5;
        double cy = height * 0.5;
        for (int f = 0; f < len; f++)
        {
            byte[] px = frames[f];
            FrameTransform t = transforms[f];
            double ca = Math.Cos(t.Angle);
            double sa = Math.Sin(t.Angle);
            double dx = t.Dx;
            double dy = t.Dy;
            for (int y = 0; y < height; y++)
            {
                double gy = y + dy - cy;
                int outRow = y * width;
                for (int x = 0; x < width; x++)
                {
                    double gx = x + dx - cx;
                    double fx = cx + ca * gx - sa * gy;
                    double fy = cy + sa * gx + ca * gy;
                    int x0 = (int)Math.Floor(fx);
                    int y0 = (int)Math.Floor(fy);
                    if (x0 < 0 || y0 < 0 || x0 >= width - 1 || y0 >= height - 1)
                    {
                        continue;
                    }
                    double ax = fx - x0;
                    double ay = fy - y0;
                    double w00 = (1.0 - ax) * (1.0 - ay);
                    double w10 = ax * (1.0 - ay);
                    double w01 = (1.0 - ax) * ay;
                    double w11 = ax * ay;
                    int i00 = (y0 * width + x0) * 4;
                    int i10 = i00 + 4;
                    int i01 = ((y0 + 1) * width + x0) * 4;
                    int i11 = i01 + 4;
                    int o = outRow + x;
                    accB[o] += (float)(px[i00] * w00 + px[i10] * w10 + px[i01] * w01 + px[i11] * w11);
                    accG[o] += (float)(px[i00 + 1] * w00 + px[i10 + 1] * w10 + px[i01 + 1] * w01 + px[i11 + 1] * w11);
                    accR[o] += (float)(px[i00 + 2] * w00 + px[i10 + 2] * w10 + px[i01 + 2] * w01 + px[i11 + 2] * w11);
                    weight[o] += 1f;
                }
            }
        }
        byte[] reference = frames[len / 2];
        byte[] result = new byte[pixels * 4];
        for (int i = 0; i < pixels; i++)
        {
            float wgt = weight[i];
            if (wgt > 0.5f)
            {
                float inv = 1f / wgt;
                result[i * 4] = (byte)Math.Clamp((int)MathF.Round(accB[i] * inv), 0, 255);
                result[i * 4 + 1] = (byte)Math.Clamp((int)MathF.Round(accG[i] * inv), 0, 255);
                result[i * 4 + 2] = (byte)Math.Clamp((int)MathF.Round(accR[i] * inv), 0, 255);
            }
            else
            {
                result[i * 4] = reference[i * 4];
                result[i * 4 + 1] = reference[i * 4 + 1];
                result[i * 4 + 2] = reference[i * 4 + 2];
            }
            result[i * 4 + 3] = 255;
        }
        return result;
    }

    private static void Fft2D(float[] re, float[] im, int n, bool inverse)
    {
        float[] tr = new float[n];
        float[] ti = new float[n];
        for (int y = 0; y < n; y++)
        {
            int off = y * n;
            Array.Copy(re, off, tr, 0, n);
            Array.Copy(im, off, ti, 0, n);
            Fft(tr, ti, n, inverse);
            Array.Copy(tr, 0, re, off, n);
            Array.Copy(ti, 0, im, off, n);
        }
        for (int x = 0; x < n; x++)
        {
            for (int y = 0; y < n; y++)
            {
                tr[y] = re[y * n + x];
                ti[y] = im[y * n + x];
            }
            Fft(tr, ti, n, inverse);
            for (int y = 0; y < n; y++)
            {
                re[y * n + x] = tr[y];
                im[y * n + x] = ti[y];
            }
        }
    }

    private static void Fft(float[] re, float[] im, int n, bool inverse)
    {
        int j = 0;
        for (int i = 1; i < n; i++)
        {
            int bit = n >> 1;
            for (; (j & bit) != 0; bit >>= 1)
            {
                j ^= bit;
            }
            j ^= bit;
            if (i < j)
            {
                (re[i], re[j]) = (re[j], re[i]);
                (im[i], im[j]) = (im[j], im[i]);
            }
        }
        for (int len = 2; len <= n; len <<= 1)
        {
            double ang = 2 * Math.PI / len * (inverse ? 1 : -1);
            float wlr = (float)Math.Cos(ang);
            float wli = (float)Math.Sin(ang);
            int half = len >> 1;
            for (int i = 0; i < n; i += len)
            {
                float wr = 1;
                float wi = 0;
                for (int k = 0; k < half; k++)
                {
                    int a = i + k;
                    int b = a + half;
                    float xr = re[b] * wr - im[b] * wi;
                    float xi = re[b] * wi + im[b] * wr;
                    re[b] = re[a] - xr;
                    im[b] = im[a] - xi;
                    re[a] += xr;
                    im[a] += xi;
                    float nwr = wr * wlr - wi * wli;
                    wi = wr * wli + wi * wlr;
                    wr = nwr;
                }
            }
        }
        if (inverse)
        {
            float inv = 1f / n;
            for (int i = 0; i < n; i++)
            {
                re[i] *= inv;
                im[i] *= inv;
            }
        }
    }
}
