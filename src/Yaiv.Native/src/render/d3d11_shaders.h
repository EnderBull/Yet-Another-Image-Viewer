// SPDX-License-Identifier: GPL-3.0-or-later
// HLSL source of the image renderer, compiled at start-up with D3DCompile
// (d3dcompiler_47.dll ships with Windows 10 / 11), shader model 4.0 so that
// feature level 10_0 hardware and WARP both run it.
//
// The pixel shader is a line-by-line transcription of the CPU reference in
// Yaiv.Core (render_model.cpp ShadePixel, color_transfer.cpp ShoulderCurve /
// ToneMap / DisplayMap), which is covered by the Debian unit tests. Keep both
// in sync. The cbuffer mirrors yaiv::core::RenderConstants (12 float4 rows).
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
    float4 BgColorA;       // linear RGB, 1
    float4 BgColorB;
    float4 BgParams;       // checkerSize, originX, originY, checkerboard
    float4 Target;         // width, height, 1/width, 1/height
    float4 FrostedCircles[4];     // cx, cy, radius, opacity (swap chain pixels)
    float4 FrostedHover;          // hover brighten (0..1) for each circle
    float4 FrostedPanelsRect[3];  // cx, cy, halfW, halfH (swap chain pixels)
    float4 FrostedPanelsParam[3]; // cornerRadius, opacity, 0, 0
    float4 FrostedStyle;          // buttonOpacity, buttonBlur, panelOpacity, panelBlur
};

Texture2D<float4> Layer0 : register(t0);
Texture2D<float4> Layer1 : register(t1);
SamplerState LinearClamp : register(s0);
SamplerState PointClamp : register(s1);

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

float3 SampleScene(float2 p, float mipBoost, bool allowNearest, out bool insideImage)
{
    float bgScale = Peaks.z > 0.0 ? Peaks.z : Tone.z;
    if (View.w == 0.0 || !(View.x > 0.0))
    {
        insideImage = false;
        return CanvasClearColor(bgScale);
    }
    float2 ip = (p - View.yz) / View.x;
    if (ip.x < 0.0 || ip.y < 0.0 || ip.x >= Image.x || ip.y >= Image.y)
    {
        insideImage = false;
        return CanvasClearColor(bgScale);
    }
    insideImage = true;

    float2 uv0 = (ip - LayerRect[0].xy) * LayerRect[0].zw;
    float2 uv1 = (ip - LayerRect[1].xy) * LayerRect[1].zw;
    bool in1 = LayerParams[1].x != 0.0 && uv1.x >= 0.0 && uv1.y >= 0.0 && uv1.x < 1.0 && uv1.y < 1.0;
    bool in0 = LayerParams[0].x != 0.0 && uv0.x >= 0.0 && uv0.y >= 0.0 && uv0.x < 1.0 && uv0.y < 1.0;

    float invScale = mipBoost / View.x;
    float4 s = float4(0.0, 0.0, 0.0, 0.0);
    float encoding = 1.0;
    [branch] if (in1)
    {
        float2 dx = float2(LayerRect[1].z * invScale, 0.0);
        float2 dy = float2(0.0, LayerRect[1].w * invScale);
        s = (allowNearest && LayerParams[1].y != 0.0) ? Layer1.SampleGrad(PointClamp, uv1, dx, dy)
                                                      : Layer1.SampleGrad(LinearClamp, uv1, dx, dy);
        encoding = LayerParams[1].z;
    }
    else if (in0)
    {
        float2 dx = float2(LayerRect[0].z * invScale, 0.0);
        float2 dy = float2(0.0, LayerRect[0].w * invScale);
        s = (allowNearest && LayerParams[0].y != 0.0) ? Layer0.SampleGrad(PointClamp, uv0, dx, dy)
                                                      : Layer0.SampleGrad(LinearClamp, uv0, dx, dy);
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
    return outc + bg * bgScale * (1.0 - a);
}

// 17-tap dual-ring Gaussian disk blur + GPU mip pre-filtering for silky frosted glass.
float3 BlurBackdrop(float2 p, float blurRadiusPx, float blurStrength)
{
    bool dummy = false;
    float mipInner = lerp(1.0, 5.0, saturate(blurStrength));
    float mipOuter = lerp(1.0, 6.2, saturate(blurStrength));
    float3 acc = SampleScene(p, mipInner, false, dummy) * 0.14;
    float wSum = 0.14;

    // Inner ring (6 taps at 0.48 * R)
    const float r1 = blurRadiusPx * 0.48;
    [unroll] for (int i = 0; i < 6; ++i)
    {
        float ang = (float)i * 1.04719755; // pi / 3
        float2 ofs = float2(cos(ang), sin(ang)) * r1;
        acc += SampleScene(p + ofs, mipInner, false, dummy) * 0.085;
        wSum += 0.085;
    }

    // Outer ring (10 taps at 1.0 * R, half-step phase shifted)
    const float r2 = blurRadiusPx;
    [unroll] for (int j = 0; j < 10; ++j)
    {
        float ang = ((float)j + 0.5) * 0.62831853; // pi / 5
        float2 ofs = float2(cos(ang), sin(ang)) * r2;
        acc += SampleScene(p + ofs, mipOuter, false, dummy) * 0.035;
        wSum += 0.035;
    }

    return acc / wSum;
}

float SdRoundedBox(float2 p, float2 halfSize, float radius)
{
    float2 q = abs(p) - halfSize + radius;
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - radius;
}

float3 SoftCapHdrFrost(float3 col, float bgScale)
{
    float lum = dot(col, float3(0.2126, 0.7152, 0.0722));
    float softCap = 1.5 * bgScale;
    if (lum > softCap && lum > 0.0)
    {
        float excess = (lum - softCap) / max(bgScale, 0.001);
        float compressed = softCap + bgScale * (excess / (1.0 + excess));
        col *= compressed / lum;
    }
    return col;
}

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
    float btnRadius = 0.0;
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
                btnRadius = fc.z;
            }
        }
    }

    bool insideImage = false;
    float3 baseCol = SampleScene(p, 1.0, true, insideImage);

    // Fast path: untouched crisp image or transparent/matte discard.
    [branch] if (panelMask <= 0.001 && btnMask <= 0.001)
    {
        if (!insideImage)
            discard;
        return float4(baseCol, 1.0);
    }

    float bgScale = Peaks.z > 0.0 ? Peaks.z : Tone.z;
    float3 col = baseCol;

    // Layer A: floating buttons (shared buttonOpacity & buttonBlur)
    [branch] if (btnMask > 0.001 && panelMask < 0.999)
    {
        float bStr = FrostedStyle.y;
        float blurR = clamp(btnRadius * 0.62, 12.0, 28.0) * bStr;
        float3 blurred = blurR >= 0.5 ? BlurBackdrop(p, blurR, bStr) : baseCol;
        blurred = SoftCapHdrFrost(blurred, bgScale);
        float3 tint = SrgbToLinear(float3(0.094, 0.102, 0.125)) * bgScale; // #181A20
        float3 frosted = lerp(blurred, tint, FrostedStyle.x);
        frosted += SrgbToLinear(float3(0.16, 0.16, 0.16)) * bgScale * (0.28 * btnHover);
        col = lerp(col, frosted, btnMask);
    }

    // Layer B: Dock & Left/Right panels (shared panelOpacity & panelBlur, theme-aware tint)
    [branch] if (panelMask > 0.001)
    {
        float pStr = FrostedStyle.w;
        float blurR = 24.0 * pStr;
        float3 blurred = blurR >= 0.5 ? BlurBackdrop(p, blurR, pStr) : col;
        blurred = SoftCapHdrFrost(blurred, bgScale);
        float3 darkTint = SrgbToLinear(float3(0.094, 0.102, 0.125)) * bgScale;  // #181A20
        float3 lightTint = SrgbToLinear(float3(0.957, 0.961, 0.973)) * bgScale; // #F4F5F8
        float3 tint = Peaks.w > 0.5 ? darkTint : lightTint;
        float3 frosted = lerp(blurred, tint, FrostedStyle.z);
        // Crisp 1 px hairline rim matching Win11 frosted acrylic surfaces.
        float3 rim = Peaks.w > 0.5 ? SrgbToLinear(float3(0.32, 0.34, 0.38)) * bgScale
                                   : SrgbToLinear(float3(0.75, 0.77, 0.80)) * bgScale;
        frosted = lerp(frosted, rim, 0.22 * panelEdge);
        col = lerp(col, frosted, panelMask);
    }

    return float4(col, 1.0);
}
)hlsl";

}  // namespace yaiv::native::render
