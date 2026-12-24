#include "../Common/Common.hlsl"
#include "../Utilities/FiniteColor.hlsl"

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
static const float SKY_DEPTH = TAA_REVERSE_DEPTH ? 0.0 : 1.0;

// Cubic history weight: 0.5 is Catmull-Rom. A moving surface is resampled every frame, and 0.5 softens it each time.
// 0.7 keeps thin lines closer to their held shape, but below native scale it also sharpens the jitter pattern into dots.
static const float NATIVE_HISTORY_SHARPNESS = 0.7;
static const float UPSCALED_HISTORY_SHARPNESS = 0.5;
static const float OPAQUE_CLIP_RADIUS = 1.5; // in standard deviations of the neighbourhood

struct PushConstants
{
    float2 resolution;  // input (render) size
    float2 displaySize; // output size
    float2 jitter;      // this frame's projection jitter in input pixels: +x right, +y down
    float historyValid; // 0 on the first frame, after a reset and on a camera cut
    float orthoNearOrigin; // depth of view-space zero in near=1 space; zero for perspective
    float4x4 skyReprojection; // current NDC -> previous NDC for the infinitely distant sky
    float2 previousDepthOffset;
    float reactiveClipRadius; // history clip on emissive and transparent pixels, in standard deviations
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
    return Tonemap(FiniteColor(in_color.Load(int3(ClampInput(p), 0)).rgb));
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

// Bicubic from five bilinear taps. Reuse the cross to test for a change in lighting.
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

    const bool upscaled = any(pc.resolution < pc.displaySize);
    const float sharpness = upscaled ? UPSCALED_HISTORY_SHARPNESS : NATIVE_HISTORY_SHARPNESS;
    const float2 w0 = -sharpness * f * (1.0 - f) * (1.0 - f);
    const float2 w1 = 1.0 + f * f * (sharpness - 3.0 + (2.0 - sharpness) * f);
    const float2 w3 = -sharpness * f * f * (1.0 - f);
    const float2 w2 = 1.0 - w0 - w1 - w3;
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

struct Neighborhood
{
    float3 current; // this frame's colour at the output pixel
    float3 seed;    // Gaussian reconstruction, used when there is no history at all
    float3 boxMin;
    float3 boxMax;
    float3 mean;
    float3 sigma;
    float closestDepth;
    int2 closestTap;
};

Neighborhood GatherNeighborhood(int2 center, float2 sampleOffset)
{
    const bool fullNeighborhood = (TAA_FLAGS & TAA_FULL_NEIGHBORHOOD) != 0u;
    const bool varianceClip = (TAA_FLAGS & TAA_VARIANCE_CLIP) != 0u;
    const bool filteredCurrent = (TAA_FLAGS & TAA_FILTERED_CURRENT) != 0u;

    Neighborhood result;
    result.boxMin = 10000.0;
    result.boxMax = -10000.0;
    result.closestDepth = SKY_DEPTH;
    result.closestTap = center;

    float3 moment1 = 0.0;
    float3 moment2 = 0.0;
    float3 filtered = 0.0;
    float filteredWeight = 0.0;
    float tapCount = 0.0;

    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            const bool centerTap = x == 0 && y == 0;
            const bool corner = x != 0 && y != 0;
            if (!fullNeighborhood && corner)
                continue;

            const int2 tap = ClampInput(center + int2(x, y));
            const float3 color = LoadCurrent(tap);
            result.boxMin = min(result.boxMin, color);
            result.boxMax = max(result.boxMax, color);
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
            if (fullNeighborhood && !corner && !centerTap)
                continue;

            // Prefer the center motion vector on equal-depth surfaces.
            const float depth = in_depth.Load(int3(tap, 0));
            const bool nearer = TAA_REVERSE_DEPTH ? depth > result.closestDepth : depth < result.closestDepth;
            if (nearer || (centerTap && depth == result.closestDepth))
            {
                result.closestDepth = depth;
                result.closestTap = tap;
            }
        }
    }

    result.mean = moment1 / tapCount;
    result.sigma = sqrt(max(moment2 / tapCount - result.mean * result.mean, 0.0));
    result.seed = filtered / filteredWeight;
    result.current = filteredCurrent ? result.seed : LoadCurrent(center);
    return result;
}

// Velocity is previous minus current un-jittered NDC; sky pixels write none. False if the sky was behind the camera.
bool FindVelocity(Neighborhood neighborhood, float2 uv, out float2 velocity)
{
    velocity = in_velocity.Load(int3(neighborhood.closestTap, 0)).xy;
    if (neighborhood.closestDepth != SKY_DEPTH)
        return true;

    const float2 ndc = UvToNdc(uv);
    const float4 previous = mul(float4(ndc, 0.0, 1.0), pc.skyReprojection);
    velocity = previous.xy / max(previous.w, FLT_EPSILON) - ndc;
    return previous.w > FLT_EPSILON;
}

// The reprojected position held a closer surface last frame, so its colour is not this one's.
bool IsDisoccluded(float2 historyUV, float closestDepth)
{
    // History is resolved, but the depth copy still occupies the previous jittered grid.
    float2 depthUV = historyUV;
    depthUV += pc.previousDepthOffset;

    // Compare in near=1 space, after selecting taps at native precision.
    const float previousDepth = FarthestPreviousDepth(depthUV);
    const float previousNear = TAA_REVERSE_DEPTH ? previousDepth : 1.0 - previousDepth;
    const float currentNear = TAA_REVERSE_DEPTH ? closestDepth : 1.0 - closestDepth;

    // Reject history closer than 80% of the current view distance. Orthographic depth is linear.
    const float limit = pc.orthoNearOrigin > 0.0
                            ? lerp(pc.orthoNearOrigin, currentNear, 0.8)
                            : currentNear * 1.25;
    return !(previousNear <= limit + 0.0000001);
}

float3 ResolveWithoutHistory(Neighborhood neighborhood, float2 inputPosition)
{
    // Seed cuts in the same compressed domain as accumulation. Filtering raw HDR
    // before tonemapping lets a single bright sample flood adjacent pixels.
    if (pc.historyValid == 0.0)
        return InverseTonemap(neighborhood.seed);

    return in_color.SampleLevel(sampler_linear_clamp, inputPosition / pc.resolution, 0).rgb;
}

// How much this pixel can change without its motion showing it: light it emits, and what is seen through it.
float Reactivity(int2 center)
{
    const float3 emission = in_emissive.Load(int3(center, 0)).rgb;
    const float coverage = in_transparency.Load(int3(center, 0));
    return saturate(max(coverage, max(emission.r, max(emission.g, emission.b))));
}

float3 ClipHistory(Neighborhood neighborhood, float reactive, float3 history)
{
    float3 boxMin = neighborhood.boxMin;
    float3 boxMax = neighborhood.boxMax;
    if ((TAA_FLAGS & TAA_VARIANCE_CLIP) != 0u)
    {
        // A thin line can sit outside one sigma.
        const float3 radius = neighborhood.sigma * lerp(OPAQUE_CLIP_RADIUS, pc.reactiveClipRadius, reactive);
        boxMin = max(boxMin, neighborhood.mean - radius);
        boxMax = min(boxMax, neighborhood.mean + radius);
    }

    return ClipToBox(boxMin, boxMax, history);
}

// Lower where the luminance disagrees with this frame (lighting changes, emissive and
// transparent surfaces without usable motion) and as the pixel moves faster.
float HistoryWeight(float currentLuma, float historyLuma, float speed)
{
    const bool bicubic = (TAA_FLAGS & TAA_BICUBIC_HISTORY) != 0u;
    const float difference = abs(currentLuma - historyLuma) / max(max(currentLuma, historyLuma), 0.2);
    const float agreement = (1.0 - difference) * (1.0 - difference);
    const float maxFeedback = lerp(0.94, bicubic ? 0.80 : 0.7, saturate(speed * 0.125));
    return lerp(min(0.8, maxFeedback), maxFeedback, agreement);
}

// Prefer frames whose jittered sample landed near this output pixel.
float WeightByPhase(float currentWeight, float2 sampleOffset, float speed)
{
    const bool filteredCurrent = (TAA_FLAGS & TAA_FILTERED_CURRENT) != 0u;
    const float2 scale = pc.displaySize / pc.resolution;
    const float upscale = max(scale.x * scale.y - 1.0, 0.0);
    const float distanceSq = dot(sampleOffset, sampleOffset);

    // The Gaussian path already accounts for jitter.
    if (!filteredCurrent)
        currentWeight *= 1.5 * exp(-3.0 * distanceSq);

    if (upscale <= 0.0)
        return currentWeight;

    // A narrower footprint otherwise starves moving pixels at half scale:
    // compensate for the lower number of contributing phases per display pixel.
    const float density = 1.0 + min(upscale, 3.0) * saturate(speed * 0.25);
    return min(0.5, currentWeight * density * exp(-4.0 * upscale * distanceSq));
}

// A changed light or a moving background behind glass need not follow surface velocity.
// A jittered edge already represented near the history tap is not a lighting change.
float UnexplainedChange(float currentLuma, float2 historyLumaRange)
{
    const float2 range = historyLumaRange / (1.0 + historyLumaRange);
    const float nearby = clamp(currentLuma, range.x, range.y);
    const float novelty = abs(currentLuma - nearby) / max(max(currentLuma, nearby), 0.1);
    return saturate((novelty - 0.6) * 2.5);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const int2 coord = int2(id.xy);
    if (any(coord >= int2(pc.displaySize)))
        return;

    // The jittered projection shifts the image by pc.jitter input pixels, so this output pixel's
    // surface point sits at inputPosition in the input image.
    const float2 uv = (float2(coord) + 0.5) / pc.displaySize;
    const float2 inputPosition = uv * pc.resolution + pc.jitter;
    const int2 center = ClampInput(int2(floor(inputPosition)));
    const float2 sampleOffset = float2(center) + 0.5 - inputPosition;
    const Neighborhood neighborhood = GatherNeighborhood(center, sampleOffset);

    float2 velocity;
    const bool reprojected = FindVelocity(neighborhood, uv, velocity);
    const float2 historyUV = uv + velocity * 0.5;
    const bool finite = IsFinite(historyUV.x) && IsFinite(historyUV.y);
    const bool insideHistory = all(historyUV >= 0.0) && all(historyUV <= 1.0);
    bool historyValid = pc.historyValid > 0.0 && reprojected && finite && insideHistory;
    if (historyValid)
        historyValid = !IsDisoccluded(historyUV, neighborhood.closestDepth);

    if (!historyValid)
    {
        out_color[coord] = float4(FiniteColor(ResolveWithoutHistory(neighborhood, inputPosition)), 1.0);
        return;
    }

    // Use the current colour tap, not the closest depth tap (which can belong to a neighbour).
    const float reactive = Reactivity(center);
    float2 historyLumaRange;
    const float3 reprojectedHistory = Tonemap(FiniteColor(SampleHistory(historyUV, reactive, historyLumaRange)));
    const float3 history = ClipHistory(neighborhood, reactive, reprojectedHistory);

    const float currentLuma = Luminance(neighborhood.current);
    const float speed = length(velocity * 0.5 * pc.displaySize);
    float currentWeight = 1.0 - HistoryWeight(currentLuma, Luminance(history), speed);
    currentWeight = WeightByPhase(currentWeight, sampleOffset, speed);
    currentWeight = max(currentWeight, 0.6 * reactive * UnexplainedChange(currentLuma, historyLumaRange));

    const float3 result = InverseTonemap(lerp(history, neighborhood.current, currentWeight));
    out_color[coord] = float4(FiniteColor(result), 1.0);
}
