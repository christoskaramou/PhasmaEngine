#ifndef PROBE_VOLUME_H
#define PROBE_VOLUME_H
#define GI_MAX_CASCADES 4 // GlobalIlluminationPass::kCascades
#if defined(SCREEN_PROBES) || defined(REFLECTIONS)
#define GI_AFTER_UPDATE 1 // traced after GlobalIlluminationPass: its atlases already hold this frame
#endif
// Literal bindings let the DX12 source reflector recover register spaces.
#if defined(GI_LIGHTING) && defined(PE_WEB_PROFILE)
// The web profile's lighting reads a static bake from the desktop (GlobalIlluminationPass::BakeProbes): set 3 is push
// constants there, and one rgba16f atlas holds both maps, so GI costs one of WebGPU's guaranteed 16 textures.
[[vk::binding(14, 0)]] cbuffer ProbeBakedVolume
{
    float4 gi_originSpacing[4];
    float4 gi_historyOriginSpacing[4];
    float4 gi_spacing[4];
    uint gi_gridSize;
    uint gi_rayCount;
    uint gi_frame;
    uint gi_reset;
    uint gi_cascadeCount;
    float gi_intensity;
    float gi_hysteresis;
    uint gi_tracedVisibility;
};
[[vk::binding(15, 0)]] Texture2D<float4> gi_irradiance;
[[vk::binding(16, 0)]] SamplerState gi_sampler;
#define gi_distance gi_irradiance
#define GI_DISTANCE_PROBE ProbeCascadeProbes() // distance fills the band one cascade below irradiance
#define GI_VARIANCE(moments) ((moments).y * (moments).y) // mean and deviation: 16-bit moments cannot subtract

float4 ScreenProbeIrradianceAt(float2 uv)
{
    return 0.0.xxxx;
}

float4 ScreenReflectionsAt(float2 uv)
{
    return 0.0.xxxx;
}
#else
#ifdef GI_LIGHTING
// Desktop binds the packed bake to both live atlas slots when no rays can be traced.
#define GI_DISTANCE_PROBE (gi_rayCount == 0 ? ProbeCascadeProbes() : 0u)
#define GI_VARIANCE(m) (gi_rayCount == 0 ? (m).y * (m).y : (m).y - (m).x * (m).x)
#else
#define GI_DISTANCE_PROBE 0
#define GI_VARIANCE(moments) ((moments).y - (moments).x * (moments).x)
#endif
#ifdef GI_LIGHTING
[[vk::binding(0, 3)]] cbuffer ProbeLightingVolume
{
    float4 gi_originSpacing[4];        // per cascade: xyz origin, w its smallest spacing
    float4 gi_historyOriginSpacing[4]; // last frame's
    float4 gi_spacing[4];              // per cascade: xyz spacing; w = 1 when the volume follows the camera
    uint gi_gridSize;
    uint gi_rayCount;
    uint gi_frame;
    uint gi_reset;
    uint gi_cascadeCount;
    float gi_intensity;
    float gi_hysteresis;
    uint gi_tracedVisibility; // gi_traced_visibility: GI_TRACED_VISIBILITY hits trace each probe
};
[[vk::binding(1, 3)]] Texture2D<float4> gi_lightingIrradiance;
[[vk::binding(2, 3)]] Texture2D<float4> gi_lightingDistance;
[[vk::binding(3, 3)]] SamplerState gi_lightingSampler;
[[vk::binding(4, 3)]] Texture2D<float4> gi_screenIrradiance; // ScreenProbePass: rgb irradiance, a = coverage
[[vk::binding(5, 3)]] Texture2D<float4> gi_reflections; // RGB radiance, signed history count: 0 miss, negative fades to IBL
#define gi_irradiance gi_lightingIrradiance
#define gi_distance gi_lightingDistance
#define gi_sampler gi_lightingSampler

float4 ScreenTexelAt(Texture2D<float4> image, float2 uv)
{
    uint width, height;
    image.GetDimensions(width, height);
    return image.Load(int3(uv * float2(width, height), 0));
}

float4 ScreenProbeIrradianceAt(float2 uv)
{
    return ScreenTexelAt(gi_screenIrradiance, uv);
}

float4 ScreenReflectionsAt(float2 uv)
{
    return ScreenTexelAt(gi_reflections, uv);
}
#elif defined(GI_PROBES) || defined(GI_SHADING)
[[vk::binding(0, 2)]] cbuffer ProbeTraceVolume
{
    float4 gi_originSpacing[4];        // per cascade: xyz origin, w its smallest spacing
    float4 gi_historyOriginSpacing[4]; // last frame's
    float4 gi_spacing[4];              // per cascade: xyz spacing; w = 1 when the volume follows the camera
    uint gi_gridSize;
    uint gi_rayCount;
    uint gi_frame;
    uint gi_reset;
    uint gi_cascadeCount;
    float gi_intensity;
    float gi_hysteresis;
    uint gi_tracedVisibility; // gi_traced_visibility: GI_TRACED_VISIBILITY hits trace each probe
};
[[vk::binding(1, 2)]] Texture2D<float4> gi_traceIrradiance;
[[vk::binding(2, 2)]] Texture2D<float4> gi_traceDistance;
[[vk::binding(3, 2)]] SamplerState gi_traceSampler;
#ifdef GI_PROBES
[[vk::binding(4, 2)]] Texture2D<float4> gi_rayDirections; // xyz direction, w pdf (ProbeSample.hlsl)
#endif
#if defined(GI_PROBES) && !defined(GI_AFTER_UPDATE)
[[vk::image_format("rgba16f")]][[vk::binding(5, 2)]] RWTexture2D<float4> gi_farRays; // rgb far-field radiance, a < 0: none
#endif
#define gi_sampler gi_traceSampler
#define gi_irradiance gi_traceIrradiance
#define gi_distance gi_traceDistance
#else
[[vk::binding(8, 0)]] cbuffer ProbeVolume
{
    float4 gi_originSpacing[4];        // per cascade: xyz origin, w its smallest spacing
    float4 gi_historyOriginSpacing[4]; // last frame's
    float4 gi_spacing[4];              // per cascade: xyz spacing; w = 1 when the volume follows the camera
    uint gi_gridSize;
    uint gi_rayCount;
    uint gi_frame;
    uint gi_reset;
    uint gi_cascadeCount;
    float gi_intensity;
    float gi_hysteresis;
    uint gi_tracedVisibility; // gi_traced_visibility: GI_TRACED_VISIBILITY hits trace each probe
};
[[vk::binding(1, 0)]] Texture2D<float4> gi_irradiance;
[[vk::binding(2, 0)]] Texture2D<float4> gi_distance;
[[vk::binding(9, 0)]] SamplerState gi_sampler;
#endif
#endif

// Probes are numbered across cascades: cascade x gridSize^3 + the probe's cell in that cascade. The atlases stack the
// cascades downward in the same order.
uint ProbeCascadeProbes()
{
    return gi_gridSize * gi_gridSize * gi_gridSize;
}

uint ProbeCount()
{
    return ProbeCascadeProbes() * gi_cascadeCount;
}

uint ProbeCascade(uint probe)
{
    return probe / ProbeCascadeProbes();
}

// Whole rows only: keep the complete importance distribution and fixed relocation set.
// Only unchanged outer cascades at Low/Medium can coast; never defer scrolling, baking or resets.
bool ProbeReuseRow(uint probe)
{
    if (gi_reset != 0 || gi_rayCount >= 256 || gi_rayCount == 0)
        return false;

    uint cascade = ProbeCascade(probe);
    if (cascade < 2 || any(gi_originSpacing[cascade].xyz != gi_historyOriginSpacing[cascade].xyz))
        return false;

    uint period = gi_rayCount == 96 && cascade == 3 ? 4 : 2;
    return (gi_frame + probe) % period != 0;
}

uint3 ProbeCell(uint probe)
{
    uint local = probe % ProbeCascadeProbes();
    return uint3(local % gi_gridSize, (local / gi_gridSize) % gi_gridSize, local / (gi_gridSize * gi_gridSize));
}

uint ProbeIndex(uint cascade, uint3 cell)
{
    return cascade * ProbeCascadeProbes() + cell.x + gi_gridSize * (cell.y + gi_gridSize * cell.z);
}

float ProbeLargestSpacing(uint cascade)
{
    float3 spacing = gi_spacing[cascade].xyz;
    return max(spacing.x, max(spacing.y, spacing.z));
}

float3 ProbeGridPosition(float3 origin, float3 cell, float3 spacing)
{
    // Keep the ray origin and the history comparison on the same float grid.
    precise float3 position = origin + cell * spacing;
    return position;
}

float3 ProbePosition(uint probe)
{
    uint cascade = ProbeCascade(probe);
    return ProbeGridPosition(gi_originSpacing[cascade].xyz, float3(ProbeCell(probe)), gi_spacing[cascade].xyz);
}

float ProbeMaxDistance(uint cascade)
{
    return 16.0 * ProbeLargestSpacing(cascade);
}

float ProbeNormalBias(uint cascade)
{
    return 0.1 * gi_originSpacing[cascade].w;
}

float3 ProbeOrigin(uint cascade, bool history)
{
    return history ? gi_historyOriginSpacing[cascade].xyz : gi_originSpacing[cascade].xyz;
}

// The finest cascade whose probes surround `position` (none: GI_MAX_CASCADES) and how far, in cells, the point is from
// its boundary. Cascades are nested around the camera, so each coarser one contains the finer ones.
uint ProbeCascadeAt(float3 position, bool history, out float edge)
{
    edge = 0.0;
    for (uint cascade = 0; cascade < gi_cascadeCount; ++cascade)
    {
        float3 grid = (position - ProbeOrigin(cascade, history)) / gi_spacing[cascade].xyz;
        if (all(grid >= 0.0) && all(grid <= float(gi_gridSize - 1)))
        {
            float3 distance = min(grid, float(gi_gridSize - 1) - grid);
            edge = min(distance.x, min(distance.y, distance.z));
            return cascade;
        }
    }
    return GI_MAX_CASCADES;
}

// DDGI's fixed rays (RTXGI's DDGI_NUM_FIXED_RAYS): a probe's first PROBE_FIXED_RAYS rays keep these directions every
// frame, a spherical Fibonacci set that never rotates, and only relocation reads them (ProbeUpdate.hlsl). A probe in
// the same scene then steps the same way in every run, whatever frames it saw; from the rotated, importance-sampled
// rays its offset depended on them. Irradiance and visibility keep the other gi_rayCount - PROBE_FIXED_RAYS rays.
#define PROBE_FIXED_RAYS 32

float3 ProbeFixedRayDirection(uint ray)
{
    const float z = 1.0 - 2.0 * (float(ray) + 0.5) / float(PROBE_FIXED_RAYS);
    const float angle = float(ray) * 2.399963229728653;
    const float radius = sqrt(max(0.0, 1.0 - z * z));
    return float3(radius * cos(angle), radius * sin(angle), z);
}

#define PROBE_RADIANCE_SIZE 16

// Where a cascade's far-field rays start (the radiance cache screen probes hand over to): past the probe's
// interpolation footprint, so the cache never shows what lies between the probe and a nearby surface.
float ProbeFarFieldStart(uint cascade)
{
    return 1.75 * ProbeLargestSpacing(cascade);
}

// Hit radiance as the probe averages use it: a 16-bit ray target can hold Inf (or NaN) from very bright hits.
float3 ProbeFiniteRadiance(float3 radiance)
{
    return all(isfinite(radiance)) ? clamp(radiance, 0.0, 10000.0) : 0.0.xxx;
}

// A probe's 16x16 tile in the radiance atlas (8 probes per row, like the 8x8 irradiance tiles).
uint2 ProbeRadianceTile(uint probe)
{
    return uint2(probe % gi_gridSize, probe / gi_gridSize) * PROBE_RADIANCE_SIZE;
}

// Where a probe's history lives after its cascade scrolled with the camera; false when there is none to use.
bool ProbeHistoryIndex(uint probe, out uint oldProbe)
{
    oldProbe = 0;
    if ((gi_reset & 1u) != 0)
        return false;
    uint cascade = ProbeCascade(probe);

    float3 origin = gi_originSpacing[cascade].xyz;
    float3 previous = gi_historyOriginSpacing[cascade].xyz;
    if (all(origin == previous))
    {
        oldProbe = probe;
        return true;
    }

    float3 spacing = gi_spacing[cascade].xyz;
    float3 cell = float3(ProbeCell(probe));
    float3 oldCell = cell + round((origin - previous) / spacing);
    if (!all(oldCell >= 0.0) || !all(oldCell < float(gi_gridSize)))
        return false;

    // At wide coordinates rounding varies per cell. Compare the actual probe positions,
    // not just the origin shift, allowing roundoff up to 1% of a cell.
    float3 position = ProbeGridPosition(origin, cell, spacing);
    float3 oldPosition = ProbeGridPosition(previous, oldCell, spacing);
    if (!all(abs(position - oldPosition) <= 0.01 * spacing))
        return false;

    oldProbe = ProbeIndex(cascade, uint3(oldCell));
    return true;
}

float2 ProbeOctEncode(float3 direction)
{
    direction /= dot(abs(direction), 1.0.xxx);
    float2 uv = direction.xy;
    if (direction.z < 0.0)
        uv = (1.0 - abs(uv.yx)) * float2(uv.x >= 0.0 ? 1.0 : -1.0, uv.y >= 0.0 ? 1.0 : -1.0);
    return uv * 0.5 + 0.5;
}

// Unnormalised octahedron point of a [0,1]^2 map position: |p|^3 converts area in [-1,1]^2 to solid angle
// (d omega = dA / |p|^3), so octahedral map texels are not equal-area.
float3 ProbeOctPoint(float2 uv)
{
    float2 xy = uv * 2.0 - 1.0;
    float3 p = float3(xy, 1.0 - abs(xy.x) - abs(xy.y));
    if (p.z < 0.0)
        p.xy = (1.0 - abs(p.yx)) * float2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);
    return p;
}

#include "ProbeRandom.hlsl"

float3 ProbeOctDecode(float2 uv)
{
    float2 xy = uv * 2.0 - 1.0;
    float3 direction = float3(xy, 1.0 - abs(xy.x) - abs(xy.y));
    if (direction.z < 0.0)
        direction.xy = (1.0 - abs(direction.yx)) * float2(direction.x >= 0.0 ? 1.0 : -1.0,
                                                         direction.y >= 0.0 ? 1.0 : -1.0);
    return normalize(direction);
}

// DDGI probe relocation (ProbeUpdate.hlsl): each probe's offset from its grid point lives in the irradiance atlas's
// column past the tiles, one row per probe (a tile row is 8 texel rows of gridSize <= 8 probes).
uint2 ProbeOffsetTexel(uint probe)
{
    return uint2(gi_gridSize * 8, probe);
}

float3 ProbeOffset(uint probe)
{
    return gi_irradiance.Load(int3(ProbeOffsetTexel(probe), 0)).xyz;
}

float4 ProbeSample(Texture2D<float4> atlas, uint probe, float3 direction)
{
    float2 tile = float2(probe % gi_gridSize, probe / gi_gridSize) * 8.0;
    float2 dimensions = float2(gi_gridSize * 8 + 1, gi_gridSize * gi_gridSize * 8 * GI_MAX_CASCADES);
    float2 uv = (tile + ProbeOctEncode(direction) * 6.0 + 1.0) / dimensions;
    return atlas.SampleLevel(gi_sampler, uv, 0);
}

// Irradiance from one cascade's 8 probes around the normal-biased point (trilinear x facing x visibility); a = 1 when
// any probe counted. With GI_TRACED_VISIBILITY and gi_tracedVisibility set, a ray from the viewpoint to each probe
// decides its visibility, since the distance moments leak through thin floors near a probe's horizon; a blocked probe
// keeps 0.001 of its moments' visibility, so a point whose probes are all blocked (contact gaps) falls back to them.
float4 ProbeCascadeIrradiance(uint cascade, float3 position, float3 normal, bool history)
{
    float3 origin = ProbeOrigin(cascade, history);
    float3 spacing = gi_spacing[cascade].xyz;
    float3 biased = position + normal * ProbeNormalBias(cascade);
#ifdef GI_TRACED_VISIBILITY
    float3 viewpoint = biased;
    const bool traceProbes = gi_tracedVisibility != 0 && rt_traceProbeVisibility;
    // In a gap narrower than the bias (a sphere's underside near where it rests on a floor) the biased point lies
    // inside the floor, where every probe is blocked: a hard-edged dark ellipse around mirrored contacts. There the
    // bias halves until the normal ray is clear (up to 3 more rays, only in such gaps); 2 mm off the surface, facets
    // left jagged patches (2026-11-05).
    if (traceProbes && TraceVisibility(position, normal, ProbeNormalBias(cascade)) < 0.5)
    {
        float clear = 0.5 * ProbeNormalBias(cascade);
        [loop] for (uint halving = 0; halving < 3; ++halving)
        {
            if (TraceVisibility(position, normal, clear) >= 0.5)
                break;

            clear *= 0.5;
        }

        biased = position + normal * clear;
        viewpoint = biased;

        // Deep in the gap every probe is still blocked (a hard-edged dark patch in the mirror, 2026-12-25), so probes are
        // seen from outside it: up to one cell along the surface toward the ray's origin, where the gap opens.
        const float3 back = -gi_originSpacing[cascade].w * WorldRayDirection();
        const float3 slide = back - normal * dot(back, normal);
        const float reach = length(slide);
        if (reach > 0.0001 && TraceVisibility(biased, slide / reach, reach) >= 0.5)
            viewpoint += slide;
    }
#endif
    float3 grid = clamp((biased - origin) / spacing, 0.0, float(gi_gridSize - 1));
    uint3 base = min(uint3(grid), gi_gridSize - 2);
    float3 fraction = saturate(grid - float3(base));
    float3 irradiance = 0.0.xxx;
    float totalWeight = 0.0;
#ifdef GI_TRACED_VISIBILITY
    // ponytail: [loop] even when gi_tracedVisibility is 0 (Full RT +0.03 ms mean, within noise); split off an unrolled
    // loop without the trace if that ever measures above noise.
    [loop] // unrolled, the traces of 8 corners x 2 cascades x call sites took minutes to compile (2026-10-20)
#else
    [unroll]
#endif
    for (uint corner = 0; corner < 8; ++corner)
    {
        uint3 offset = uint3(corner & 1, (corner >> 1) & 1, (corner >> 2) & 1);
        uint3 cell = base + offset;
        uint probe = ProbeIndex(cascade, cell);
        float3 probePosition = origin + float3(cell) * spacing + ProbeOffset(probe);
        float3 toSurface = biased - probePosition;
        float distance = length(toSurface);
        float3 direction = distance > 0.0001 ? toSurface / distance : normal;
        float2 moments = ProbeSample(gi_distance, probe + GI_DISTANCE_PROBE, direction).xy;
        float variance = max(GI_VARIANCE(moments), 0.0001);
        float delta = max(distance - moments.x, 0.0);
        float visibility = variance / (variance + delta * delta);
        visibility = visibility * visibility * visibility;
        float3 trilinear = lerp(1.0 - fraction, fraction, float3(offset));
        float weight = trilinear.x * trilinear.y * trilinear.z;
        float facing = saturate(dot(normal, -direction) * 0.5 + 0.5);
        float4 sample = ProbeSample(gi_irradiance, probe, normal);
#ifdef GI_TRACED_VISIBILITY
        // Not from the hit itself: each facet of a tessellated surface flipped probes near its tangent plane, a
        // stair-stepped seam (2026-10-27).
        const float3 toProbe = probePosition - viewpoint;
        const float probeDistance = length(toProbe);
        if (traceProbes && weight * sample.a > 0.0 && probeDistance > 0.0001)
            visibility = max(TraceVisibility(viewpoint, toProbe / probeDistance, probeDistance), 0.001 * visibility);
#endif

        weight *= max(0.05, facing * facing) * visibility;
        weight *= sample.a;
        irradiance += sample.rgb * weight;
        totalWeight += weight;
    }

    // Any weight counts: where every traced visibility fails (a sphere's underside at its contact) only the 0.001 x
    // moments weights remain, and a 1e-5 cutoff turned them into a hard-edged black blob in reflections (2026-11-06).
    return totalWeight > 0.0 ? float4(irradiance / totalWeight, 1.0) : 0.0.xxxx;
}

// rgb irradiance; a = how much it replaces environment lighting (0 outside every cascade).
float4 ProbeLighting(float3 position, float3 normal)
{
    if (gi_gridSize < 2 || gi_cascadeCount == 0)
        return 0.0.xxxx;
    bool history = false;
#if defined(GI_PROBES) && !defined(GI_AFTER_UPDATE)
    // Ray feedback reads last frame's atlas; lighting (and passes traced after GI) reads the atlas updated this frame.
    if ((gi_reset & 1u) != 0)
        return 0.0.xxxx;
    history = true;
#endif
    float edge;
    uint cascade = ProbeCascadeAt(position, history, edge);
    if (cascade >= gi_cascadeCount)
        return 0.0.xxxx;
    float4 lit = ProbeCascadeIrradiance(cascade, position, normal, history);
    // Over a cascade's outer cell the next, coarser cascade takes over; the last one fades into environment lighting
    // when the volume follows the camera (a volume fitted to the scene covers every surface).
    float inside = smoothstep(0.0, 1.0, edge);
    if (inside >= 1.0)
        return lit;
    if (cascade + 1 < gi_cascadeCount)
    {
        float4 next = ProbeCascadeIrradiance(cascade + 1, position, normal, history);
        if (lit.a <= 0.0)
            return next;
        return next.a > 0.0 ? float4(lerp(next.rgb, lit.rgb, inside), 1.0) : lit;
    }
    return float4(lit.rgb, gi_spacing[cascade].w > 0.0 ? inside * lit.a : lit.a);
}
#endif
