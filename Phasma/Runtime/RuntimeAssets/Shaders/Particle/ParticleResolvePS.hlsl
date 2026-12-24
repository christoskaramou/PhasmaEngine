#include "../Common/Structures.hlsl"

[[vk::binding(0, 0)]] Texture2D<float4> emission;
[[vk::binding(1, 0)]] Texture2D<float> depth;
#ifdef PARTICLE_COVERAGE
[[vk::binding(2, 0)]] Texture2D<float2> velocity;
[[vk::binding(3, 0)]] Texture2D<float2> previousCoverage; // near share * confidence, confidence
[[vk::binding(4, 0)]] SamplerState linearClamp;
#endif

struct ResolveParams
{
    float2 jitter;
    // Depth difference at which a tap stops counting: a share of the depth (perspective) plus a fixed step (orthographic).
    float relativeTolerance;
    float absoluteTolerance;
#ifdef PARTICLE_COVERAGE
    float2 displaySize;
    float historyValid;
#endif
};
[[vk::push_constant]] ResolveParams resolveParams;

float2 EmissionSize()
{
    uint width, height;
    emission.GetDimensions(width, height);
    return float2(width, height);
}

float2 DepthSize()
{
    uint width, height;
    depth.GetDimensions(width, height);
    return float2(width, height);
}

float DepthTolerance(float surface)
{
    return max(1e-6, surface * resolveParams.relativeTolerance + resolveParams.absoluteTolerance);
}

int2 ClampToImage(float2 texel, float2 size)
{
    return clamp(int2(floor(texel)), int2(0, 0), int2(size) - 1);
}

#ifndef PARTICLE_COVERAGE
// The depth texel that hid or showed the particles of an emission texel, as ParticlePS.hlsl picks it.
int2 SurfaceTexel(int2 pixel, float2 emissionSize, float2 depthSize)
{
    const float2 uv = (float2(pixel) + 0.5) / emissionSize + resolveParams.jitter;
    return ClampToImage(uv * depthSize, depthSize);
}

// Bilinear upsample of the emission that keeps each surface's particles on that surface.
float4 SampleOnSurface(float2 uv, float2 emissionSize, float2 depthSize)
{
    const int2 centre = ClampToImage((uv + resolveParams.jitter) * depthSize, depthSize);
    const float centreDepth = depth.Load(int3(centre, 0));
    const float tolerance = DepthTolerance(centreDepth);

    const float2 position = uv * emissionSize - 0.5;
    const float2 fraction = frac(position);
    float4 sum = 0.0;
    float total = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        const int2 delta = int2(i & 1, i >> 1);
        const int2 pixel = ClampToImage(floor(position) + float2(delta), emissionSize);
        const float tapDepth = depth.Load(int3(SurfaceTexel(pixel, emissionSize, depthSize), 0));

        const float2 bilinear = lerp(1.0 - fraction, fraction, float2(delta));
        const float weight = bilinear.x * bilinear.y * saturate(1.0 - abs(tapDepth - centreDepth) / tolerance);
        sum += emission.Load(int3(pixel, 0)) * weight;
        total += weight;
    }

    return sum / max(total, 1e-6);
}

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    PS_OUTPUT_Color output;
    output.color = float4(SampleOnSurface(input.uv, EmissionSize(), DepthSize()).rgb, 1.0);
    return output;
}
#else
static const int TAPS = 9;
static const int CENTRE_TAP = 4;
static const float HISTORY_FRAMES = 16.0; // one full cycle of the TAA jitter
static const float MOVING_HISTORY_FRAMES = 4.0;

struct PS_OUTPUT_Coverage
{
    float4 color : SV_TARGET0;
    float2 coverage : SV_TARGET1;
};

struct Footprint
{
    int2 pixels[TAPS];
    int2 surfaces[TAPS];
    float depths[TAPS];
    float nearDepth;
    float farDepth;
    int nearTap;
};

// The 3x3 depth texels around this pixel, wide enough to hold both sides of an edge in every jitter phase, and for each
// an emission texel it hid or showed.
Footprint GatherFootprint(float2 uv, float2 emissionSize, float2 depthSize)
{
    const float2 centre = floor((uv + resolveParams.jitter) * depthSize);

    Footprint footprint;
    footprint.nearDepth = -1.0;
    footprint.farDepth = 2.0;
    footprint.nearTap = CENTRE_TAP;
    for (int i = 0; i < TAPS; ++i)
    {
        const float2 offset = float2(i % 3, i / 3) - 1.0;
        const int2 surface = ClampToImage(centre + offset, depthSize);
        const float2 surfaceUV = (float2(surface) + 0.5) / depthSize - resolveParams.jitter;
        const float tapDepth = depth.Load(int3(surface, 0));

        footprint.pixels[i] = ClampToImage(surfaceUV * emissionSize, emissionSize);
        footprint.surfaces[i] = surface;
        footprint.depths[i] = tapDepth;
        footprint.farDepth = min(footprint.farDepth, tapDepth);
        if (tapDepth > footprint.nearDepth)
        {
            footprint.nearDepth = tapDepth;
            footprint.nearTap = i;
        }
    }

    return footprint;
}

// Depth is linear across a flat surface, however steep, so only an edge bends it.
bool HasDepthEdge(Footprint footprint)
{
    float bend = 0.0;
    for (int i = 0; i < CENTRE_TAP; ++i)
    {
        const float ends = footprint.depths[i] + footprint.depths[TAPS - 1 - i];
        bend = max(bend, abs(ends - 2.0 * footprint.depths[CENTRE_TAP]));
    }

    return bend > DepthTolerance(footprint.nearDepth);
}

// Share of this pixel the near surface covers. One jittered depth frame only says near or far, so the answer is
// averaged along the surface's motion. Returns the share times its confidence, and the confidence.
float2 AccumulateCoverage(float2 uv, bool nearNow, float2 surfaceVelocity)
{
    const float2 previousUV = uv + surfaceVelocity * 0.5;
    const bool onScreen = all(previousUV >= 0.0) && all(previousUV <= 1.0);
    float2 history = 0.0;
    if (resolveParams.historyValid > 0.0 && onScreen)
        history = previousCoverage.SampleLevel(linearClamp, previousUV, 0);

    const float speed = length(surfaceVelocity * 0.5 * resolveParams.displaySize);
    const float longest = lerp(HISTORY_FRAMES, MOVING_HISTORY_FRAMES, saturate(speed * 0.125));
    const float frames = min(history.y * HISTORY_FRAMES, longest);
    const float previousShare = history.x / max(history.y, 1e-4);

    const float share = lerp(previousShare, nearNow ? 1.0 : 0.0, 1.0 / (frames + 1.0));
    const float confidence = min((frames + 1.0) / HISTORY_FRAMES, 1.0);
    return float2(share * confidence, confidence);
}

PS_OUTPUT_Coverage mainPS(PS_INPUT_UV input)
{
    const float2 emissionSize = EmissionSize();
    const float2 depthSize = DepthSize();
    const Footprint footprint = GatherFootprint(input.uv, emissionSize, depthSize);

    PS_OUTPUT_Coverage output;
    if (!HasDepthEdge(footprint))
    {
        output.color = emission.SampleLevel(linearClamp, input.uv, 0);
        output.coverage = 0.0;
        return output;
    }

    const float middle = 0.5 * (footprint.nearDepth + footprint.farDepth);
    const bool nearNow = footprint.depths[CENTRE_TAP] > middle;
    const float2 surfaceVelocity = velocity.Load(int3(footprint.surfaces[footprint.nearTap], 0));
    output.coverage = AccumulateCoverage(input.uv, nearNow, surfaceVelocity);

    // Each surface keeps its own particles: the closest taps on it, or its nearest neighbours when it has none here.
    float4 nearSum = 0.0;
    float4 farSum = 0.0;
    float nearWeight = 0.0;
    float farWeight = 0.0;
    for (int i = 0; i < TAPS; ++i)
    {
        const float2 distance = abs(float2(footprint.pixels[i]) + 0.5 - input.uv * emissionSize);
        const float2 tent = saturate(1.0 - distance);
        const float weight = tent.x * tent.y + 0.0001;
        const float4 tap = emission.Load(int3(footprint.pixels[i], 0)) * weight;
        if (footprint.depths[i] > middle)
        {
            nearSum += tap;
            nearWeight += weight;
        }
        else
        {
            farSum += tap;
            farWeight += weight;
        }
    }

    const float nearShare = output.coverage.x / output.coverage.y;
    output.color = lerp(farSum / max(farWeight, 1e-6), nearSum / max(nearWeight, 1e-6), nearShare);
    return output;
}
#endif
