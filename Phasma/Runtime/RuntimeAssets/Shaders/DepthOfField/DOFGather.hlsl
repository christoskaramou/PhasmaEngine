#include "../Common/Structures.hlsl"
#include "DOF.hlsl"

[[vk::push_constant]] ConstantBuffer<DOFParams> pc;

[[vk::binding(0, 0)]] Texture2D<float4> Packed; // colour, inverse depth (DOFPrepassCS)
[[vk::binding(1, 0)]] Texture2D<float> Reach;   // per tile, the largest blur that can reach it (DOFTileDilateCS)

static const float GOLDEN_ANGLE = 2.39996323;
static const float INNER_STEP = 0.5;   // dense spiral out to INNER_RADIUS: blurs of a few pixels are sampled finely
static const float INNER_RADIUS = 6.0;

struct Gathered
{
    float3 color;
    float total;
    float3 foreground;
    float coverage;
    float area;
};

void Gather(inout Gathered g, float4 tap, float centreInverse, float centreRadius, float radius, float weight,
            float inverseFocus, float scale)
{
    float tapRadius = BlurRadius(tap.a, inverseFocus, scale, pc);

    // A sample behind this pixel spreads over it no further than the pixel's own blur, so a sharp silhouette keeps
    // its edge instead of taking on the blurred background behind it.
    if (tap.a < centreInverse)
        tapRadius = min(tapRadius, centreRadius * 2.0);

    const bool foreground = tap.a > inverseFocus && tapRadius > 0.5;
    // Inside a defocused foreground disk, a sharp background has no tap at the
    // centre. Estimate its revealed colour from behind the disk, not the opaque centre.
    if (!foreground && centreInverse > inverseFocus && tap.a < centreInverse)
        tapRadius = max(tapRadius, centreRadius);

    const float m = smoothstep(radius - 0.5, radius + 0.5, tapRadius);
    // Normalise each foreground disk by its own area, not the tile maximum.
    if (foreground)
    {
        const float coverage = weight * m;
        g.foreground += coverage * tap.rgb;
        g.coverage += coverage;
        g.area += coverage * 2.0 / max(1.0, tapRadius * tapRadius);
    }
    else
    {
        g.color += weight * m * tap.rgb;
        g.total += weight * m;
    }
}

float4 Tap(int2 pixel, float angle, float radius, int2 last)
{
    const int2 texel = int2(round(float2(pixel) + float2(cos(angle), sin(angle)) * radius));
    return Packed.Load(int3(clamp(texel, int2(0, 0), last), 0));
}

float3 DepthOfField(int2 pixel, float4 centre, int2 size)
{
    if ((pc.flags & DOF_PERSPECTIVE) == 0u) // an orthographic camera has no lens
        return centre.rgb;

    // Half a pixel past the largest blur in range: the smoothstep edge of its disk still counts.
    const float reach = Reach.Load(int3(pixel / DOF_TILE, 0)) + 0.5;
    const float inverseFocus = InverseFocus(Packed.Load(int3(size / 2, 0)).a, pc);
    const float scale = BlurPerInverseDepth(inverseFocus, pc);
    const float centreRadius = BlurRadius(centre.a, inverseFocus, scale, pc);
    const int2 last = size - 1;

    Gathered g = (Gathered)0;
    Gather(g, centre, centre.a, centreRadius, 0.0, INNER_STEP, inverseFocus, scale);

    // Equal-area spirals (r^2 grows by 2 * step per sample), each sample weighted by the area it stands for, so the
    // two densities add up to a uniform disk; the outer one spreads its samples over this tile's reach only.
    float angle = 0.0;
    float radius = INNER_STEP;
    const float innerEnd = min(INNER_RADIUS, reach);
    while (radius < innerEnd)
    {
        Gather(g, Tap(pixel, angle, radius, last), centre.a, centreRadius, radius, INNER_STEP, inverseFocus, scale);
        radius += INNER_STEP / radius;
        angle += GOLDEN_ANGLE;
    }

    // Scale tap count with disk area; integrate each annulus at its equal-area midpoint.
    const float start2 = innerEnd * innerEnd;
    const float area2 = max(0.0, reach * reach - start2);
    const uint taps = min(pc.outerSamples, uint(ceil(area2)));
    const float outerStep = area2 / (2.0 * max(1u, taps));
    for (uint i = 0; i < taps; ++i)
    {
        radius = sqrt(start2 + (2.0 * float(i) + 1.0) * outerStep);
        Gather(g, Tap(pixel, angle, radius, last), centre.a, centreRadius, radius, outerStep, inverseFocus, scale);
        angle += GOLDEN_ANGLE;
    }

    // Overlapping near layers can underfill the aperture even with no background visible.
    // Limit the reveal to the background actually sampled inside the centre disk.
    if (centre.a > inverseFocus && centreRadius > 0.5)
        g.area = max(g.area, 1.0 - 2.0 * g.total / (centreRadius * centreRadius));

    const float3 background = g.color / max(g.total, 1e-6);
    const float3 foreground = g.foreground / max(g.coverage, 1e-6);
    return lerp(background, foreground, saturate(g.area));
}
