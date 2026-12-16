// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5: managed wrapper of the yaiv_edit_* exports (preview / export / save policy).
// Every call is thread-safe on the native side; run the renders off the UI thread.
using System.Runtime.InteropServices;
using Yaiv.App.Editing;

namespace Yaiv.App.Interop;

/// <summary>Export request chosen in the save dialog.</summary>
internal sealed record ExportRequest(ExportFormat Format, bool Hdr, int Quality, bool KeepExif, bool AllowOverwrite);

internal static unsafe class NativeEdit
{
    /// <summary>
    /// C structs of one EditState: params, annotations, the shared points array and
    /// unmanaged UTF-8 copies of the texts (freed by Dispose).
    /// </summary>
    private sealed class Marshalled : IDisposable
    {
        public NativeEditParams Params;
        public readonly NativeEditAnnotation[] Annotations;
        public readonly NativeEditPoint[] Points;
        private readonly List<nint> _strings = new();

        public Marshalled(EditState s, uint previewMaxEdge, bool skipAnnotations)
        {
            Params = new NativeEditParams
            {
                StructSize = (uint)sizeof(NativeEditParams),
                RotateQuarter = s.RotateQuarter & 3,
                FlipH = s.FlipH ? 1 : 0,
                FlipV = s.FlipV ? 1 : 0,
                StraightenDeg = s.StraightenDeg,
                CropX = s.Crop.X,
                CropY = s.Crop.Y,
                CropWidth = s.Crop.W,
                CropHeight = s.Crop.H,
                Brightness = s.Brightness,
                Contrast = s.Contrast,
                Saturation = s.Saturation,
                PreviewMaxEdge = previewMaxEdge,
                CropAspect = s.Aspect,
                SkipAnnotations = skipAnnotations ? 1 : 0,
            };
            Annotations = new NativeEditAnnotation[s.Annotations.Count];
            Points = new NativeEditPoint[s.Annotations.Sum(a => a.Points.Length)];
            int next = 0;
            for (int i = 0; i < Annotations.Length; ++i)
            {
                EditAnnotation a = s.Annotations[i];
                NativeEditAnnotation n = default;
                n.Type = a.Kind;
                n.Color[0] = a.Color.R;
                n.Color[1] = a.Color.G;
                n.Color[2] = a.Color.B;
                n.Color[3] = a.Color.A;
                n.Background[0] = a.BackgroundColor.R;
                n.Background[1] = a.BackgroundColor.G;
                n.Background[2] = a.BackgroundColor.B;
                n.Background[3] = a.BackgroundColor.A;
                n.Size = a.Kind == AnnotationKind.Text ? a.TextOutlineWidth : a.Size;
                n.Strength = a.Strength;
                n.FirstPoint = next;
                n.PointCount = a.Points.Length;
                n.Flags = (a.Filled ? AnnotationFlags.Filled : AnnotationFlags.None) |
                          (a.StrokeRegion ? AnnotationFlags.StrokeRegion : AnnotationFlags.None) |
                          (a.TextOutline ? AnnotationFlags.TextOutline : AnnotationFlags.None) |
                          (a.TextBackground ? AnnotationFlags.TextBackground : AnnotationFlags.None);
                n.FontSize = a.FontSize;
                if (a.Kind == AnnotationKind.Text)
                {
                    n.OutlineColor[0] = a.OutlineColor.R;
                    n.OutlineColor[1] = a.OutlineColor.G;
                    n.OutlineColor[2] = a.OutlineColor.B;
                    n.OutlineColor[3] = a.OutlineColor.A;
                }
                if (a.Kind == AnnotationKind.Text && a.Text.Length > 0)
                {
                    nint text = Marshal.StringToCoTaskMemUTF8(a.Text);
                    _strings.Add(text);
                    n.Utf8Text = (byte*)text;
                }
                foreach (NormPoint p in a.Points)
                {
                    Points[next++] = new NativeEditPoint { X = p.X, Y = p.Y };
                }
                Annotations[i] = n;
            }
        }

        public void Dispose()
        {
            foreach (nint s in _strings)
            {
                Marshal.FreeCoTaskMem(s);
            }
            _strings.Clear();
        }
    }

    /// <summary>
    /// Renders a preview of <paramref name="state"/> (long edge bounded by <paramref name="maxEdge"/>,
    /// 0 = full size). HDR sources come back as RGBA16F scRGB with the HDR flag.
    /// </summary>
    public static int RenderPreview(NativeImage source, EditState state, uint maxEdge, bool skipAnnotations,
                                    DecodeCancellation? cancellation, out NativeImage? image)
    {
        image = null;
        using var data = new Marshalled(state, maxEdge, skipAnnotations);
        int status;
        nint raw;
        fixed (NativeEditAnnotation* annotations = data.Annotations)
        fixed (NativeEditPoint* points = data.Points)
        {
            status = NativeMethods.EditRenderPreview(source.RawHandle, in data.Params, annotations,
                                                     data.Annotations.Length, points, data.Points.Length,
                                                     cancellation is null ? null : cancellation.FlagPointer, out raw);
        }
        GC.KeepAlive(source);
        if (status != NativeStatus.Ok || raw == nint.Zero)
        {
            return status == NativeStatus.Ok ? NativeStatus.Failed : status;
        }
        return NativeImage.Adopt(raw, out image);
    }

    /// <summary>Full-resolution render + encode + atomic write. Blocking: call it off the UI thread.</summary>
    public static int Export(NativeImage source, string? sourcePath, string destPath, EditState state,
                             ExportRequest request, DecodeCancellation? cancellation)
    {
        using var data = new Marshalled(state, 0, skipAnnotations: false);
        var options = new NativeExportOptions
        {
            StructSize = (uint)sizeof(NativeExportOptions),
            Format = request.Format,
            Hdr = request.Hdr ? 1 : 0,
            Quality = Math.Clamp(request.Quality, 1, 100),
            KeepExif = request.KeepExif ? 1 : 0,
            GainmapDownscale = 0,
            AllowOverwrite = request.AllowOverwrite ? 1 : 0,
        };
        int status;
        fixed (NativeEditAnnotation* annotations = data.Annotations)
        fixed (NativeEditPoint* points = data.Points)
        {
            status = NativeMethods.EditExportFile(source.RawHandle, sourcePath, destPath, in data.Params, annotations,
                                                  data.Annotations.Length, points, data.Points.Length, in options,
                                                  cancellation is null ? null : cancellation.FlagPointer);
        }
        GC.KeepAlive(source);
        return status;
    }

    /// <summary>Resizes in linear float and writes atomically. Blocking: call off the UI thread.</summary>
    public static int ExportResized(NativeImage source, string? sourcePath, string destPath, uint targetWidth,
                                    uint targetHeight, ExportRequest request, DecodeCancellation? cancellation)
    {
        var options = new NativeExportOptions
        {
            StructSize = (uint)sizeof(NativeExportOptions),
            Format = request.Format,
            Hdr = request.Hdr ? 1 : 0,
            Quality = Math.Clamp(request.Quality, 1, 100),
            KeepExif = request.KeepExif ? 1 : 0,
            GainmapDownscale = 0,
            AllowOverwrite = request.AllowOverwrite ? 1 : 0,
        };
        int status = NativeMethods.EditExportResizedFile(source.RawHandle, sourcePath, destPath, targetWidth,
                                                         targetHeight, in options,
                                                         cancellation is null ? null : cancellation.FlagPointer);
        GC.KeepAlive(source);
        return status;
    }

    /// <summary>Largest crop of the preset without transparent corners (canvas space).</summary>
    public static NormRect InscribedCrop(uint width, uint height, int rotateQuarter, float straightenDeg, CropAspect aspect)
    {
        return NativeMethods.EditInscribedCrop(width, height, rotateQuarter, straightenDeg, aspect, out NativeRectF r) ==
               NativeStatus.Ok
            ? new NormRect(r.X, r.Y, r.Width, r.Height)
            : NormRect.Full;
    }

    public static string? PickSavePath(nint owner, string? initialDirectory, string stem, ExportFormat format)
    {
        string extension = Extension(format).TrimStart('.');
        string filter = format == ExportFormat.Jxl ? "JPEG XL" : format.ToString().ToUpperInvariant();
        // One call: querying the size again would show another dialog.
        byte[] buffer = new byte[4 * 32768];
        try
        {
            fixed (byte* p = buffer)
            {
                int status = NativeMethods.PickSavePath(owner, initialDirectory, stem, extension, filter,
                                                        p, buffer.Length, out _);
                return status == NativeStatus.Ok ? Marshal.PtrToStringUTF8((nint)p) : null;
            }
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
            return null;
        }
    }

    public static bool IsOverwritable(string path) => NativeMethods.EditCanOverwriteFile(path) != 0;

    public static bool IsFormatSupported(ExportFormat format, bool hdr) => NativeMethods.ExportFormatSupported(format, hdr ? 1 : 0) != 0;

    /// <summary>Measures exact DirectWrite text pixel bounds relative to the top-left anchor.</summary>
    public static bool TryMeasureText(string text, float fontPx, bool includeBackground, float outlineWidthFraction,
                                      out float left, out float top, out float width, out float height)
    {
        left = top = width = height = 0f;
        if (string.IsNullOrEmpty(text) || !(fontPx >= 1f))
        {
            return false;
        }
        try
        {
            if (NativeMethods.EditMeasureText(text, fontPx, includeBackground ? 1 : 0, outlineWidthFraction,
                                              out NativeRectF r) == NativeStatus.Ok &&
                r.Width > 0f && r.Height > 0f)
            {
                left = r.X;
                top = r.Y;
                width = r.Width;
                height = r.Height;
                return true;
            }
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
        }
        return false;
    }

    /// <summary>Releases the native preview proxy (editor closed).</summary>
    public static void Trim()
    {
        try
        {
            NativeMethods.EditTrim();
        }
        catch (Exception ex) when (ex is DllNotFoundException or EntryPointNotFoundException)
        {
        }
    }

    /// <summary>File extension (with dot) written for a format.</summary>
    public static string Extension(ExportFormat format) => format switch
    {
        ExportFormat.Jpeg => ".jpg",
        ExportFormat.Png => ".png",
        ExportFormat.Webp => ".webp",
        ExportFormat.Tiff => ".tiff",
        ExportFormat.Bmp => ".bmp",
        ExportFormat.Jxl => ".jxl",
        ExportFormat.Avif => ".avif",
        _ => ".jpg",
    };

    /// <summary>Format that keeps the file type when the original is overwritten; null for export-only files.</summary>
    public static ExportFormat? OverwriteFormat(string path)
    {
        string ext = Path.GetExtension(path).ToLowerInvariant();
        return ext switch
        {
            ".jpg" or ".jpeg" or ".jpe" or ".jfif" or ".jif" or ".jfi" => ExportFormat.Jpeg,
            ".png" => ExportFormat.Png,
            ".webp" => ExportFormat.Webp,
            ".tif" or ".tiff" => ExportFormat.Tiff,
            ".bmp" or ".dib" => ExportFormat.Bmp,
            _ => null,
        };
    }
}
