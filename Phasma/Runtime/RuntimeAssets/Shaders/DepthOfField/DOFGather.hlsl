#include "../Common/Structures.hlsl"
#include "DOF.hlsl"

[[vk::push_constant]] ConstantBuffer<DOFParams> pc;

[[vk::binding(0, 0)]] Texture2D<float4> Packed; // colour, inverse depth (DOFPrepassCS)
[[vk::binding(1, 0)]] Texture2D<float> Reach;   // per tile, the largest blur that can reach it (DOFTileDilateCS)

static const float GOLDEN_ANGLE = 2.39996323;
static const float INNER_STEP = 0.5;   // dense spiral out to INNER_RADIUS: blurs of a few pixels are sampled finely
static const float INNER_RADIUS = 6.0;
static const float SEPARATE_LAYER = 1.5; // near blurs further apart than this ratio are two surfaces, not one

// Samples nearer than the focus. Each blurs over its own disk, so its share of a pixel is its weight over that area.
struct NearLayer
{
    float3 color;
    float coverage;
    float area;
};

struct Gathered
{
    float3 color;
    float total;
    NearLayer near;
    NearLayer front; // disks much wider than this pixel's own near blur: they lie over it, never average with it
};

void AddDisk(inout NearLayer layer, float3 color, float coverage, float diskRadius)
{
    layer.color += coverage * color;
    layer.coverage += coverage;
    layer.area += coverage * 2.0 / max(1.0, diskRadius * diskRadius);
}

float3 Over(float3 behind, NearLayer layer)
{
    return lerp(behind, layer.color / max(layer.coverage, 1e-6), saturate(layer.area));
}

void Gather(inout Gathered g, float4 tap, float centreInverse, float centreRadius, float radius, float weight,
            float inverseFocus, float scale)
{
    float tapRadius = BlurRadius(tap.a, inverseFocus, scale, pc);

    // A sample behind this pixel spreads over it no further than the pixel's own blur, so a sharp silhouette keeps
    // its edge instead of taking on the blurred background behind it.
    if (tap.a < centreInverse)
        tapRadius = min(tapRadius, centreRadius * 2.0);

    // A surface that is almost sharp beside this pixel's blur is its background, even on the near side of the focus.
    const bool nearCentre = centreInverse > inverseFocus;
    const float finestDisk = nearCentre ? max(0.5, centreRadius / SEPARATE_LAYER) : 0.5;
    const bool foreground = tap.a > inverseFocus && tapRadius > finestDisk;
    // Inside a defocused foreground disk, a sharp background has no tap at the
    // centre. Estimate its revealed colour from behind the disk, not the opaque centre.
    if (!foreground && nearCentre && tap.a < centreInverse)
        tapRadius = max(tapRadius, centreRadius);

    const float m = smoothstep(radius - 0.5, radius + 0.5, tapRadius);
    if (foreground && nearCentre && tapRadius > max(1.0, SEPARATE_LAYER * centreRadius))
        AddDisk(g.front, tap.rgb, weight * m, tapRadius);
    else if (foreground)
        AddDisk(g.near, tap.rgb, weight * m, tapRadius);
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
        g.near.area = max(g.near.area, 1.0 - 2.0 * g.total / (centreRadius * centreRadius));

    const float3 background = g.color / max(g.total, 1e-6);
    return Over(Over(background, g.near), g.front);
}
