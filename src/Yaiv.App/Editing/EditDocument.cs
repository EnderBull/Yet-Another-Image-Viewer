// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decisions Q13 / Q14): immutable edit state of the secondary editor,
// its undo / redo history and the visible geometry operations. Mirrors
// Yaiv.Core edit_model.h / edit_history.h exactly (same coordinate spaces):
//   canvas = decoded picture -> clockwise quarter turns -> mirror left/right ->
//   mirror top/bottom -> straighten (same size). The crop rectangle and every
//   annotation point are normalised canvas coordinates; annotation sizes are
//   fractions of the long edge of the oriented picture.
using System.Collections.Immutable;
using Yaiv.App.Interop;

namespace Yaiv.App.Editing;

internal readonly record struct NormPoint(float X, float Y);

internal readonly record struct NormRect(float X, float Y, float W, float H)
{
    public static NormRect Full => new(0f, 0f, 1f, 1f);

    public bool IsFull => X == 0f && Y == 0f && W == 1f && H == 1f;
}

/// <summary>8-bit sRGB colour, straight alpha.</summary>
internal readonly record struct Rgba8(byte R, byte G, byte B, byte A)
{
    public Windows.UI.Color ToColor() => Windows.UI.Color.FromArgb(A, R, G, B);
}

internal sealed record EditAnnotation
{
    public AnnotationKind Kind { get; init; }
    public ImmutableArray<NormPoint> Points { get; init; } = ImmutableArray<NormPoint>.Empty;
    public Rgba8 Color { get; init; } = new(255, 59, 48, 255);
    public float Size { get; init; } = 0.006f;
    public float Strength { get; init; } = 0.02f;
    public bool Filled { get; init; }
    public bool StrokeRegion { get; init; }
    public string Text { get; init; } = string.Empty;
    public float FontSize { get; init; } = 0.04f;
    public bool TextOutline { get; init; }
    public float TextOutlineWidth { get; init; } = 0.06f;
    public Rgba8 OutlineColor { get; init; } = new(0, 0, 0, 230);
    public bool TextBackground { get; init; }
    public Rgba8 BackgroundColor { get; init; } = new(0, 0, 0, 160);

    public bool Equals(EditAnnotation? other) =>
        other is not null && Kind == other.Kind && Points.AsSpan().SequenceEqual(other.Points.AsSpan()) &&
        Color == other.Color && Size == other.Size && Strength == other.Strength && Filled == other.Filled &&
        StrokeRegion == other.StrokeRegion && Text == other.Text && FontSize == other.FontSize &&
        TextOutline == other.TextOutline && TextOutlineWidth == other.TextOutlineWidth &&
        OutlineColor == other.OutlineColor && TextBackground == other.TextBackground &&
        BackgroundColor == other.BackgroundColor;

    public override int GetHashCode() => HashCode.Combine(Kind, Points.Length, Color, Size, Text, OutlineColor, BackgroundColor);

    public EditAnnotation MapPoints(Func<NormPoint, NormPoint> map)
    {
        ImmutableArray<NormPoint>.Builder b = ImmutableArray.CreateBuilder<NormPoint>(Points.Length);
        foreach (NormPoint p in Points)
        {
            b.Add(map(p));
        }
        return this with { Points = b.MoveToImmutable() };
    }
}

internal sealed record EditState
{
    public int RotateQuarter { get; init; }
    public bool FlipH { get; init; }
    public bool FlipV { get; init; }
    public float StraightenDeg { get; init; }
    public NormRect Crop { get; init; } = NormRect.Full;
    public CropAspect Aspect { get; init; } = CropAspect.Free;
    public bool AspectPortrait { get; init; }
    public float Brightness { get; init; }
    public float Contrast { get; init; }
    public float Saturation { get; init; }
    public ImmutableList<EditAnnotation> Annotations { get; init; } = ImmutableList<EditAnnotation>.Empty;

    public static EditState Identity { get; } = new();

    public bool HasGeometry => (RotateQuarter & 3) != 0 || FlipH || FlipV || StraightenDeg != 0f || !Crop.IsFull;

    public bool HasColor => Brightness != 0f || Contrast != 0f || Saturation != 0f;

    public bool Equals(EditState? other) =>
        other is not null && RotateQuarter == other.RotateQuarter && FlipH == other.FlipH && FlipV == other.FlipV &&
        StraightenDeg == other.StraightenDeg && Crop == other.Crop && Aspect == other.Aspect &&
        AspectPortrait == other.AspectPortrait && Brightness == other.Brightness &&
        Contrast == other.Contrast && Saturation == other.Saturation &&
        Annotations.SequenceEqual(other.Annotations);

    public override int GetHashCode() =>
        HashCode.Combine(RotateQuarter, FlipH, FlipV, StraightenDeg, Crop, AspectPortrait, Brightness, Annotations.Count);
}

/// <summary>Visible geometry operations (same algebra as Yaiv.Core edit_model.cpp).</summary>
internal static class EditGeometry
{
    public const float MaxStraightenDeg = 45f;

    public static (uint Width, uint Height) OrientedSize(uint width, uint height, int rotateQuarter) =>
        (rotateQuarter & 1) != 0 ? (height, width) : (width, height);

    private static EditState Remap(EditState s, Func<NormPoint, NormPoint> point, Func<NormRect, NormRect> rect) =>
        s with
        {
            Crop = rect(s.Crop),
            Annotations = s.Annotations.Select(a => a.MapPoints(point)).ToImmutableList(),
        };

    /// <summary>Quarter turn of the whole result: +1 clockwise, -1 anticlockwise.</summary>
    public static EditState RotateQuarterTurn(EditState s, int direction)
    {
        if (direction == 0)
        {
            return s;
        }
        bool cw = direction > 0;
        // R o FV o FH o Rq == FH' o FV' o R o Rq with the mirror flags exchanged.
        EditState turned = s with
        {
            FlipH = s.FlipV,
            FlipV = s.FlipH,
            RotateQuarter = (((s.RotateQuarter + (cw ? 1 : 3)) % 4) + 4) % 4,
            AspectPortrait = s.Aspect is CropAspect.R4x3 or CropAspect.R3x2 or CropAspect.R16x9 ? !s.AspectPortrait : s.AspectPortrait,
        };
        return cw
            ? Remap(turned, p => new NormPoint(1f - p.Y, p.X), r => new NormRect(1f - (r.Y + r.H), r.X, r.H, r.W))
            : Remap(turned, p => new NormPoint(p.Y, 1f - p.X), r => new NormRect(r.Y, 1f - (r.X + r.W), r.H, r.W));
    }

    public static EditState FlipHorizontal(EditState s) =>
        Remap(s with { FlipH = !s.FlipH, StraightenDeg = -s.StraightenDeg },
              p => new NormPoint(1f - p.X, p.Y), r => new NormRect(1f - (r.X + r.W), r.Y, r.W, r.H));

    public static EditState FlipVertical(EditState s) =>
        Remap(s with { FlipV = !s.FlipV, StraightenDeg = -s.StraightenDeg },
              p => new NormPoint(p.X, 1f - p.Y), r => new NormRect(r.X, 1f - (r.Y + r.H), r.W, r.H));

    /// <summary>Undoes turns / mirrors (annotations follow), straighten and crop.</summary>
    public static EditState ResetGeometry(EditState s)
    {
        if (s.FlipH)
        {
            s = FlipHorizontal(s);
        }
        if (s.FlipV)
        {
            s = FlipVertical(s);
        }
        for (int i = 0; i < 4 && (s.RotateQuarter & 3) != 0; ++i)
        {
            s = RotateQuarterTurn(s, -1);
        }
        return s with { RotateQuarter = 0, StraightenDeg = 0f, Crop = NormRect.Full, Aspect = CropAspect.Free, AspectPortrait = false };
    }

    public static EditState ResetColor(EditState s) => s with { Brightness = 0f, Contrast = 0f, Saturation = 0f };

    /// <summary>Pixel aspect (w / h) of a preset on an oriented picture; 0 = free.</summary>
    public static double AspectRatio(CropAspect aspect, uint orientedWidth, uint orientedHeight, bool portrait = false)
    {
        double r = aspect switch
        {
            CropAspect.Original => orientedHeight > 0 ? (double)orientedWidth / orientedHeight : 1.0,
            CropAspect.Square => 1.0,
            CropAspect.R4x3 => 4.0 / 3.0,
            CropAspect.R3x2 => 3.0 / 2.0,
            CropAspect.R16x9 => 16.0 / 9.0,
            _ => 0.0,
        };
        if ((aspect is CropAspect.R4x3 or CropAspect.R3x2 or CropAspect.R16x9) && portrait)
        {
            r = 1.0 / r;
        }
        return r;
    }

    /// <summary>
    /// Largest centred crop rectangle (canvas space) with the given pixel aspect ratio (w / h)
    /// that leaves zero transparent corners after straightening by <paramref name="straightenDeg"/>.
    /// </summary>
    public static NormRect InscribedCropForRatio(uint orientedWidth, uint orientedHeight, float straightenDeg, double targetAspect)
    {
        double W = Math.Max(1.0, orientedWidth);
        double H = Math.Max(1.0, orientedHeight);
        double r = targetAspect > 0.0 ? targetAspect : W / H;
        double rad = Math.Abs(straightenDeg) * Math.PI / 180.0;
        double c = Math.Cos(rad);
        double s = Math.Sin(rad);
        double h = Math.Min(W / (r * c + s), H / (r * s + c));
        double w = h * r;
        float nw = (float)Math.Clamp(w / W, 1.0 / 4096.0, 1.0);
        float nh = (float)Math.Clamp(h / H, 1.0 / 4096.0, 1.0);
        return new NormRect((1f - nw) * 0.5f, (1f - nh) * 0.5f, nw, nh);
    }
}

/// <summary>Linear undo / redo list of immutable snapshots (at most 100 undo steps).</summary>
internal sealed class EditHistory
{
    public const int DefaultLimit = 100;

    private readonly List<EditState> _states = new();
    private readonly int _limit;
    private int _index;
    private EditState _saved;

    public EditHistory(EditState initial, int limit = DefaultLimit)
    {
        _limit = Math.Max(1, limit);
        _saved = initial;
        _states.Add(initial);
    }

    public EditState Current => _states[_index];

    public bool CanUndo => _index > 0;

    public bool CanRedo => _index + 1 < _states.Count;

    public bool IsDirty => !Current.Equals(_saved);

    public void Reset(EditState initial)
    {
        _states.Clear();
        _states.Add(initial);
        _index = 0;
        _saved = initial;
    }

    /// <summary>Records a new state after the current one (drops the redo branch); false when unchanged.</summary>
    public bool Push(EditState state)
    {
        if (state.Equals(Current))
        {
            return false;
        }
        _states.RemoveRange(_index + 1, _states.Count - _index - 1);
        _states.Add(state);
        _index++;
        while (_index > _limit)
        {
            _states.RemoveAt(0);
            _index--;
        }
        return true;
    }

    public bool Undo()
    {
        if (!CanUndo)
        {
            return false;
        }
        _index--;
        return true;
    }

    public bool Redo()
    {
        if (!CanRedo)
        {
            return false;
        }
        _index++;
        return true;
    }

    public void MarkSaved() => _saved = Current;
}
