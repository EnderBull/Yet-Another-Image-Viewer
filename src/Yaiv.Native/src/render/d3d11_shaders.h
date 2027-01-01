// SPDX-License-Identifier: GPL-3.0-or-later
// HLSL source of the image renderer, compiled at build time with D3DCompile
// (d3dcompiler_47.dll ships with Windows 10 / 11), shader model 4.0 so that
// feature level 10_0 hardware and WARP both run it.
//
// The pixel shader is a line-by-line transcription of the CPU reference in
// Yaiv.Core (render_model.cpp ShadePixel, color_transfer.cpp ShoulderCurve /
// ToneMap / DisplayMap), which is covered by the Debian unit tests. Keep both
// in sync. The cbuffer mirrors yaiv::core::RenderConstants.
#pragma once

namespace yaiv::native::render {

inline constexpr char kImageShaderHlsl[] = R"hlsl(
cbuffer RenderConstants : register(b0)
{
    float4 View;           // scale, offsetX, offsetY, anyLayer
    float4 Image;          // width, height, 1/width, 1/height
    float4 LayerRect[2];   // x, y, 1/width, 1/height (image space)
    float4 LayerParams[2]; // enabled, nearest, encoding (0 sRGB8, 1 linear half), 0
    float4 Tone;           // outputMode, contentScale, whiteScale, toneMapOperator
    float4 Peaks;          // contentPeakRel, displayPeakRel, bgWhiteScale, darkTheme
    float4 BgColorA;       // linear RGB, use legacy SDR display LUT
    float4 BgColorB;
    float4 BgParams;       // checkerSize, originX, originY, checkerboard
    float4 Target;         // width, height, 1/width, 1/height
    float4 FrostedCircles[4];     // cx, cy, radius, opacity (swap chain pixels)
    float4 FrostedHover;          // hover brighten (0..1) for each circle
    float4 FrostedPanelsRect[3];  // cx, cy, halfW, halfH (swap chain pixels)
    float4 FrostedPanelsParam[3]; // cornerRadius, opacity, 0, 0
    float4 FrostedStyle;          // buttonOpacity, buttonBlur, panelOpacity, panelBlur
    float4 FrostedBrightness;     // buttonBrightness, panelBrightness, premulAlpha, sdrEncode
    float4 AstroGrid;             // cell width, cell height, gap, progress
    float4 AstroColumns;          // three moving left edges, tile scale
    float4 AstroRows;             // three moving top edges, backdrop opacity
    float4 ImageClip;             // left, top, right, bottom in source pixels
};

cbuffer BlurConstants : register(b1)
{
    float4 BlurTexel; // srcInvW, srcInvH, dstInvW, dstInvH
};

Texture2D<float4> Layer0 : register(t0);
Texture2D<float4> Layer1 : register(t1);
Texture2D<float4> BlurLow : register(t2);  // Kawase source during blur passes; 1/2-res soft scene in PSMain
Texture2D<float4> BlurMid : register(t3);  // 1/4-res Dual Kawase mid blur (~14px)
Texture2D<float4> BlurHigh : register(t4); // 1/4-res Dual Kawase deep blur (~38px, silky frosted glass)
Texture3D<float4> DisplayLut : register(t5);
SamplerState LinearClamp : register(s0);
SamplerState PointClamp : register(s1);
SamplerState BilinearClamp : register(s2);

struct VSOut
{
    float4 pos : SV_Position;
};

// Full-screen triangle, no vertex buffer.
VSOut VSMain(uint id : SV_VertexID)
{
    VSOut o;
    float2 t = float2((float)((id << 1) & 2), (float)(id & 2));
    o.pos = float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float3 SrgbToLinear(float3 c)
{
    float3 a = abs(c);
    float3 lo = a / 12.92;
    float3 hi = pow((a + 0.055) / 1.055, 2.4);
    float3 l = lerp(lo, hi, step(0.04045001, a));
    float3 s = 1.0 - 2.0 * (float3)(c < 0.0);
    return s * l;
}

float3 EncodeSrgb(float3 c)
{
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(c, 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

float3 EncodeSdrOutput(float3 linearRgb, bool useDisplayProfile)
{
    [branch] if (useDisplayProfile)
    {
        // Match the signed sRGB sampling grid in MakeDisplayLut. Offset
        // by half a texel so texture filtering interpolates between samples.
        uint edge, height, depth;
        DisplayLut.GetDimensions(edge, height, depth);
        float3 encoded = sign(linearRgb) * EncodeSrgb(abs(linearRgb));
        float3 grid = saturate((encoded + 0.75) * 0.5);
        return DisplayLut.SampleLevel(BilinearClamp, (grid * (edge - 1) + 0.5) / edge, 0).rgb;
    }
    return EncodeSrgb(saturate(linearRgb));
}

float Shoulder(float x, float white)
{
    const float knee = 0.75;
    if (!(x > knee))
        return max(x, 0.0);
    if (white <= 1.0)
        return min(x, 1.0);
    float r = 1.0 - knee;
    float t = (x - knee) / r;
    float wt = (white - knee) / r;
    float curve = t * (1.0 + t / (wt * wt)) / (1.0 + t);
    return min(knee + r * curve, 1.0);
}

float3 ToneMapJodie(float3 c, float white)
{
    c = max(c, 0.0);
    float w = max(white, 1.0);
    float lum = dot(c, float3(0.2126, 0.7152, 0.0722));
    float lumOut = Shoulder(lum, w);
    float s = lum > 0.0 ? lumOut / lum : 0.0;
    float3 byLum = c * s;
    float3 per = float3(Shoulder(c.r, w), Shoulder(c.g, w), Shoulder(c.b, w));
    return saturate(byLum + (per - byLum) * per);
}

float3 ToneMapAces(float3 c)
{
    float3 x = max(c, 0.0) * 0.6;
    return saturate((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14));
}

float3 DisplayMap(float3 c, float contentPeak, float displayPeak)
{
    c = max(c, 0.0);
    if (!(displayPeak > 0.0) || contentPeak <= displayPeak)
        return c;
    float m = max(c.r, max(c.g, c.b));
    if (m <= 0.0)
        return c;
    float x = m / displayPeak;
    float mapped = Shoulder(x, contentPeak / displayPeak);
    return c * (mapped / x);
}

float3 CanvasClearColor(float bgScale)
{
    float srgb = Peaks.w > 0.5 ? (28.0 / 255.0) : (243.0 / 255.0);
    return SrgbToLinear(float3(srgb, srgb, srgb)) * bgScale;
}

// Mirrors GridCoordinate in render_model.cpp. Coordinates stay at pixel centres.
float2 GridImagePosition(float2 p)
{
    float2 cell = AstroGrid.xy;
    float gap = AstroGrid.z;
    float2 pitch = cell + gap;
    float2 position = p - floor((Target.xy - (3.0 * cell + 2.0 * gap)) * 0.5);
    float2 index = floor(position / pitch);
    float2 extent = min(cell, Image.xy);
    float2 inner = position - index * pitch - floor((cell - extent) * 0.5);
    if (any(index < 0.0) || any(index > 2.0) || any(inner < 0.0) || any(inner >= extent))
        return float2(-1.0, -1.0);
    return floor((Image.xy - extent) * index * 0.5) + inner;
}

// A single texture sample paints each output pixel. Interpolated edges locate
// the tile, while the source region remains fixed throughout the transition.
float MovingGridCoordinate(float pixel, float cell, float source, float scale, float3 edges)
{
    float extent = min(cell, source);
    float width = extent * scale;
    bool first = 2.0 * pixel < edges.x + edges.y + width;
    bool second = 2.0 * pixel < edges.y + edges.z + width;
    float index = first ? 0.0 : second ? 1.0 : 2.0;
    float edge = first ? edges.x : second ? edges.y : edges.z;
    float inner = (pixel - edge) / scale;
    return inner >= 0.0 && inner < extent ? floor((source - extent) * index * 0.5) + inner : -1.0;
}

float3 SampleSceneImpl(float2 p, float mipBoost, bool allowNearest, bool useAniso, out bool insideImage)
{
    float bgScale = Peaks.z > 0.0 ? Peaks.z : Tone.z;
    if (View.w == 0.0 || !(View.x > 0.0))
    {
        insideImage = false;
        return CanvasClearColor(bgScale);
    }
    float scale = View.x;
    float opacity = 1.0;
    float2 ip = (p - View.yz) / scale;
    if (AstroGrid.w >= 1.0)
    {
        ip = GridImagePosition(p);
        scale = 1.0;
    }
    else if (AstroGrid.w > 0.0)
    {
        float tileScale = AstroColumns.w;
        float2 moving = float2(MovingGridCoordinate(p.x, AstroGrid.x, Image.x, tileScale, AstroColumns.xyz),
                               MovingGridCoordinate(p.y, AstroGrid.y, Image.y, tileScale, AstroRows.xyz));
        if (all(moving >= 0.0))
        {
            ip = moving;
            scale = tileScale;
        }
        else
        {
            opacity = AstroRows.w;
        }
    }
    if (opacity <= 0.0 || any(ip < ImageClip.xy) || any(ip >= ImageClip.zw))
    {
        insideImage = false;
        return CanvasClearColor(bgScale);
    }
    insideImage = true;

    float2 uv0 = (ip - LayerRect[0].xy) * LayerRect[0].zw;
    float2 uv1 = (ip - LayerRect[1].xy) * LayerRect[1].zw;
    bool in1 = LayerParams[1].x != 0.0 && uv1.x >= 0.0 && uv1.y >= 0.0 && uv1.x < 1.0 && uv1.y < 1.0;
    bool in0 = LayerParams[0].x != 0.0 && uv0.x >= 0.0 && uv0.y >= 0.0 && uv0.x < 1.0 && uv0.y < 1.0;

    float invScale = mipBoost / scale;
    float4 s = float4(0.0, 0.0, 0.0, 0.0);
    float encoding = 1.0;
    [branch] if (in1)
    {
        float2 dx = float2(LayerRect[1].z * invScale, 0.0);
        float2 dy = float2(0.0, LayerRect[1].w * invScale);
        if (allowNearest && LayerParams[1].y != 0.0)
            s = Layer1.SampleGrad(PointClamp, uv1, dx, dy);
        else if (useAniso)
            s = Layer1.SampleGrad(LinearClamp, uv1, dx, dy);
        else
            s = Layer1.SampleGrad(BilinearClamp, uv1, dx, dy);
        encoding = LayerParams[1].z;
    }
    else if (in0)
    {
        float2 dx = float2(LayerRect[0].z * invScale, 0.0);
        float2 dy = float2(0.0, LayerRect[0].w * invScale);
        if (allowNearest && LayerParams[0].y != 0.0)
            s = Layer0.SampleGrad(PointClamp, uv0, dx, dy);
        else if (useAniso)
            s = Layer0.SampleGrad(LinearClamp, uv0, dx, dy);
        else
            s = Layer0.SampleGrad(BilinearClamp, uv0, dx, dy);
        encoding = LayerParams[0].z;
    }

    float a = saturate(s.a);
    float3 rgb = s.rgb;
    if (encoding == 0.0)
        rgb = a > 0.0 ? SrgbToLinear(rgb / a) * a : float3(0.0, 0.0, 0.0);
    rgb *= Tone.y;

    float3 outc = float3(0.0, 0.0, 0.0);
    if (a > 0.0)
    {
        float3 c = rgb / a;
        int mode = (int)(Tone.x + 0.5);
        if (mode == 1)
            c = DisplayMap(c, Peaks.x, Peaks.y);
        else if (mode == 2)
            c = Tone.w > 0.5 ? ToneMapAces(c) : ToneMapJodie(c, Peaks.x);
        outc = c * Tone.z * a;
    }

    float3 bg = BgColorA.rgb;
    if (BgParams.w != 0.0)
    {
        float2 cell = floor((p - BgParams.yz) / BgParams.x);
        float parity = frac((cell.x + cell.y) * 0.5);
        bg = parity < 0.25 ? BgColorA.rgb : BgColorB.rgb;
    }
    float3 color = outc + bg * bgScale * (1.0 - a);
    return opacity < 1.0 ? lerp(CanvasClearColor(bgScale), color, opacity) : color;
}

float3 SampleScene(float2 p, float mipBoost, bool allowNearest, out bool insideImage)
{
    return SampleSceneImpl(p, mipBoost, allowNearest, true, insideImage);
}

float SdRoundedBox(float2 p, float2 halfSize, float radius)
{
    float2 q = abs(p) - halfSize + radius;
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - radius;
}

float3 SoftCapHdrFrost(float3 col, float bgScale)
{
    float lum = dot(col, float3(0.2126, 0.7152, 0.0722));
    float softCap = 1.45 * bgScale;
    if (lum > softCap && lum > 0.0)
    {
        float excess = (lum - softCap) / max(bgScale, 0.001);
        float compressed = softCap + bgScale * (excess / (1.0 + excess));
        col *= compressed / lum;
    }
    return col;
}

// Pass 0 of the frosted-glass pyramid: render 1/2-res pre-filtered scene with HDR soft-cap.
float4 PSSceneHalf(VSOut input) : SV_Target
{
    float2 uv = input.pos.xy * BlurTexel.zw;
    float2 p = uv * Target.xy;
    bool dummy = false;
    float3 c0 = SampleSceneImpl(p + float2(-0.5, -0.5), 1.8, false, false, dummy);
    float3 c1 = SampleSceneImpl(p + float2( 0.5, -0.5), 1.8, false, false, dummy);
    float3 c2 = SampleSceneImpl(p + float2(-0.5,  0.5), 1.8, false, false, dummy);
    float3 c3 = SampleSceneImpl(p + float2( 0.5,  0.5), 1.8, false, false, dummy);
    float3 avg = (c0 + c1 + c2 + c3) * 0.25;
    float bgScale = Peaks.z > 0.0 ? Peaks.z : Tone.z;
    return float4(SoftCapHdrFrost(avg, bgScale), 1.0);
}

// Dual Kawase 5-tap isotropic downsample tent filter.
float4 PSBlurDown(VSOut input) : SV_Target
{
    float2 uv = input.pos.xy * BlurTexel.zw;
    float2 hp = BlurTexel.xy * 0.5;
    float3 sum = BlurLow.SampleLevel(BilinearClamp, uv, 0).rgb * 4.0;
    sum += BlurLow.SampleLevel(BilinearClamp, uv - hp, 0).rgb;
    sum += BlurLow.SampleLevel(BilinearClamp, uv + hp, 0).rgb;
    sum += BlurLow.SampleLevel(BilinearClamp, uv + float2(hp.x, -hp.y), 0).rgb;
    sum += BlurLow.SampleLevel(BilinearClamp, uv + float2(-hp.x, hp.y), 0).rgb;
    return float4(sum * 0.125, 1.0);
}

// Dual Kawase 8-tap isotropic upsample tent filter (silky, zero blockiness/ghosting).
float4 PSBlurUp(VSOut input) : SV_Target
{
    float2 uv = input.pos.xy * BlurTexel.zw;
    float2 hp = BlurTexel.xy * 0.5;
    float3 sum = float3(0.0, 0.0, 0.0);
    sum += BlurLow.SampleLevel(BilinearClamp, uv + float2(-hp.x * 2.0, 0.0), 0).rgb;
    sum += BlurLow.SampleLevel(BilinearClamp, uv + float2(-hp.x,  hp.y), 0).rgb * 2.0;
    sum += BlurLow.SampleLevel(BilinearClamp, uv + float2( 0.0,  hp.y * 2.0), 0).rgb;
    sum += BlurLow.SampleLevel(BilinearClamp, uv + float2( hp.x,  hp.y), 0).rgb * 2.0;
    sum += BlurLow.SampleLevel(BilinearClamp, uv + float2( hp.x * 2.0, 0.0), 0).rgb;
    sum += BlurLow.SampleLevel(BilinearClamp, uv + float2( hp.x, -hp.y), 0).rgb * 2.0;
    sum += BlurLow.SampleLevel(BilinearClamp, uv + float2( 0.0, -hp.y * 2.0), 0).rgb;
    sum += BlurLow.SampleLevel(BilinearClamp, uv + float2(-hp.x, -hp.y), 0).rgb * 2.0;
    return float4(sum / 12.0, 1.0);
}

// Continuous O(1) backdrop lookup across 0%..200% blur strength using the Dual Kawase pyramid.
float3 SampleFrostedBackdrop(float2 p, float3 baseCol, float strength, float bgScale)
{
    if (strength <= 0.005)
        return SoftCapHdrFrost(baseCol, bgScale);

    float2 uv = p * Target.zw;
    if (strength <= 0.25)
    {
        float3 low = BlurLow.SampleLevel(BilinearClamp, uv, 0).rgb;
        return lerp(SoftCapHdrFrost(baseCol, bgScale), low, saturate(strength / 0.25));
    }
    if (strength <= 0.60)
    {
        float3 low = BlurLow.SampleLevel(BilinearClamp, uv, 0).rgb;
        float3 mid = BlurMid.SampleLevel(BilinearClamp, uv, 0).rgb;
        return lerp(low, mid, saturate((strength - 0.25) / 0.35));
    }
    if (strength <= 1.00)
    {
        float3 mid = BlurMid.SampleLevel(BilinearClamp, uv, 0).rgb;
        float3 high = BlurHigh.SampleLevel(BilinearClamp, uv, 0).rgb;
        return lerp(mid, high, saturate((strength - 0.60) / 0.40));
    }
    // 100%..200%: ultra-creamy widen on already band-limited BlurHigh (zero block artifacts).
    float extra = saturate(strength - 1.0);
    float2 stepUv = Target.zw * (extra * 16.0);
    float3 acc = BlurHigh.SampleLevel(BilinearClamp, uv, 0).rgb * 0.28;
    acc += BlurHigh.SampleLevel(BilinearClamp, uv + float2( stepUv.x,  stepUv.y), 0).rgb * 0.18;
    acc += BlurHigh.SampleLevel(BilinearClamp, uv + float2(-stepUv.x,  stepUv.y), 0).rgb * 0.18;
    acc += BlurHigh.SampleLevel(BilinearClamp, uv + float2( stepUv.x, -stepUv.y), 0).rgb * 0.18;
    acc += BlurHigh.SampleLevel(BilinearClamp, uv + float2(-stepUv.x, -stepUv.y), 0).rgb * 0.18;
    return acc;
}

// Subtle acrylic micro-grain prevents 8-bit banding on smooth dark glass gradients.
float FrostedGrain(float2 p)
{
    float n = frac(sin(dot(p, float2(12.9898, 78.233))) * 43758.5453);
    return (n - 0.5) * 0.0045;
}

// Applies tint opacity and perceptual brightness (0..2, 1.0 = theme default) to frosted glass.
float3 ApplyFrostedSurface(float3 blurred, float3 baseTintSrgb, float opacity, float brightness, float bgScale)
{
    float b = clamp(brightness, 0.0, 2.0);
    float3 tintSrgb = baseTintSrgb;
    float3 glassBg = blurred;
    if (b < 1.0)
    {
        tintSrgb = baseTintSrgb * b;
        float bgDim = lerp(0.18, 1.0, b * b);
        glassBg = blurred * bgDim;
    }
    else if (b > 1.0)
    {
        float lift = b - 1.0;
        tintSrgb = lerp(baseTintSrgb, float3(0.97, 0.98, 0.995), lift * 0.88);
        glassBg = lerp(blurred, max(blurred, float3(bgScale, bgScale, bgScale)), lift * 0.30);
    }
    float3 tint = SrgbToLinear(tintSrgb) * bgScale;
    return lerp(glassBg, tint, opacity);
}

)hlsl";

inline constexpr char kImageShaderMainHlsl[] = R"hlsl(
float4 PSMain(VSOut input) : SV_Target
{
    float2 p = input.pos.xy; // pixel centre in swap chain pixels

    // 1. Check floating frosted-glass rounded-rect panels (Dock + Left/Right drawers).
    float panelMask = 0.0;
    float panelEdge = 0.0;
    [unroll] for (int j = 0; j < 3; ++j)
    {
        float4 pr = FrostedPanelsRect[j];
        float4 pp = FrostedPanelsParam[j];
        if (pr.z > 0.5 && pr.w > 0.5 && pp.y > 0.002)
        {
            float d = SdRoundedBox(p - pr.xy, pr.zw, pp.x);
            float m = saturate(0.5 - d) * pp.y;
            if (m > panelMask)
            {
                panelMask = m;
                panelEdge = saturate(1.0 - abs(d + 0.5)) * pp.y;
            }
        }
    }

    // 2. Check the 4 floating frosted-glass circular buttons.
    float btnMask = 0.0;
    float btnHover = 0.0;
    float hoverArr[4] = { FrostedHover.x, FrostedHover.y, FrostedHover.z, FrostedHover.w };
    [unroll] for (int k = 0; k < 4; ++k)
    {
        float4 fc = FrostedCircles[k];
        if (fc.z > 0.5 && fc.w > 0.002)
        {
            float d = length(p - fc.xy);
            float m = saturate((fc.z - d) + 0.5) * fc.w;
            if (m > btnMask)
            {
                btnMask = m;
                btnHover = hoverArr[k];
            }
        }
    }

    bool insideImage = false;
    float3 baseCol = SampleScene(p, 1.0, true, insideImage);
    bool encodeSdr = FrostedBrightness.w > 0.5;

    // Fast path: untouched crisp image or transparent/matte discard.
    [branch] if (panelMask <= 0.001 && btnMask <= 0.001)
    {
        if (!insideImage)
            discard;
        if (encodeSdr)
            baseCol = EncodeSdrOutput(baseCol, BgColorA.w > 0.5);
        return float4(baseCol, 1.0);
    }

    float bgScale = Peaks.z > 0.0 ? Peaks.z : Tone.z;
    float3 col = baseCol;

    // Layer A: floating buttons (shared buttonOpacity, buttonBlur & buttonBrightness)
    [branch] if (btnMask > 0.001 && panelMask < 0.999)
    {
        float3 blurred = SampleFrostedBackdrop(p, baseCol, FrostedStyle.y, bgScale);
        float3 frosted = ApplyFrostedSurface(blurred, float3(0.094, 0.102, 0.125), FrostedStyle.x,
                                             FrostedBrightness.x, bgScale);
        frosted += SrgbToLinear(float3(0.16, 0.16, 0.16)) * bgScale * (0.28 * btnHover);
        col = lerp(col, frosted, btnMask);
    }

    // Layer B: Dock & Left/Right panels (shared panelOpacity, panelBlur & panelBrightness)
    [branch] if (panelMask > 0.001)
    {
        float3 blurred = SampleFrostedBackdrop(p, col, FrostedStyle.w, bgScale);
        float3 baseTintSrgb = Peaks.w > 0.5 ? float3(0.094, 0.102, 0.125) : float3(0.957, 0.961, 0.973);
        float3 frosted = ApplyFrostedSurface(blurred, baseTintSrgb, FrostedStyle.z,
                                             FrostedBrightness.y, bgScale);
        frosted = max(frosted + FrostedGrain(p) * bgScale, 0.0);
        // Crisp 1 px hairline rim matching Win11 frosted acrylic surfaces.
        float3 rim = Peaks.w > 0.5 ? SrgbToLinear(float3(0.32, 0.34, 0.38)) * bgScale
                                   : SrgbToLinear(float3(0.75, 0.77, 0.80)) * bgScale;
        frosted = lerp(frosted, rim, 0.22 * panelEdge);
        col = lerp(col, frosted, panelMask);
    }

    bool premulAlpha = FrostedBrightness.z > 0.5;
    if (encodeSdr)
        col = EncodeSdrOutput(col, insideImage && BgColorA.w > 0.5);
    if (premulAlpha && !insideImage)
    {
        float outAlpha = saturate(max(panelMask, btnMask));
        return float4(col * outAlpha, outAlpha);
    }
    return float4(col, 1.0);
}
)hlsl";

}  // namespace yaiv::native::render
