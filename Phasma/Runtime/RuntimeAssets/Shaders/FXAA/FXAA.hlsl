#ifndef FXAA_H_
#define FXAA_H_

#include "../Common/Common.hlsl"

static const float RDC_MIN = 0.015625f; // 1.0 / 64.0;
static const float RDC = 0.25f; // 1.0 / 4.0
static const float RANGE = 4.0f;

static const float3 FXAA_LUMA = float3(0.2627, 0.678, 0.0593);

// The frame copy's sampler repeats, so taps clamp to texel centres (exactly clamp-to-edge for bilinear).
float3 FxaaTap(Texture2D uInput, SamplerState sampler_uInput, float2 uv, float2 texelSize)
{
    const float2 halfTexel = 0.5 * texelSize;
    return uInput.SampleLevel(sampler_uInput, clamp(uv, halfTexel, 1.0 - halfTexel), 0).rgb;
}

float FxaaLuma(Texture2D uInput, SamplerState sampler_uInput, float2 uv, float2 texelSize)
{
    return dot(FxaaTap(uInput, sampler_uInput, uv, texelSize), FXAA_LUMA);
}

// Low tier: the original single-pass directional blur.
float3 FXAA(Texture2D uInput, SamplerState sampler_uInput, float2 vUV)
{
    float2 texelSize = TexelSize(0, uInput);

    float3 rgbNW = FxaaTap(uInput, sampler_uInput, vUV + float2(-1, -1) * texelSize, texelSize);
    float3 rgbNE = FxaaTap(uInput, sampler_uInput, vUV + float2(+1, -1) * texelSize, texelSize);
    float3 rgbSW = FxaaTap(uInput, sampler_uInput, vUV + float2(-1, +1) * texelSize, texelSize);
    float3 rgbSE = FxaaTap(uInput, sampler_uInput, vUV + float2(+1, +1) * texelSize, texelSize);

    float3 texColor = FxaaTap(uInput, sampler_uInput, vUV, texelSize);
    const float3 luma = FXAA_LUMA;
    float lumaNW = dot(rgbNW, luma);
    float lumaNE = dot(rgbNE, luma);
    float lumaSW = dot(rgbSW, luma);
    float lumaSE = dot(rgbSE, luma);
    float lumaM = dot(texColor, luma);
    float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));
    float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));

    float2 dir;
    dir.x = -((lumaNW + lumaNE) - (lumaSW + lumaSE));
    dir.y = ((lumaNW + lumaSW) - (lumaNE + lumaSE));

    float dirReduce = max((lumaNW + lumaNE + lumaSW + lumaSE) * (0.25 * RDC), RDC_MIN);

    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, -RANGE, RANGE) * texelSize;

    float3 rgbA = 0.5 * (
        FxaaTap(uInput, sampler_uInput, vUV + dir * (1.0 / 3.0 - 0.5), texelSize) +
        FxaaTap(uInput, sampler_uInput, vUV + dir * (2.0 / 3.0 - 0.5), texelSize));
    float3 rgbB = rgbA * 0.5 + 0.25 * (
        FxaaTap(uInput, sampler_uInput, vUV + dir * -0.5, texelSize) +
        FxaaTap(uInput, sampler_uInput, vUV + dir * 0.5, texelSize));

    float lumaB = dot(rgbB, luma);
    float3 color;
    if ((lumaB < lumaMin) || (lumaB > lumaMax))
        color = rgbA;
    else
        color = rgbB;

    return color;
}

// Medium and up: edge search in the manner of FXAA 3.11 quality (from its published description). The pixel's
// edge orientation is found from a 3x3 luma neighbourhood, the edge is walked both ways for `steps` taps to find
// its ends, and the pixel blends across the edge by its distance to the nearer end, plus a subpixel blend for
// features smaller than a pixel.
static const float FXAA_EDGE_THRESHOLD = 0.125;    // local contrast, relative to the brightest tap
static const float FXAA_EDGE_THRESHOLD_MIN = 0.0312; // and absolute, so dark noise is left alone

struct FxaaEdge
{
    float2 uv;         // halfway between the pixel and its neighbour across the edge
    float2 step;       // one texel along the edge
    float lumaEdge;    // average luma of the two sides
    float threshold;   // luma change that marks an end of the edge
};

// Search steps grow along the edge: fine near the pixel, coarse far away (a selection table, no array for WGSL).
float FxaaStepSize(uint i)
{
    if (i < 2u)
        return 1.0;

    if (i < 4u)
        return 1.5;

    if (i < 9u)
        return 2.0;

    return i < 11u ? 4.0 : 8.0;
}

// Distance along the edge to where it ends in one direction, and the luma change found there.
float WalkEdge(Texture2D uInput, SamplerState sampler_uInput, FxaaEdge edge, float direction, float2 texelSize,
               uint steps, out float endDelta)
{
    float2 uv = edge.uv;
    float travelled = 0.0;
    endDelta = 0.0;

    for (uint i = 0; i < steps; ++i)
    {
        const float stepSize = FxaaStepSize(i);
        uv += edge.step * (stepSize * direction);
        travelled += stepSize;
        endDelta = FxaaLuma(uInput, sampler_uInput, uv, texelSize) - edge.lumaEdge;
        if (abs(endDelta) >= edge.threshold)
            break;
    }

    return travelled;
}

float FxaaSubpixelBlend(float lumaM, float lumaCross, float lumaCorners, float range, float subpixel)
{
    const float average = (2.0 * lumaCross + lumaCorners) / 12.0;
    const float contrast = saturate(abs(average - lumaM) / range);
    const float eased = smoothstep(0.0, 1.0, contrast);
    return eased * eased * subpixel;
}

float3 FXAAQuality(Texture2D uInput, SamplerState sampler_uInput, float2 uv, uint steps, float subpixel, float2 sourceTexel)
{
    const float2 t = TexelSize(0, uInput);
    const float3 colorM = FxaaTap(uInput, sampler_uInput, uv, t);
    const float lumaM = dot(colorM, FXAA_LUMA);
    const float3 north = FxaaTap(uInput, sampler_uInput, uv + float2(0.0, -t.y), t);
    const float3 south = FxaaTap(uInput, sampler_uInput, uv + float2(0.0, t.y), t);
    const float3 west = FxaaTap(uInput, sampler_uInput, uv + float2(-t.x, 0.0), t);
    const float3 east = FxaaTap(uInput, sampler_uInput, uv + float2(t.x, 0.0), t);
    const float lumaN = dot(north, FXAA_LUMA);
    const float lumaS = dot(south, FXAA_LUMA);
    const float lumaW = dot(west, FXAA_LUMA);
    const float lumaE = dot(east, FXAA_LUMA);

    const float lumaMax = max(max(max(lumaN, lumaS), max(lumaW, lumaE)), lumaM);
    const float lumaMin = min(min(min(lumaN, lumaS), min(lumaW, lumaE)), lumaM);
    const float range = lumaMax - lumaMin;
    if (range < max(FXAA_EDGE_THRESHOLD_MIN, lumaMax * FXAA_EDGE_THRESHOLD))
        return colorM;

    const float lumaNW = FxaaLuma(uInput, sampler_uInput, uv + float2(-t.x, -t.y), t);
    const float lumaNE = FxaaLuma(uInput, sampler_uInput, uv + float2(t.x, -t.y), t);
    const float lumaSW = FxaaLuma(uInput, sampler_uInput, uv + float2(-t.x, t.y), t);
    const float lumaSE = FxaaLuma(uInput, sampler_uInput, uv + float2(t.x, t.y), t);

    const float lumaCross = lumaN + lumaS + lumaW + lumaE;
    const float lumaCorners = lumaNW + lumaNE + lumaSW + lumaSE;
    const float subpixelBlend = FxaaSubpixelBlend(lumaM, lumaCross, lumaCorners, range, subpixel);

    // A horizontal edge changes most from north to south.
    const float horizontal = 2.0 * abs(lumaN + lumaS - 2.0 * lumaM) + abs(lumaNE + lumaSE - 2.0 * lumaE) +
                             abs(lumaNW + lumaSW - 2.0 * lumaW);
    const float vertical = 2.0 * abs(lumaE + lumaW - 2.0 * lumaM) + abs(lumaNE + lumaNW - 2.0 * lumaN) +
                           abs(lumaSE + lumaSW - 2.0 * lumaS);
    const bool isHorizontal = horizontal >= vertical;

    // Step towards the side across the edge with the larger luma change (+ is south or east).
    const float lumaPositive = isHorizontal ? lumaS : lumaE;
    const float lumaNegative = isHorizontal ? lumaN : lumaW;
    const float gradientPositive = abs(lumaPositive - lumaM);
    const float gradientNegative = abs(lumaNegative - lumaM);
    const bool towardsPositive = gradientPositive >= gradientNegative;
    const float texelAcross = isHorizontal ? t.y : t.x;
    const float pixelStep = towardsPositive ? texelAcross : -texelAcross;
    const float lumaOpposite = towardsPositive ? lumaPositive : lumaNegative;
    const float2 across = isHorizontal ? float2(0.0, 1.0) : float2(1.0, 0.0);

    FxaaEdge edge;
    edge.uv = uv + across * (0.5 * pixelStep);
    edge.step = isHorizontal ? float2(t.x, 0.0) : float2(0.0, t.y);
    edge.lumaEdge = 0.5 * (lumaM + lumaOpposite);
    edge.threshold = 0.25 * max(gradientPositive, gradientNegative);

    float deltaPositive;
    float deltaNegative;
    const float distancePositive = WalkEdge(uInput, sampler_uInput, edge, 1.0, t, steps, deltaPositive);
    const float distanceNegative = WalkEdge(uInput, sampler_uInput, edge, -1.0, t, steps, deltaNegative);

    // Blend only from the end whose luma moves away from this pixel's side of the edge.
    const bool positiveNearer = distancePositive <= distanceNegative;
    const float nearest = min(distancePositive, distanceNegative);
    const float endDelta = positiveNearer ? deltaPositive : deltaNegative;
    const bool mSide = lumaM - edge.lumaEdge < 0.0;
    const bool endSide = endDelta < 0.0;
    const float totalLength = max(distancePositive + distanceNegative, 0.0001);
    const float edgeBlend = mSide != endSide ? 0.5 - nearest / totalLength : 0.0;

    // Do not sample beyond the edge midpoint and invert a thin line's contrast.
    const float blend = max(edgeBlend, min(subpixelBlend, 0.5));
    const float3 filtered = FxaaTap(uInput, sampler_uInput, uv + across * (blend * pixelStep), t);
    // At low render scales a single ray spans multiple pixels. Reuse the display taps
    // for coverage instead of widening the directional search across unrelated edges.
    const float coverage = saturate(sourceTexel.x / t.x - 1.0) * subpixel;
    const float threshold = max(FXAA_EDGE_THRESHOLD_MIN, lumaMax * FXAA_EDGE_THRESHOLD);
    const float strength = coverage * smoothstep(threshold, 2.0 * threshold, range);
    return lerp(filtered, (north + south + west + east) * 0.25, 0.6 * strength);
}

#endif
