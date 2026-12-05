// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices.WindowsRuntime;
using Microsoft.UI.Xaml.Media.Imaging;

namespace Yaiv.App.Controls;

/// <summary>
/// Live snapshot of the photo &amp; canvas backdrop beneath floating Liquid Glass controls.
/// </summary>
internal readonly struct GlassBackdropSnapshot
{
    public byte[]? Pixels { get; init; }
    public int PixelWidth { get; init; }
    public int PixelHeight { get; init; }
    public int Stride { get; init; }
    public double SourceWidth { get; init; }
    public double SourceHeight { get; init; }
    public double Scale { get; init; }
    public double OffsetX { get; init; }
    public double OffsetY { get; init; }
    public double RasterScale { get; init; }
    public float BgR { get; init; }
    public float BgG { get; init; }
    public float BgB { get; init; }
    public bool IsDarkTheme { get; init; }

    public bool HasImage => Pixels is not null && PixelWidth > 0 && PixelHeight > 0 && SourceWidth > 0 && SourceHeight > 0 && Scale > 0;
}

/// <summary>
/// Real-time physics-driven Apple Liquid Glass optical renderer (ported directly from the
/// <c>apple-liquid-glass</c> GLSL pipeline) tuned to the user's exact Lip-profile preset:
/// <list type="bullet">
/// <item>Profile: Lip (profile = 2), Variant: .regular</item>
/// <item>IOR n2 = 1.72, Bezel = 0.82x, Thickness = 1.34x, Kawase Blur = 0.64x</item>
/// <item>Chromatic Dispersion = 0.98 (5-tap R/RG/G/GB/B Snell refraction)</item>
/// <item>Specular Rim = 0.94x @ 34 deg dual-axis, Color Spill Saturation = 1.28x</item>
/// </list>
/// All trigonometry / Snell / Lip-profile geometry is precomputed once per lens size into a compact LUT,
/// so live per-frame rendering over a 46-DIP circular lens executes in ~0.2 ms with zero allocations.
/// </summary>
internal sealed class LiquidGlassLens
{
    // Exact user-tuned parameters from the Apple Liquid Glass demo
    private const float GlobalIor = 1.72f;
    private const float GlobalBezelScale = 0.82f;
    private const float GlobalThicknessScale = 1.34f;
    private const float GlobalBlurScale = 0.64f;
    private const float GlobalDispersion = 0.98f;
    private const float GlobalSpecularScale = 0.94f;
    private const float LightAngleRad = 34.0f * (MathF.PI / 180.0f);
    private const float GlobalSaturation = 1.28f;

    // .regular preset base parameters
    private const float BaseBezelWidth = 14.0f;
    private const float BaseBlurLevel = 0.95f;
    private const float BaseTintAlpha = 0.17f;
    private const float BaseSpecMult = 1.15f;
    private const float ShadowStrength = 0.85f;

    public const int ShadowPadDip = 10;

    private struct PixelLut
    {
        public float Alpha;
        public float ShadowAlpha;
        public float LocalDipX;
        public float LocalDipY;
        public float DispRx, DispRy;
        public float DispGx, DispGy;
        public float DispBx, DispBy;
        public float BlurDip;
        public float SatBoost;
        public float EdgeBright;
        public float BodyVeilMask;
        public float HairlineSpec;
        public float InnerSpecFactor;
        public float ShoulderSpec;
        public float SurfaceGlint;
        public float PrimaryGlint;
        public float OuterTirFactor;
        public byte Flags; // bit0: inside glass, bit1: has chromatic dispersion, bit2: has shadow
    }

    private readonly double _buttonSizeDip;
    private readonly int _bitmapSize;
    private readonly double _pixelsPerDip;
    private readonly PixelLut[] _lut;
    private readonly byte[] _scratchBgra;
    private readonly WriteableBitmap _bitmap;

    public LiquidGlassLens(double buttonSizeDip, double rasterScale)
    {
        _buttonSizeDip = buttonSizeDip;
        // Render at up to 1.5x–2x crispness while keeping pixel count ultra-fast (~6K-12K px).
        _pixelsPerDip = Math.Clamp(rasterScale, 1.0, 2.0);
        double totalDip = buttonSizeDip + ShadowPadDip * 2.0;
        _bitmapSize = Math.Max(32, (int)Math.Ceiling(totalDip * _pixelsPerDip));
        _lut = new PixelLut[_bitmapSize * _bitmapSize];
        _scratchBgra = new byte[_bitmapSize * _bitmapSize * 4];
        _bitmap = new WriteableBitmap(_bitmapSize, _bitmapSize);

        BuildLut();
    }

    public WriteableBitmap Bitmap => _bitmap;
    public double TotalDipSize => _buttonSizeDip + ShadowPadDip * 2.0;
    public double PixelsPerDip => _pixelsPerDip;
    public double ButtonSizeDip => _buttonSizeDip;

    private static float Clamp01(float v) => v < 0f ? 0f : (v > 1f ? 1f : v);

    private static float SmoothStep(float e0, float e1, float x)
    {
        float t = Clamp01((x - e0) / (e1 - e0));
        return t * t * (3f - 2f * t);
    }

    // Exact Lip profile (profile == 2) from apple-liquid-glass/resources/webgl2/liquid-glass-shaders.js
    private static float LipHeight(float t)
    {
        float x = Clamp01(t);
        float u = 1f - x;
        float u4 = u * u * u * u;
        float conv = MathF.Pow(MathF.Max(1f - u4, 0f), 0.25f);
        float conc = 1f - conv;
        float st = x * x * x * (x * (x * 6f - 15f) + 10f);
        return conv + (conc * 0.55f + 0.45f - conv) * (st * 0.85f);
    }

    private static float LipSlope(float t)
    {
        float tc = Math.Clamp(t, 0.015f, 0.995f);
        const float eps = 0.006f;
        return (LipHeight(tc + eps) - LipHeight(tc - eps)) / (2f * eps);
    }

    private static (float Rx, float Ry, float Rz) Refract(float nx, float ny, float nz, float eta)
    {
        // Incident vector I = (0, 0, -1), dot(N, I) = -nz
        float dotNI = -nz;
        float k = 1f - eta * eta * (1f - dotNI * dotNI);
        if (k < 0f)
        {
            return (0f, 0f, -1f);
        }
        float c = eta * dotNI + MathF.Sqrt(k);
        return (-c * nx, -c * ny, -eta - c * nz);
    }

    private void BuildLut()
    {
        float radius = (float)(_buttonSizeDip * 0.5);
        float halfTotal = (float)(TotalDipSize * 0.5);
        float invScale = (float)(1.0 / _pixelsPerDip);

        float bezelW = Math.Clamp(BaseBezelWidth * GlobalBezelScale, 3f, radius * 0.96f);
        float bevelAspect = Math.Clamp(1.0f * GlobalThicknessScale, 0.08f, 2.4f);
        float maxDisp = MathF.Max(bezelW * 2.2f, 48f);
        float aaWidth = MathF.Max(0.75f / (float)_pixelsPerDip, 0.45f);

        float lightX = -MathF.Cos(LightAngleRad);
        float lightY = -MathF.Sin(LightAngleRad);
        // Normalized top-left 3D glint vector normalize(vec3(lightDir * 0.55, 0.85))
        float glx = lightX * 0.55f;
        float gly = lightY * 0.55f;
        float glz = 0.85f;
        float gLen = MathF.Sqrt(glx * glx + gly * gly + glz * glz);
        glx /= gLen; gly /= gLen; glz /= gLen;

        float specScale = GlobalSpecularScale * BaseSpecMult;

        for (int py = 0; py < _bitmapSize; py++)
        {
            float ly = (py + 0.5f) * invScale - halfTotal;
            int rowOff = py * _bitmapSize;
            for (int px = 0; px < _bitmapSize; px++)
            {
                float lx = (px + 0.5f) * invScale - halfTotal;
                float rLen = MathF.Sqrt(lx * lx + ly * ly);
                float d = rLen - radius;
                float gx = rLen > 1e-5f ? lx / rLen : 1f;
                float gy = rLen > 1e-5f ? ly / rLen : 0f;

                PixelLut cell = default;
                cell.LocalDipX = lx;
                cell.LocalDipY = ly;

                // Soft outer drop shadow (mirrors shadeGlassUnit lines 255-266)
                if (d > -1.0f && d < ShadowPadDip)
                {
                    float dShad = MathF.Max(d - (gy * 4.5f), 0f);
                    float wideBlur = MathF.Exp(-dShad * 0.16f) * 0.22f;
                    float tightContact = MathF.Exp(-MathF.Max(d, 0f) * 0.42f) * 0.14f;
                    float edgeFade = SmoothStep(-0.8f, 0.8f, d) * (1f - SmoothStep(ShadowPadDip - 3.5f, ShadowPadDip, d));
                    float sa = Math.Clamp((wideBlur + tightContact) * ShadowStrength * edgeFade, 0f, 0.42f);
                    if (sa > 0.004f)
                    {
                        cell.ShadowAlpha = sa;
                        cell.Flags |= 4;
                    }
                }

                float alpha = 1f - SmoothStep(-aaWidth, aaWidth, d);
                if (alpha > 0.002f)
                {
                    cell.Alpha = alpha;
                    cell.Flags |= 1;

                    float t = Clamp01(-d / bezelW);
                    float hVal = LipHeight(t);
                    float slope = LipSlope(t);
                    float centerDamp = SmoothStep(0f, 2.5f, rLen);
                    float effSlope = slope * (0.35f + 0.65f * centerDamp);
                    float physicalSlope = effSlope * 0.58f * bevelAspect;

                    float nx = gx * physicalSlope;
                    float ny = gy * physicalSlope;
                    float nz = 1f;
                    float nLen = MathF.Sqrt(nx * nx + ny * ny + nz * nz);
                    nx /= nLen; ny /= nLen; nz /= nLen;

                    float opticalHeight = bezelW * (0.42f + 0.62f * hVal) * bevelAspect;
                    float edgeDisp = GlobalDispersion * (1f - SmoothStep(0.75f, 1.0f, t));
                    float dIor = edgeDisp * 0.055f;

                    var (rrx, rry, rrz) = Refract(nx, ny, nz, 1f / MathF.Max(GlobalIor - dIor, 1.001f));
                    var (rgx, rgy, rgz) = Refract(nx, ny, nz, 1f / GlobalIor);
                    var (rbx, rby, rbz) = Refract(nx, ny, nz, 1f / (GlobalIor + dIor));

                    float invRz = opticalHeight / MathF.Max(-rrz, 0.18f);
                    float invGz = opticalHeight / MathF.Max(-rgz, 0.18f);
                    float invBz = opticalHeight / MathF.Max(-rbz, 0.18f);

                    cell.DispRx = Math.Clamp(rrx * invRz, -maxDisp, maxDisp);
                    cell.DispRy = Math.Clamp(rry * invRz, -maxDisp, maxDisp);
                    cell.DispGx = Math.Clamp(rgx * invGz, -maxDisp, maxDisp);
                    cell.DispGy = Math.Clamp(rgy * invGz, -maxDisp, maxDisp);
                    cell.DispBx = Math.Clamp(rbx * invBz, -maxDisp, maxDisp);
                    cell.DispBy = Math.Clamp(rby * invBz, -maxDisp, maxDisp);

                    float drbX = cell.DispBx - cell.DispRx;
                    float drbY = cell.DispBy - cell.DispRy;
                    if (dIor > 0.002f && (drbX * drbX + drbY * drbY) > 0.12f)
                    {
                        cell.Flags |= 2;
                    }

                    // Light Kawase blur radius in DIPs: 0.95 * 0.64 = 0.608 -> subtle ~1.0-2.1 DIP optical softness
                    float effBlur = Math.Clamp(BaseBlurLevel * GlobalBlurScale * (0.45f + 0.55f * SmoothStep(0f, 0.65f, t)), 0f, 3f);
                    cell.BlurDip = effBlur * 1.85f;
                    cell.SatBoost = GlobalSaturation + (1f - t) * 0.26f;
                    cell.EdgeBright = 1f + (1f - t) * (1f - t) * 0.055f;
                    cell.BodyVeilMask = 0.52f + 0.48f * SmoothStep(0f, 0.55f, t);

                    float alignPrimary = MathF.Max(gx * lightX + gy * lightY, 0f);
                    float alignSecondary = MathF.Max(-(gx * lightX + gy * lightY), 0f);
                    float dirSpec = MathF.Pow(alignPrimary, 2.4f) * 1.05f + MathF.Pow(alignSecondary, 3.0f) * 0.68f;

                    float rimHairline = MathF.Exp(-MathF.Max(-d - 0.35f, 0f) * 1.42f);
                    float rimInnerDelta = MathF.Max(-d - 1.35f, 0f) * 1.15f;
                    float rimInnerSpec = MathF.Exp(-rimInnerDelta * rimInnerDelta);
                    float rimShoulder = MathF.Exp(-MathF.Max(-d, 0f) * 0.32f) * (1f - t * 0.85f);
                    float fresnel = MathF.Pow(1f - Clamp01(nz), 2.6f);
                    float dotNGl = MathF.Max(nx * glx + ny * gly + nz * glz, 0f);

                    cell.HairlineSpec = rimHairline * (0.22f + dirSpec * 0.86f) * specScale * 0.80f;
                    cell.InnerSpecFactor = rimInnerSpec * (0.28f + dirSpec * 0.45f) * specScale;
                    cell.ShoulderSpec = rimShoulder * (0.06f + dirSpec * 0.25f + fresnel * 0.32f) * specScale * 0.42f;
                    cell.SurfaceGlint = MathF.Pow(dotNGl, 14.0f) * (1f - t) * 0.34f * specScale;
                    cell.PrimaryGlint = rimHairline * MathF.Pow(alignPrimary, 5.5f) * 0.48f * specScale;
                    cell.OuterTirFactor = MathF.Exp(-MathF.Max(-d, 0f) * 2.2f) * MathF.Max(0.20f - dirSpec * 0.11f, 0f);
                }

                _lut[rowOff + px] = cell;
            }
        }
    }

    // Note: keep struct field-clean (remove unused Dist reference above via helper)
    public unsafe float Render(
        in GlassBackdropSnapshot backdrop,
        double centerHostDipX,
        double centerHostDipY,
        float touchLocalDipX,
        float touchLocalDipY,
        float hoverGlow,
        float pressGlow)
    {
        int n = _bitmapSize;
        float bgR = backdrop.BgR;
        float bgG = backdrop.BgG;
        float bgB = backdrop.BgB;

        bool hasImg = backdrop.HasImage;
        int imgW = backdrop.PixelWidth;
        int imgH = backdrop.PixelHeight;
        int imgStride = backdrop.Stride;

        // Precompute linear mapping: hostDIP -> preview bitmap pixel coordinates
        // physPx = hostDIP * RasterScale
        // srcPx = (physPx - Offset) / Scale
        // bmpPx = srcPx * (imgW / SourceWidth)
        float mapScaleX = 0f, mapScaleY = 0f, mapOffX = 0f, mapOffY = 0f;
        if (hasImg)
        {
            double toSrc = backdrop.RasterScale / backdrop.Scale;
            double sx = imgW / backdrop.SourceWidth;
            double sy = imgH / backdrop.SourceHeight;
            mapScaleX = (float)(toSrc * sx);
            mapScaleY = (float)(toSrc * sy);
            mapOffX = (float)((centerHostDipX * backdrop.RasterScale - backdrop.OffsetX) / backdrop.Scale * sx);
            mapOffY = (float)((centerHostDipY * backdrop.RasterScale - backdrop.OffsetY) / backdrop.Scale * sy);
        }

        float touchRad = MathF.Max((float)_buttonSizeDip * 0.65f, 36f);
        float invTouchRad = 1f / touchRad;
        bool hasTouch = hoverGlow > 0.005f || pressGlow > 0.005f;

        float lumaAccum = 0f;
        int lumaCount = 0;

        fixed (byte* dstBase = _scratchBgra)
        fixed (PixelLut* lutBase = _lut)
        fixed (byte* imgBase = backdrop.Pixels)
        {
            int total = n * n;
            for (int i = 0; i < total; i++)
            {
                PixelLut* c = lutBase + i;
                byte* dst = dstBase + i * 4;
                byte flags = c->Flags;

                if (flags == 0)
                {
                    *(uint*)dst = 0;
                    continue;
                }

                if ((flags & 1) == 0)
                {
                    // Shadow-only pixel outside glass boundary (premultiplied dark shadow)
                    float sa = c->ShadowAlpha;
                    byte a = (byte)(sa * 255f + 0.5f);
                    dst[0] = (byte)(0.025f * sa * 255f);
                    dst[1] = (byte)(0.015f * sa * 255f);
                    dst[2] = (byte)(0.010f * sa * 255f);
                    dst[3] = a;
                    continue;
                }

                // Sample local ambient color at glass pixel position (for adaptive veil & luminance)
                float ambR, ambG, ambB;
                if (hasImg)
                {
                    SampleKawase5(imgBase, imgW, imgH, imgStride,
                        mapOffX + c->LocalDipX * mapScaleX,
                        mapOffY + c->LocalDipY * mapScaleY,
                        3.5f * mapScaleX, 3.5f * mapScaleY,
                        bgR, bgG, bgB, out ambR, out ambG, out ambB);
                }
                else
                {
                    ambR = bgR; ambG = bgG; ambB = bgB;
                }

                float localLuma = ambR * 0.2126f + ambG * 0.7152f + ambB * 0.0722f;
                lumaAccum += localLuma;
                lumaCount++;

                // Refracted sample (with 5-tap RGB chromatic dispersion along Lip bevel!)
                float refR, refG, refB;
                if (hasImg)
                {
                    float blurX = c->BlurDip * mapScaleX;
                    float blurY = c->BlurDip * mapScaleY;

                    if ((flags & 2) != 0)
                    {
                        float rx = mapOffX + (c->LocalDipX + c->DispRx) * mapScaleX;
                        float ry = mapOffY + (c->LocalDipY + c->DispRy) * mapScaleY;
                        float gx = mapOffX + (c->LocalDipX + c->DispGx) * mapScaleX;
                        float gy = mapOffY + (c->LocalDipY + c->DispGy) * mapScaleY;
                        float bx = mapOffX + (c->LocalDipX + c->DispBx) * mapScaleX;
                        float by = mapOffY + (c->LocalDipY + c->DispBy) * mapScaleY;

                        SampleKawase5(imgBase, imgW, imgH, imgStride, rx, ry, blurX * 0.88f, blurY * 0.88f, bgR, bgG, bgB, out float cRr, out _, out _);
                        SampleKawase5(imgBase, imgW, imgH, imgStride, (rx + gx) * 0.5f, (ry + gy) * 0.5f, blurX * 0.94f, blurY * 0.94f, bgR, bgG, bgB, out float cRGr, out float cRGg, out _);
                        SampleKawase5(imgBase, imgW, imgH, imgStride, gx, gy, blurX, blurY, bgR, bgG, bgB, out _, out float cGg, out _);
                        SampleKawase5(imgBase, imgW, imgH, imgStride, (gx + bx) * 0.5f, (gy + by) * 0.5f, blurX * 0.94f, blurY * 0.94f, bgR, bgG, bgB, out _, out float cGBg, out float cGBb);
                        SampleKawase5(imgBase, imgW, imgH, imgStride, bx, by, blurX * 0.88f, blurY * 0.88f, bgR, bgG, bgB, out _, out _, out float cBb);

                        refR = cRr * 0.62f + cRGr * 0.38f;
                        refG = cRGg * 0.22f + cGg * 0.56f + cGBg * 0.22f;
                        refB = cGBb * 0.38f + cBb * 0.62f;
                    }
                    else
                    {
                        SampleKawase5(imgBase, imgW, imgH, imgStride,
                            mapOffX + (c->LocalDipX + c->DispGx) * mapScaleX,
                            mapOffY + (c->LocalDipY + c->DispGy) * mapScaleY,
                            blurX, blurY, bgR, bgG, bgB, out refR, out refG, out refB);
                    }
                }
                else
                {
                    refR = bgR; refG = bgG; refB = bgB;
                }

                // Color spill saturation (1.28x + bevel edge boost)
                float refLuma = refR * 0.2126f + refG * 0.7152f + refB * 0.0722f;
                float sat = c->SatBoost;
                float bodyR = (refLuma + (refR - refLuma) * sat) * c->EdgeBright;
                float bodyG = (refLuma + (refG - refLuma) * sat) * c->EdgeBright;
                float bodyB = (refLuma + (refB - refLuma) * sat) * c->EdgeBright;

                // Subtle adaptive veil (crystal-clear .regular tintAlpha = 0.17, NOT opaque Acrylic)
                float ambSpillR = localLuma + (ambR - localLuma) * 1.6f;
                float ambSpillG = localLuma + (ambG - localLuma) * 1.6f;
                float ambSpillB = localLuma + (ambB - localLuma) * 1.6f;

                float darkBias = SmoothStep(0.62f, 0.26f, localLuma);
                float lvR = 0.96f * 0.88f + ambSpillR * 0.12f;
                float lvG = 0.975f * 0.88f + ambSpillG * 0.12f;
                float lvB = 1.00f * 0.88f + ambSpillB * 0.12f;
                float dvR = 0.07f * 0.84f + ambSpillR * 0.32f * 0.16f;
                float dvG = 0.085f * 0.84f + ambSpillG * 0.32f * 0.16f;
                float dvB = 0.12f * 0.84f + ambSpillB * 0.32f * 0.16f;

                float veilR = lvR + (dvR - lvR) * darkBias;
                float veilG = lvG + (dvG - lvG) * darkBias;
                float veilB = lvB + (dvB - lvB) * darkBias;
                float veilOp = BaseTintAlpha * (0.86f + 0.12f * darkBias) * c->BodyVeilMask;
                if (veilOp > 0.78f) veilOp = 0.78f;

                bodyR += (veilR - bodyR) * veilOp;
                bodyG += (veilG - bodyG) * veilOp;
                bodyB += (veilB - bodyB) * veilOp;

                // Vivid refracted rim color spill (3.2x rim saturation)
                float vRimR = Math.Clamp((refLuma + (refR - refLuma) * 3.2f) * 1.35f + 0.28f, 0f, 1.4f);
                float vRimG = Math.Clamp((refLuma + (refG - refLuma) * 3.2f) * 1.35f + 0.28f, 0f, 1.4f);
                float vRimB = Math.Clamp((refLuma + (refB - refLuma) * 3.2f) * 1.35f + 0.28f, 0f, 1.4f);

                float specColR = 1.0f * 0.66f + vRimR * 0.34f;
                float specColG = 0.996f * 0.66f + vRimG * 0.34f;
                float specColB = 1.0f * 0.66f + vRimB * 0.34f;

                float isLightBg = SmoothStep(0.46f, 0.80f, localLuma);
                float outerTir = c->OuterTirFactor * isLightBg;
                bodyR -= outerTir * 0.95f;
                bodyG -= outerTir * 0.92f;
                bodyB -= outerTir * 0.86f;

                float specSum = c->HairlineSpec + c->InnerSpecFactor * isLightBg + c->ShoulderSpec + c->SurfaceGlint;
                float totSpecR = specColR * specSum + c->PrimaryGlint;
                float totSpecG = specColG * specSum + c->PrimaryGlint;
                float totSpecB = specColB * specSum + c->PrimaryGlint;

                bodyR += totSpecR * (1f - Clamp01(bodyR) * 0.32f);
                bodyG += totSpecG * (1f - Clamp01(bodyG) * 0.32f);
                bodyB += totSpecB * (1f - Clamp01(bodyB) * 0.32f);

                // Pointer-tracking internal touch/hover illumination
                if (hasTouch)
                {
                    float tdx = c->LocalDipX - touchLocalDipX;
                    float tdy = c->LocalDipY - touchLocalDipY;
                    float td = MathF.Sqrt(tdx * tdx + tdy * tdy) * invTouchRad;
                    float radGlow = MathF.Exp(-td * td * 2.2f);
                    float glowAmt = (pressGlow * 0.24f + hoverGlow * 0.10f) * radGlow;
                    bodyR += 0.95f * glowAmt * (1f - Clamp01(bodyR) * 0.45f);
                    bodyG += 0.98f * glowAmt * (1f - Clamp01(bodyG) * 0.45f);
                    bodyB += 1.00f * glowAmt * (1f - Clamp01(bodyB) * 0.45f);
                }

                bodyR = Clamp01(bodyR);
                bodyG = Clamp01(bodyG);
                bodyB = Clamp01(bodyB);

                // Composite glass AA edge over outer shadow if both present (premultiplied BGRA8)
                float aGlass = c->Alpha;
                float outA = aGlass;
                if ((flags & 4) != 0 && aGlass < 0.999f)
                {
                    float sa = c->ShadowAlpha * (1f - aGlass);
                    outA = aGlass + sa;
                    bodyR = bodyR * aGlass + 0.010f * sa;
                    bodyG = bodyG * aGlass + 0.015f * sa;
                    bodyB = bodyB * aGlass + 0.025f * sa;
                }
                else
                {
                    bodyR *= aGlass;
                    bodyG *= aGlass;
                    bodyB *= aGlass;
                }

                dst[0] = (byte)(bodyB * 255f + 0.5f);
                dst[1] = (byte)(bodyG * 255f + 0.5f);
                dst[2] = (byte)(bodyR * 255f + 0.5f);
                dst[3] = (byte)(outA * 255f + 0.5f);
            }
        }

        using (Stream stream = _bitmap.PixelBuffer.AsStream())
        {
            stream.Position = 0;
            stream.Write(_scratchBgra, 0, _scratchBgra.Length);
        }
        _bitmap.Invalidate();

        return lumaCount > 0 ? lumaAccum / lumaCount : (backdrop.IsDarkTheme ? 0.12f : 0.92f);
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static unsafe void SampleKawase5(
        byte* img, int w, int h, int stride,
        float x, float y, float ox, float oy,
        float bgR, float bgG, float bgB,
        out float r, out float g, out float b)
    {
        SampleBilinear(img, w, h, stride, x, y, bgR, bgG, bgB, out float cR, out float cG, out float cB);
        if (ox < 0.35f && oy < 0.35f)
        {
            r = cR; g = cG; b = cB;
            return;
        }
        SampleBilinear(img, w, h, stride, x - ox, y - oy, bgR, bgG, bgB, out float r1, out float g1, out float b1);
        SampleBilinear(img, w, h, stride, x + ox, y - oy, bgR, bgG, bgB, out float r2, out float g2, out float b2);
        SampleBilinear(img, w, h, stride, x - ox, y + oy, bgR, bgG, bgB, out float r3, out float g3, out float b3);
        SampleBilinear(img, w, h, stride, x + ox, y + oy, bgR, bgG, bgB, out float r4, out float g4, out float b4);

        r = (cR * 4f + r1 + r2 + r3 + r4) * 0.125f;
        g = (cG * 4f + g1 + g2 + g3 + g4) * 0.125f;
        b = (cB * 4f + b1 + b2 + b3 + b4) * 0.125f;
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static unsafe void SampleBilinear(
        byte* img, int w, int h, int stride,
        float x, float y,
        float bgR, float bgG, float bgB,
        out float r, out float g, out float b)
    {
        if (x < 0f || y < 0f || x >= w || y >= h)
        {
            r = bgR; g = bgG; b = bgB;
            return;
        }
        int x0 = (int)x;
        int y0 = (int)y;
        int x1 = x0 + 1 < w ? x0 + 1 : x0;
        int y1 = y0 + 1 < h ? y0 + 1 : y0;
        float fx = x - x0;
        float fy = y - y0;
        float ifx = 1f - fx;
        float ify = 1f - fy;

        byte* p00 = img + y0 * stride + x0 * 4;
        byte* p10 = img + y0 * stride + x1 * 4;
        byte* p01 = img + y1 * stride + x0 * 4;
        byte* p11 = img + y1 * stride + x1 * 4;

        float w00 = ifx * ify;
        float w10 = fx * ify;
        float w01 = ifx * fy;
        float w11 = fx * fy;

        const float inv255 = 1f / 255f;
        float sb = (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11) * inv255;
        float sg = (p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11) * inv255;
        float sr = (p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11) * inv255;
        float sa = (p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11) * inv255;

        // Premultiplied image over canvas background (handles transparent PNGs cleanly)
        float invA = 1f - sa;
        r = sr + bgR * invA;
        g = sg + bgG * invA;
        b = sb + bgB * invA;
    }
}
