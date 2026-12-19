#include "../Common/Common.hlsl"

struct ResolveConstants
{
    uint historyValid;
    uint linearColor;
};

[[vk::push_constant]] ConstantBuffer<ResolveConstants> pc;

[[vk::binding(0, 0)]] Texture2D<float4> ptHistory : register(t0);
[[vk::binding(1, 0)]] Texture2D<float4> normalRough : register(t1);
[[vk::binding(2, 0)]] Texture2D<float4> motionDepth : register(t2);
[[vk::binding(3, 0)]] Texture2D<float4> albedoReactive : register(t3);
[[vk::binding(4, 0)]] Texture2D<float4> prevColor : register(t4);
[[vk::binding(5, 0)]] Texture2D<float4> prevGeometry : register(t5);
[[vk::binding(6, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> nextColor : register(u6);
[[vk::binding(7, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> nextGeometry : register(u7);
[[vk::binding(8, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> display : register(u8);

float3 ReadRadiance(int2 p)
{
    float3 c = ptHistory[p].rgb;
    return all(isfinite(c)) ? clamp(c, 0.0, 65504.0) : 0.0;
}

float Peak(float3 c)
{
    return max(c.r, max(c.g, c.b));
}

float4 GatherHistory(int2 p, int2 size, float4 motion, float4 nr, float reactive)
{
    float2 pos = float2(p) + motion.xy * size;
    if (pc.historyValid == 0 || motion.z <= 0.0 || reactive > 0.0)
        return 0.0;

    if (any(pos < -0.5) || any(pos >= float2(size) - 0.5))
        return 0.0;

    int2 base = int2(floor(pos));
    float2 f = frac(pos);
    float4 sum = 0.0;
    float coverage = 0.0;
    float roughFactor = smoothstep(0.25, 0.85, nr.w);
    float minNormalDot = lerp(0.93, 0.78, roughFactor);

    // Reject individual taps before interpolation. Reactive surfaces leave a zero geometry guide.
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        int2 offset = int2(i & 1, i >> 1);
        int2 q = base + offset;
        if (any(q < 0) || any(q >= size))
            continue;

        float4 g = prevGeometry[q];
        if (abs(g.w - motion.z) > motion.z * 0.015 || dot(g.xyz, nr.xyz) <= minNormalDot)
            continue;

        float2 w = lerp(1.0 - f, f, float2(offset));
        float weight = w.x * w.y;
        sum += weight * prevColor[q];
        coverage += weight;
    }

    if (coverage < 0.1 || !all(isfinite(sum)))
        return 0.0;

    return float4(sum.rgb / coverage, sum.a * min(1.0, coverage * 1.4));
}

struct Neighborhood
{
    float3 mean;
    float3 sigma;
    float3 center;
};

Neighborhood FilterCurrent(int2 p, int2 size, float depth, float4 nr, float4 material, float3 center)
{
    float3 sum = 0.0;
    float3 squares = 0.0;
    float weights = 0.0;
    float4 brightest = float4(center, 1.0);
    float4 coverage = 0.0;

    const float3 luma = float3(0.2126, 0.7152, 0.0722);
    float roughFactor = smoothstep(0.25, 0.85, nr.w);
    float normalMin = lerp(0.90, 0.70, roughFactor);
    float invNormalSpan = rcp(max(1.0 - normalMin, 0.05));
    float centerLum = dot(material.rgb, luma);
    float demodFactor = roughFactor * (1.0 - material.a) * smoothstep(0.03, 0.12, centerLum);
    float albedoEdge = lerp(12.0, 3.0, demodFactor);
    float distFalloff = lerp(0.18, 0.09, roughFactor);
    bool wideOuter = roughFactor > 0.5;

    // Keep the largest sample out of its own variance estimate, even when it is a neighbor.
    [loop]
    for (int y = -2; y <= 2; ++y)
    {
        [unroll]
        for (int x = -2; x <= 2; ++x)
        {
            int ox = wideOuter && abs(x) == 2 ? (x > 0 ? 3 : -3) : x;
            int oy = wideOuter && abs(y) == 2 ? (y > 0 ? 3 : -3) : y;
            int2 offset = int2(ox, oy);
            int2 q = p + offset;
            if ((x == 0 && y == 0) || any(q < 0) || any(q >= size))
                continue;

            float4 other = normalRough[q];
            float4 otherMat = albedoReactive[q];
            float4 delta = abs(otherMat - material);
            float dz = abs(motionDepth[q].w - depth) / depth;
            bool nearby = all(abs(offset) <= 1) && dz < 0.015 && delta.w < 0.25;
            float3 radiance = ReadRadiance(q);
            if (nearby)
                coverage += float4(radiance, 1.0);

            float alignment = saturate((dot(nr.xyz, other.xyz) - normalMin) * invNormalSpan);
            float edge = albedoEdge * Peak(delta.rgb) + 8.0 * abs(nr.w - other.w) + 48.0 * dz;
            float distance2 = dot(float2(offset), float2(offset));
            float weight = alignment * saturate(1.0 - 4.0 * delta.w) * exp2(-edge - distFalloff * distance2);
            if (!(weight > 0.02))
                continue;

            if (demodFactor > 0.0)
            {
                float otherLum = dot(otherMat.rgb, luma);
                float ratio = clamp(centerLum / max(otherLum, 0.04), 0.5, 2.0);
                radiance *= lerp(1.0, ratio, demodFactor);
            }

            float4 tap = float4(radiance, weight);
            bool replace = Peak(tap.rgb) > Peak(brightest.rgb);
            float4 sampleValue = replace ? brightest : tap;
            brightest = replace ? tap : brightest;

            sum += sampleValue.rgb * sampleValue.a;
            squares += sampleValue.rgb * sampleValue.rgb * sampleValue.a;
            weights += sampleValue.a;
        }
    }

    float3 mean = sum / max(weights, 0.001);
    float3 sigma = sqrt(max(0.0, squares / max(weights, 0.001) - mean * mean));
    // A lone diffuse bounce may be the only light in a footprint. Limit HDR outliers,
    // not ordinary hits with no neighboring contribution this frame.
    float limit = max(1.0, Peak(4.0 * mean + 5.0 * sigma));
    float strength = saturate(weights - 2.0) * (1.0 - material.a);
    float scale = lerp(1.0, saturate(limit / max(Peak(brightest.rgb), 0.001)), strength);

    Neighborhood result;
    result.center = Peak(center) == Peak(brightest.rgb) ? center * scale : center;
    result.mean = (sum + brightest.rgb * scale * brightest.a) / (weights + brightest.a);
    result.sigma = max(sigma, abs(result.mean - mean) * min(weights, 2.0));

    // Narrow bevels can have no matching normal in the footprint. Estimate their pixel coverage
    // from adjacent, depth-compatible samples rather than displaying an isolated unfiltered ray.
    float isolated = saturate(1.0 - weights * 0.5) * saturate(coverage.w - 5.0);
    float3 surrounding = coverage.rgb / max(coverage.w, 1.0);
    result.mean = lerp(result.mean, surrounding, isolated * 0.85);
    result.center = lerp(result.center, result.mean, isolated);
    return result;
}

float4 ResolveSurface(int2 p, int2 size, float4 motion, float4 nr, float4 material, float3 center)
{
    float4 history = GatherHistory(p, size, motion, nr, material.a);
    Neighborhood local = FilterCurrent(p, size, motion.w, nr, material, center);

    float speed = length(motion.xy * size);
    // Keep diffuse history during a pan. Only moving glossy reflections need a shorter lifetime.
    float glossy = 1.0 - smoothstep(0.05, 0.5, nr.w);
    float roughFactor = smoothstep(0.25, 0.85, nr.w);
    float unstable = max(material.a, saturate((speed - 1.0) / 7.0) * glossy);
    float floorWidth = lerp(0.01, 0.10, nr.w * saturate(1.0 - speed));
    float3 extent = local.sigma * lerp(2.0, 0.75, unstable) + local.mean * 0.25 + floorWidth;
    float3 delta = history.rgb - local.mean;
    float distanceRatio = Peak(abs(delta) / extent);
    float confidence = saturate(2.0 - distanceRatio);
    float stillCap = lerp(31.0, 47.0, roughFactor * (1.0 - unstable));
    float age = min(history.a, lerp(stillCap, 9.0, saturate(speed / 8.0)));
    age *= confidence * (1.0 - 0.35 * unstable);

    float spatial = lerp(0.95, 0.72, saturate(age / 24.0)) * (1.0 - material.a);
    float3 current = lerp(local.center, local.mean, spatial);
    float3 clipped = local.mean + delta / max(1.0, distanceRatio);
    return float4(lerp(current, clipped, age / (age + 1.0)), age + 1.0);
}

float4 GatherTransmissiveHistory(int2 p, int2 size, float4 motion, float3 normal)
{
    float2 pos = float2(p) + motion.xy * size;
    if (pc.historyValid == 0 || motion.z <= 0.0)
        return 0.0;

    if (any(pos < -0.5) || any(pos >= float2(size) - 0.5))
        return 0.0;

    int2 base = int2(floor(pos));
    float2 f = frac(pos);
    float4 sum = 0.0;
    float coverage = 0.0;

    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        int2 offset = int2(i & 1, i >> 1);
        int2 q = base + offset;
        if (any(q < 0) || any(q >= size))
            continue;

        float4 g = prevGeometry[q];
        if (g.w >= 0.0)
            continue;

        float prevDepth = -g.w;
        if (abs(prevDepth - motion.z) > motion.z * 0.015 || dot(g.xyz, normal) <= 0.95)
            continue;

        float2 w = lerp(1.0 - f, f, float2(offset));
        float weight = w.x * w.y;
        sum += weight * prevColor[q];
        coverage += weight;
    }

    if (coverage < 0.1 || !all(isfinite(sum)))
        return 0.0;

    return float4(sum.rgb / coverage, sum.a * min(1.0, coverage * 1.4));
}

float4 ResolveTransmissive(int2 p, int2 size, float4 motion, float4 nr, float3 center)
{
    float3 sum = 0.0;
    float3 squares = 0.0;
    float weights = 0.0;
    float4 brightest = float4(center, 1.0);

    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            int2 q = p + int2(x, y);
            if ((x == 0 && y == 0) || any(q < 0) || any(q >= size))
                continue;

            if (albedoReactive[q].a >= 0.0)
                continue;

            float dz = abs(motionDepth[q].w - motion.w) / max(motion.w, 1e-4);
            if (dz > 0.03)
                continue;

            float alignment = saturate(10.0 * (dot(nr.xyz, normalRough[q].xyz) - 0.9));
            float weight = alignment * exp2(-32.0 * dz);
            if (!(weight > 0.05))
                continue;

            float4 tap = float4(ReadRadiance(q), weight);
            bool replace = Peak(tap.rgb) > Peak(brightest.rgb);
            float4 sampleValue = replace ? brightest : tap;
            brightest = replace ? tap : brightest;

            sum += sampleValue.rgb * sampleValue.a;
            squares += sampleValue.rgb * sampleValue.rgb * sampleValue.a;
            weights += sampleValue.a;
        }
    }

    float3 mean = weights > 0.001 ? sum / weights : center;
    float3 sigma = sqrt(max(0.0, squares / max(weights, 0.001) - mean * mean));
    float limit = max(1.0, Peak(3.0 * mean + 4.0 * sigma));
    float strength = saturate(weights - 1.5);
    float scale = lerp(1.0, saturate(limit / max(Peak(brightest.rgb), 0.001)), strength);

    float3 cleanCenter = Peak(center) == Peak(brightest.rgb) ? center * scale : center;
    float3 cleanMean = (sum + brightest.rgb * scale * brightest.a) / (weights + brightest.a);

    float4 history = GatherTransmissiveHistory(p, size, motion, nr.xyz);
    float speed = length(motion.xy * size);
    float motionFade = saturate(1.0 - speed * 0.5);
    float3 extent = sigma * 2.5 + cleanMean * 0.35 + 0.05;
    float3 delta = history.rgb - cleanMean;
    float distanceRatio = Peak(abs(delta) / extent);
    float confidence = saturate(2.0 - distanceRatio);
    float age = min(history.a, 23.0) * confidence * motionFade;

    float3 current = lerp(cleanCenter, cleanMean, 0.25 * strength * (1.0 - saturate(age / 8.0)));
    float3 clipped = cleanMean + delta / max(1.0, distanceRatio);
    return float4(lerp(current, clipped, age / (age + 1.0)), age + 1.0);
}

[numthreads(8, 8, 1)]
void mainCS(uint3 id : SV_DispatchThreadID)
{
    uint width;
    uint height;
    ptHistory.GetDimensions(width, height);
    if (id.x >= width || id.y >= height)
        return;

    int2 p = int2(id.xy);
    float3 center = ReadRadiance(p);
    float4 motion = motionDepth[p];
    float4 nr = normalRough[p];
    float4 material = albedoReactive[p];
    float4 color = float4(center, 1.0);
    float4 geometry = 0.0;

    bool valid = all(isfinite(motion)) && all(isfinite(nr)) && all(isfinite(material));
    if (valid && motion.w > 0.0 && dot(nr.xyz, nr.xyz) > 0.5)
    {
        if (material.a < 0.0)
        {
            color = ResolveTransmissive(p, int2(width, height), motion, nr, center);
            geometry = float4(nr.xyz, -motion.w);
        }
        else if (material.a < 1.0)
        {
            color = ResolveSurface(p, int2(width, height), motion, nr, material, center);
            if (material.a == 0.0)
                geometry = float4(nr.xyz, motion.w);
        }
    }

    color.rgb = clamp(color.rgb, 0.0, 65504.0);
    nextColor[p] = color;
    nextGeometry[p] = geometry;
    display[p] = float4(pc.linearColor != 0 ? color.rgb : LinearToSrgb(color.rgb), 1.0);
}
