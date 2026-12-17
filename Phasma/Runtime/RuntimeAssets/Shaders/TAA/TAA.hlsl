#include "../Common/Common.hlsl"

// Quality flags, compiled in as TAA_FLAGS (TAAPass.cpp EffectiveTaaFlags): branching on them per pixel at run time
// measured about twice the cost of the whole resolve.
static const uint TAA_FULL_NEIGHBORHOOD = 1u; // 3x3 neighbourhood instead of the 5-tap cross
static const uint TAA_BICUBIC_HISTORY = 2u;   // Catmull-Rom history instead of bilinear
static const uint TAA_VARIANCE_CLIP = 4u;     // clip history to mean +- sigma inside the min/max box
static const uint TAA_FILTERED_CURRENT = 8u;  // Gaussian reconstruction of the current sample

#ifndef TAA_FLAGS
#define TAA_FLAGS 7u
#endif

// Depth convention is fixed at runtime setup, not a per-pixel choice.
#ifdef TAA_FORWARD_DEPTH
static const bool TAA_REVERSE_DEPTH = false;
#else
static const bool TAA_REVERSE_DEPTH = true;
#endif

struct PushConstants
{
    float2 resolution;  // input (render) size
    float2 displaySize; // output size
    float2 jitter;      // this frame's projection jitter in input pixels: +x right, +y down
    float historyValid; // 0 on the first frame, after a reset and on a camera cut
    float orthoNearOrigin; // depth of view-space zero in near=1 space; zero for perspective
    float4x4 skyReprojection; // current NDC -> previous NDC for the infinitely distant sky
#ifdef TAA_DEPTH_JITTER
    float2 previousDepthOffset;
#endif
};

[[vk::push_constant]] ConstantBuffer<PushConstants> pc;
[[vk::binding(0)]] Texture2D<float4> in_color : register(t0);
[[vk::binding(1)]] Texture2D<float4> in_history : register(t1);
[[vk::binding(2)]] Texture2D<float2> in_velocity : register(t2);
[[vk::binding(3)]] Texture2D<float> in_depth : register(t3);
[[vk::binding(4)]] SamplerState sampler_linear_clamp : register(s4);
#ifdef HDR_SCENE
[[vk::binding(5)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> out_color : register(u5);
#else
[[vk::binding(5)]] [[vk::image_format("rgba8")]] RWTexture2D<float4> out_color : register(u5);
#endif
[[vk::binding(6)]] Texture2D<float> in_prevDepth : register(t6);
[[vk::binding(7)]] Texture2D<float4> in_emissive : register(t7);
[[vk::binding(8)]] Texture2D<float> in_transparency : register(t8);

// A bit test, not isfinite: WGSL has no isnan or isinf. An all-ones exponent is an infinity or a NaN.
bool IsFinite(float x)
{
    return (asuint(x) & 0x7F800000u) != 0x7F800000u;
}

float3 Sanitize(float3 color)
{
    const bool finite = IsFinite(color.r) && IsFinite(color.g) && IsFinite(color.b);
    return finite ? max(color, 0.0) : 0.0;
}

// Reinhard on luminance: bright samples cannot dominate the blend, which removes fireflies.
float3 Tonemap(float3 x)
{
    return x / (1.0 + Luminance(x));
}

float3 InverseTonemap(float3 x)
{
    return x / max(1.0 - Luminance(x), 0.0001);
}

int2 ClampInput(int2 p)
{
    return clamp(p, int2(0, 0), int2(pc.resolution) - 1);
}

float3 LoadCurrent(int2 p)
{
    return Tonemap(Sanitize(in_color.Load(int3(ClampInput(p), 0)).rgb));
}

float3 ClipToBox(float3 boxMin, float3 boxMax, float3 history)
{
    const float3 center = 0.5 * (boxMax + boxMin);
    const float3 extent = max(0.5 * (boxMax - boxMin), 0.00001);
    const float3 offset = history - center;
    const float3 unit = abs(offset / extent);
    const float largest = max(unit.x, max(unit.y, unit.z));

    return largest > 1.0 ? center + offset / largest : history;
}

// Catmull-Rom from five bilinear taps. Reuse the cross to test for a change in lighting.
float3 SampleHistory(float2 uv, float reactive, out float2 lumaRange)
{
    const bool bicubic = (TAA_FLAGS & TAA_BICUBIC_HISTORY) != 0u;
    if (!bicubic && reactive == 0.0)
    {
        lumaRange = 0.0;
        return in_history.SampleLevel(sampler_linear_clamp, uv, 0).rgb;
    }

    const float2 position = uv * pc.displaySize;
    const float2 center = floor(position - 0.5) + 0.5;
    const float2 f = position - center;

    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    const float2 w3 = f * f * (-0.5 + 0.5 * f);
    const float2 w12 = w1 + w2;

    const float2 texel = 1.0 / pc.displaySize;
    const float2 uv0 = (center - 1.0) * texel;
    const float2 uv12 = bicubic ? (center + w2 / w12) * texel : uv;
    const float2 uv3 = (center + 2.0) * texel;

    const float wTop = w12.x * w0.y;
    const float wLeft = w0.x * w12.y;
    const float wMid = w12.x * w12.y;
    const float wRight = w3.x * w12.y;
    const float wBottom = w12.x * w3.y;

    float3 top = in_history.SampleLevel(sampler_linear_clamp, float2(uv12.x, uv0.y), 0).rgb;
    float3 left = in_history.SampleLevel(sampler_linear_clamp, float2(uv0.x, uv12.y), 0).rgb;
    float3 mid = in_history.SampleLevel(sampler_linear_clamp, uv12, 0).rgb;
    float3 right = in_history.SampleLevel(sampler_linear_clamp, float2(uv3.x, uv12.y), 0).rgb;
    float3 bottom = in_history.SampleLevel(sampler_linear_clamp, float2(uv12.x, uv3.y), 0).rgb;

    float4 neighbors = float4(Luminance(top), Luminance(left), Luminance(right), Luminance(bottom));
    float2 lo = min(neighbors.xy, neighbors.zw);
    float2 hi = max(neighbors.xy, neighbors.zw);
    lumaRange = float2(min(Luminance(mid), min(lo.x, lo.y)), max(Luminance(mid), max(hi.x, hi.y)));

    if (!bicubic)
        return mid;

    float3 color = top * wTop + left * wLeft + mid * wMid + right * wRight + bottom * wBottom;
    return color / (wTop + wLeft + wMid + wRight + wBottom);
}

// Farthest previous depth in the 2x2 footprint around the reprojected position (reverse Z: smaller is farther).
float FarthestPreviousDepth(float2 historyUV)
{
#if defined(PE_WEB_PROFILE)
    // WebGPU depth views require an unfilterable binding. Match GatherRed's clamped footprint.
    const int2 base = int2(floor(historyUV * pc.resolution - 0.5));
    const float4 depths = float4(
        in_prevDepth.Load(int3(ClampInput(base), 0)),
        in_prevDepth.Load(int3(ClampInput(base + int2(1, 0)), 0)),
        in_prevDepth.Load(int3(ClampInput(base + int2(0, 1)), 0)),
        in_prevDepth.Load(int3(ClampInput(base + int2(1, 1)), 0)));
#else
    const float4 depths = in_prevDepth.GatherRed(sampler_linear_clamp, historyUV);
#endif
    if (!TAA_REVERSE_DEPTH)
        return max(max(depths.x, depths.y), max(depths.z, depths.w));

    return min(min(depths.x, depths.y), min(depths.z, depths.w));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const int2 coord = int2(id.xy);
    if (any(coord >= int2(pc.displaySize)))
        return;

    const float2 uv = (float2(coord) + 0.5) / pc.displaySize;
    const bool fullNeighborhood = (TAA_FLAGS & TAA_FULL_NEIGHBORHOOD) != 0u;
    const bool varianceClip = (TAA_FLAGS & TAA_VARIANCE_CLIP) != 0u;
    const bool filteredCurrent = (TAA_FLAGS & TAA_FILTERED_CURRENT) != 0u;

    // The jittered projection shifts the image by pc.jitter input pixels, so this output pixel's
    // surface point sits at inputPosition in the input image.
    const float2 inputPosition = uv * pc.resolution + pc.jitter;
    const int2 center = ClampInput(int2(floor(inputPosition)));
    const float2 sampleOffset = float2(center) + 0.5 - inputPosition;

    float3 boxMin = 10000.0;
    float3 boxMax = -10000.0;
    float3 moment1 = 0.0;
    float3 moment2 = 0.0;
    float3 filtered = 0.0;
    float filteredWeight = 0.0;
    float tapCount = 0.0;
    const float skyDepth = TAA_REVERSE_DEPTH ? 0.0 : 1.0;
    float closestDepth = skyDepth;
    int2 closestTap = center;

    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            const bool corner = x != 0 && y != 0;
            if (!fullNeighborhood && corner)
                continue;

            const int2 tap = center + int2(x, y);
            const float3 color = LoadCurrent(tap);
            boxMin = min(boxMin, color);
            boxMax = max(boxMax, color);
            tapCount += 1.0;

            if (varianceClip)
            {
                moment1 += color;
                moment2 += color * color;
            }

            if (filteredCurrent || pc.historyValid == 0.0)
            {
                const float2 distance = float2(x, y) + sampleOffset;
                const float weight = exp(-3.5 * dot(distance, distance));
                filtered += color * weight;
                filteredWeight += weight;
            }

            // Both modes use five depth taps: centre plus corners for 3x3 colour, or the cross.
            const bool centerTap = x == 0 && y == 0;
            if (fullNeighborhood && !corner && !centerTap)
                continue;

            // Prefer the center motion vector on equal-depth surfaces.
            const float depth = in_depth.Load(int3(ClampInput(tap), 0));
            const bool nearer = TAA_REVERSE_DEPTH ? depth > closestDepth : depth < closestDepth;
            if (nearer || (centerTap && depth == closestDepth))
            {
                closestDepth = depth;
                closestTap = ClampInput(tap);
            }
        }
    }

    float3 current = LoadCurrent(center);
    if (filteredCurrent)
        current = filtered / filteredWeight;

    // Velocity is previous minus current un-jittered NDC; sky pixels write none.
    float2 velocity = in_velocity.Load(int3(closestTap, 0)).xy;
    bool historyValid = pc.historyValid > 0.0;
    if (closestDepth == skyDepth)
    {
        const float2 ndc = UvToNdc(uv);
        const float4 previous = mul(float4(ndc, 0.0, 1.0), pc.skyReprojection);
        historyValid = historyValid && previous.w > FLT_EPSILON;
        velocity = previous.xy / max(previous.w, FLT_EPSILON) - ndc;
    }

    const float2 historyUV = uv + velocity * 0.5;
    const bool insideHistory = all(historyUV >= 0.0) && all(historyUV <= 1.0);
    historyValid = historyValid && IsFinite(historyUV.x) && IsFinite(historyUV.y) && insideHistory;

    // Disocclusion: the reprojected position held a closer surface last frame, so its colour is not this one's.
    if (historyValid)
    {
        // History is resolved, but the depth copy still occupies the previous jittered grid.
        float2 depthUV = historyUV;
#ifdef TAA_DEPTH_JITTER
        depthUV += pc.previousDepthOffset;
#endif
        const float previousDepth = FarthestPreviousDepth(depthUV);
        // Apply the same tolerance in near=1 space, after selecting taps at native precision.
        const float previousNear = TAA_REVERSE_DEPTH ? previousDepth : 1.0 - previousDepth;
        const float currentNear = TAA_REVERSE_DEPTH ? closestDepth : 1.0 - closestDepth;
        // Reject history closer than 80% of the current view distance. Orthographic depth is linear.
        const float limit = pc.orthoNearOrigin > 0.0
                                ? lerp(pc.orthoNearOrigin, currentNear, 0.8)
                                : currentNear * 1.25;
        historyValid = previousNear <= limit + 0.0000001;
    }

    if (!historyValid)
    {
        // Seed cuts in the same compressed domain as accumulation. Filtering raw HDR
        // before tonemapping lets a single bright sample flood adjacent pixels.
        if (pc.historyValid == 0.0)
        {
            out_color[coord] = float4(Sanitize(InverseTonemap(filtered / filteredWeight)), 1.0);
            return;
        }

        const float3 spatial = in_color.SampleLevel(sampler_linear_clamp, inputPosition / pc.resolution, 0).rgb;
        out_color[coord] = float4(Sanitize(spatial), 1.0);
        return;
    }

    // Use the current colour tap, not the closest depth tap (which can belong to a neighbour).
    const float3 emission = in_emissive.Load(int3(center, 0)).rgb;
    const float coverage = in_transparency.Load(int3(center, 0));
    const float reactive = saturate(max(coverage, max(emission.r, max(emission.g, emission.b))));

    const bool bicubic = (TAA_FLAGS & TAA_BICUBIC_HISTORY) != 0u;
    float2 lumaRange;
    float3 history = SampleHistory(historyUV, reactive, lumaRange);
    history = Tonemap(Sanitize(history));

    if (varianceClip)
    {
        const float3 mean = moment1 / tapCount;
        const float3 sigma = sqrt(max(moment2 / tapCount - mean * mean, 0.0));
        // A thin line can sit outside one sigma. Keep more of it on opaque surfaces.
        const float3 radius = sigma * lerp(1.5, 1.0, reactive);
        boxMin = max(boxMin, mean - radius);
        boxMax = min(boxMax, mean + radius);
    }

    history = ClipToBox(boxMin, boxMax, history);

    // Confidence in the history: lower where its luminance disagrees with this frame (lighting changes,
    // emissive and transparent surfaces without usable motion) and as the pixel moves faster.
    const float currentLuma = Luminance(current);
    const float historyLuma = Luminance(history);
    const float difference = abs(currentLuma - historyLuma) / max(max(currentLuma, historyLuma), 0.2);
    const float agreement = (1.0 - difference) * (1.0 - difference);
    const float speed = length(velocity * 0.5 * pc.displaySize);
    const float maxFeedback = lerp(0.94, bicubic ? 0.80 : 0.7, saturate(speed * 0.125));
    const float feedback = lerp(min(0.8, maxFeedback), maxFeedback, agreement);

    // Prefer centred phases even at native size. The Gaussian path already accounts for jitter.
    const float2 scale = pc.displaySize / pc.resolution;
    const float upscale = max(scale.x * scale.y - 1.0, 0.0);
    float currentWeight = 1.0 - feedback;
    const float distanceSq = dot(sampleOffset, sampleOffset);
    if (!filteredCurrent)
        currentWeight *= 1.5 * exp(-3.0 * distanceSq);

    if (upscale > 0.0)
    {
        // A narrower footprint otherwise starves moving pixels at half scale:
        // compensate for the lower number of contributing phases per display pixel.
        const float density = 1.0 + min(upscale, 3.0) * saturate(speed * 0.25);
        currentWeight = min(0.5, currentWeight * density * exp(-4.0 * upscale * distanceSq));
    }

    // A changed light or a moving background behind glass need not follow surface velocity.
    // A jittered edge already represented near the history tap is not a lighting change.
    lumaRange = lumaRange / (1.0 + lumaRange);
    const float nearby = clamp(currentLuma, lumaRange.x, lumaRange.y);
    const float novelty = abs(currentLuma - nearby) / max(max(currentLuma, nearby), 0.1);
    const float change = saturate((novelty - 0.6) * 2.5);
    currentWeight = max(currentWeight, 0.6 * reactive * change);

    // Sanitized here and on the history read, so a non-finite input lasts one frame instead of spreading.
    const float3 result = InverseTonemap(lerp(history, current, currentWeight));
    out_color[coord] = float4(Sanitize(result), 1.0);
}
