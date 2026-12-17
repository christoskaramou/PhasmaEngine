#ifndef LIGHT_H_
#define LIGHT_H_

#include "../Common/Common.hlsl"
#include "../Common/Structures.hlsl"
#include "../Common/IBL.hlsl"
#include "PBR.hlsl"
#define GI_LIGHTING 1
#include "../GlobalIllumination/ProbeVolume.hlsl"
#include "../GlobalIllumination/ReflectionFade.hlsl"
#include "Material.hlsl"
#ifndef PE_WEB_PROFILE
#include "../Shadows/VsmCommon.hlsl"
#endif

#ifndef FORWARD_PLUS_TILE_SIZE
#define FORWARD_PLUS_TILE_SIZE 16
#endif

#ifndef FORWARD_PLUS_MAX_LIGHTS_PER_TILE
#define FORWARD_PLUS_MAX_LIGHTS_PER_TILE 128
#endif

[[vk::push_constant]] PushConstants_Lighting pc;

// Set 0
TexSamplerDecl(0, 0, Depth)
TexSamplerDecl(1, 0, Normal)
TexSamplerDecl(2, 0, Albedo)
TexSamplerDecl(3, 0, MetRough)
[[vk::binding(4, 0)]] cbuffer LightSystemUBO : register(b4, space0)
{

    uint cb_numDirectionalLights;
    uint cb_numPointLights;
    uint cb_numSpotLights;
    uint cb_numAreaLights;
    uint cb_offsetDirectionalLights;
    uint cb_offsetPointLights;
    uint cb_offsetSpotLights;
    uint cb_offsetAreaLights;
};
TexSamplerDecl(5, 0, Ssao)
TexSamplerDecl(6, 0, Emission)
[[vk::binding(7, 0)]] cbuffer PassUBO : register(b7, space0)
{
    float4x4    cb_invViewProj;
    float4      cb_camPos;
    float4      cb_camForward; // xyz: direction, w: depth clear value
    uint        cb_ssao;
    uint        cb_ssr;
    uint        cb_IBL;
    float       cb_IBL_intensity;
    uint        cb_shadows;
    uint        cb_use_Disney_PBR;
    uint        cb_orthographicCamera;
    float       cb_skyboxTanHalfFovY;
    float       cb_physicalPointFalloff;
    uint        cb_forwardPlus;
    float       cb_fogDensity; // 0 = fog off
    float       cb_fogStart;
    uint        cb_linearColor; // albedo target holds sRGB-encoded albedo
    uint        cb_screenProbes; // opaque pass reads ScreenProbePass irradiance (gi_screenIrradiance)
    uint        cb_reflections; // opaque pass reads ReflectionPass radiance (gi_reflections)
};
TexSamplerDecl(8, 0, Transparency)
TexSamplerDecl(9, 0, LutIBL)
[[vk::binding(10, 0)]] ByteAddressBuffer LightsBuffer;
[[vk::binding(11, 0)]] StructuredBuffer<uint4> ForwardPlusTileLightData;
[[vk::binding(12, 0)]] StructuredBuffer<uint> ForwardPlusPointLightIndices;
[[vk::binding(13, 0)]] StructuredBuffer<uint> ForwardPlusSpotLightIndices;

// Set 1
[[vk::binding(0, 1)]] cbuffer shadow_buffer {float4x4 cb_cascades[SHADOWMAP_CASCADES];};
#ifdef PE_WEB_PROFILE
// Decision 10: WebGPU has no texture arrays here, so each cascade's depth and tint maps get their own binding: depth maps
// at set-1 bindings 3-6, tint maps at 7-10 (LightPass binds them; ApplyWebProfileSettings caps the cascades at 4).
[[vk::binding(3, 1)]] Texture2D ShadowDepth0;
[[vk::binding(7, 1)]] Texture2D ShadowTint0;
#if SHADOWMAP_CASCADES > 1
[[vk::binding(4, 1)]] Texture2D ShadowDepth1;
[[vk::binding(8, 1)]] Texture2D ShadowTint1;
#endif
#if SHADOWMAP_CASCADES > 2
[[vk::binding(5, 1)]] Texture2D ShadowDepth2;
[[vk::binding(9, 1)]] Texture2D ShadowTint2;
#endif
#if SHADOWMAP_CASCADES > 3
[[vk::binding(6, 1)]] Texture2D ShadowDepth3;
[[vk::binding(10, 1)]] Texture2D ShadowTint3;
#endif
#else
[[vk::binding(1, 1)]] Texture2D Shadow[SHADOWMAP_CASCADES * 2]; // depth maps, then ShadowPass's tint maps
#endif
[[vk::binding(2, 1)]] SamplerComparisonState sampler_Shadow;
#ifndef PE_WEB_PROFILE
static const uint VSM_MAX_SPOT_LIGHTS = 4u;
static const uint VSM_SPOT_PAGES_PER_AXIS = 4u;
static const uint VSM_SPOT_PAGES_PER_LEVEL = 16u;
static const uint VSM_SPOT_VIRTUAL_SIZE = 512u;
static const uint VSM_SPOT_PAGE_TABLE_OFFSET = VSM_TOTAL_VIRTUAL_PAGES;
static const uint VSM_MAX_POINT_LIGHTS = 4u;
static const uint VSM_POINT_FACES_PER_LIGHT = 6u;
static const uint VSM_POINT_MAX_FACES = VSM_MAX_POINT_LIGHTS * VSM_POINT_FACES_PER_LIGHT;
static const uint VSM_POINT_PAGES_PER_AXIS = 4u;
static const uint VSM_POINT_PAGES_PER_LEVEL = 16u;
static const uint VSM_POINT_VIRTUAL_SIZE = 512u;
static const uint VSM_POINT_PAGE_TABLE_OFFSET =
    VSM_SPOT_PAGE_TABLE_OFFSET + VSM_MAX_SPOT_LIGHTS * VSM_SPOT_PAGES_PER_LEVEL;

[[vk::binding(11, 1)]] cbuffer vsm_buffer
{
    uint vsmEnabled;
    uint vsmScreenWidth;
    uint vsmScreenHeight;
    float vsmMarkMarginTexels;
    float4 vsmCameraPos;
    float4x4 vsmInvViewProj;
    float4 vsmLevelParams[VSM_CLIPMAP_COUNT];
    float4x4 vsmViewProj[VSM_CLIPMAP_COUNT];
    float4 vsmCamForward;
    uint vsmSpotCount;
    uint vsmPointLightCount;
    float vsmPointNormalBias;
    float vsmPointFilterRadius;
    float4 vsmSpotParams[VSM_MAX_SPOT_LIGHTS];
    float4x4 vsmSpotViewProj[VSM_MAX_SPOT_LIGHTS];
    float4 vsmPointPosRange[VSM_MAX_POINT_LIGHTS];
    float4 vsmPointParams[VSM_MAX_POINT_LIGHTS];
    float4x4 vsmPointFaceViewProj[VSM_POINT_MAX_FACES];
};
[[vk::binding(12, 1)]] StructuredBuffer<uint> VsmPageTable;
[[vk::binding(13, 1)]] Texture2D VsmPhysicalAtlas;
[[vk::binding(14, 1)]] Texture2D<float4> LocalShadowTint;
#endif

 // Set 2
 CubeSamplerDecl(0, 2, Cube)

// Helper functions for loading lights
DirectionalLight LoadDirectionalLight(uint index)
{
    uint offset = cb_offsetDirectionalLights + index * 48;
    DirectionalLight light;
    light.color = asfloat(LightsBuffer.Load4(offset));
    light.position = asfloat(LightsBuffer.Load4(offset + 16));
    light.rotation = asfloat(LightsBuffer.Load4(offset + 32));
    return light;
}

PointLight LoadPointLight(uint index)
{
    uint offset = cb_offsetPointLights + index * 32;
    PointLight light;
    light.color = asfloat(LightsBuffer.Load4(offset));
    light.position = asfloat(LightsBuffer.Load4(offset + 16));
    return light;
}

SpotLight LoadSpotLight(uint index)
{
    uint offset = cb_offsetSpotLights + index * 64;
    SpotLight light;
    light.color = asfloat(LightsBuffer.Load4(offset));
    light.position = asfloat(LightsBuffer.Load4(offset + 16));
    light.rotation = asfloat(LightsBuffer.Load4(offset + 32));
    light.params = asfloat(LightsBuffer.Load4(offset + 48));
    return light;
}

AreaLight LoadAreaLight(uint index)
{
    uint offset = cb_offsetAreaLights + index * 64;
    AreaLight light;
    light.color = asfloat(LightsBuffer.Load4(offset));
    light.position = asfloat(LightsBuffer.Load4(offset + 16));
    light.rotation = asfloat(LightsBuffer.Load4(offset + 32));
    light.size = asfloat(LightsBuffer.Load4(offset + 48));
    return light;
}

// The orthographic scene uses a perspective sky. Read the unprojection axes directly:
// subtracting two world positions loses the sky basis far from the origin.
float3 OrthoSkyDirection(float2 uv)
{
    const float2 ndc = UvToNdc(uv);
    const float3 right = cb_invViewProj[0].xyz;
    const float3 up = cb_invViewProj[1].xyz;
    const float aspect = length(right) / max(length(up), FLT_EPSILON);
    const float tanHalfFovY = max(cb_skyboxTanHalfFovY, FLT_EPSILON);

    return normalize(cb_camForward.xyz +
                     normalize(right) * ndc.x * aspect * tanHalfFovY +
                     normalize(up) * ndc.y * tanHalfFovY);
}

uint2 ForwardPlusFramebufferSize()
{
    return uint2(max(1.0f, pc.framebufferSize.x), max(1.0f, pc.framebufferSize.y));
}

uint2 ForwardPlusTileCounts()
{
    uint2 size = ForwardPlusFramebufferSize();
    return (size + FORWARD_PLUS_TILE_SIZE - 1) / FORWARD_PLUS_TILE_SIZE;
}

uint ForwardPlusTileIndex(float2 uv)
{
    uint2 framebufferSize = ForwardPlusFramebufferSize();
    uint2 pixel = min(uint2(uv * pc.framebufferSize), framebufferSize - 1);
    uint2 tile = pixel / FORWARD_PLUS_TILE_SIZE;
    uint2 tileCounts = ForwardPlusTileCounts();
    tile = min(tile, tileCounts - 1);
    return tile.y * tileCounts.x + tile.x;
}

bool ClusterContains(uint entry, uint slice)
{
    return slice >= ((entry >> 16) & 255u) && slice <= (entry >> 24);
}

uint ForwardPlusListBase(uint tileIndex)
{
    return tileIndex * FORWARD_PLUS_MAX_LIGHTS_PER_TILE;
}

static const float2 poissonDisk[8] = {
    float2(0.493393f, 0.394269f),
    float2(0.798547f, 0.885922f),
    float2(0.247322f, 0.92645f),
    float2(0.0514542f, 0.140782f),
    float2(0.831843f, 0.00955229f),
    float2(0.428632f, 0.0171514f),
    float2(0.015656f, 0.749779f),
    float2(0.758385f, 0.49617f)
};

#define POISSON_SAMPLES 8

float ShadowProjLinear(Texture2D shadowTex, SamplerComparisonState sampler_shadow, float4 sc, float offsetScaled)
{
    float2 pixelPos = sc.xy * SHADOWMAP_SIZE + 0.5f;
    float2 f        = frac(pixelPos);
    float2 pos      = (pixelPos - f) * SHADOWMAP_TEXEL_SIZE;
    float dx        = offsetScaled;
    float dy        = offsetScaled;

    float tlTexel   = shadowTex.SampleCmpLevelZero(sampler_shadow, float2((pos + float2(-dx, +dy)) / sc.w), sc.z);
    float trTexel   = shadowTex.SampleCmpLevelZero(sampler_shadow, float2((pos + float2(+dx, +dy)) / sc.w), sc.z);
    float blTexel   = shadowTex.SampleCmpLevelZero(sampler_shadow, float2((pos + float2(-dx, -dy)) / sc.w), sc.z);
    float brTexel   = shadowTex.SampleCmpLevelZero(sampler_shadow, float2((pos + float2(+dx, -dy)) / sc.w), sc.z);

    float mixA      = lerp(tlTexel, trTexel, f.x);
    float mixB      = lerp(blTexel, brTexel, f.x);

    return lerp(mixA, mixB, 1 - f.y);
}

float FilterPoisson(float4 sc, Texture2D shadowTex, SamplerComparisonState sampler_shadow)
{
    float offsetScaled = max(pc.shadow_filter_radius, 0.0f) * SHADOWMAP_TEXEL_SIZE;
    float shadowFactor = 0.0;

    for (int i = 0; i < POISSON_SAMPLES; i++)
        shadowFactor += ShadowProjLinear(shadowTex, sampler_shadow, float4(sc.xy + poissonDisk[i] * offsetScaled, sc.z, sc.w), offsetScaled);

    return shadowFactor / POISSON_SAMPLES;
}

#ifndef PE_WEB_PROFILE
bool ShadowGatherFootprint(float4 sc, float offsetScaled, out float2 middle)
{
    // Bound the outermost ShadowProjLinear samples in texels, including its snap and second offset.
    // SHADOWMAP_TEXEL_SIZE is rounded by the host, so don't assume it is exactly 1 / SHADOWMAP_SIZE.
    const float2 first = floor((sc.xy - offsetScaled) * SHADOWMAP_SIZE + 0.5f);
    const float2 last = floor((sc.xy + offsetScaled) * SHADOWMAP_SIZE + 0.5f);
    const float2 lo = (first * SHADOWMAP_TEXEL_SIZE - offsetScaled) * SHADOWMAP_SIZE;
    const float2 hi = (last * SHADOWMAP_TEXEL_SIZE + offsetScaled) * SHADOWMAP_SIZE;
    middle = round(0.5f * (lo + hi));

    // Stay inside the outer texel centres (2.5) with room for coordinate rounding.
    return sc.w == 1.0f && all(max(middle - lo, hi - middle) <= 2.375f);
}
#endif

float FilterPCF(float4 sc, Texture2D shadowTex, SamplerComparisonState sampler_shadow)
{
    float offsetScaled  = max(pc.shadow_filter_radius, 0.0f) * SHADOWMAP_TEXEL_SIZE;
    // Wide filters use an orthographic blocker search. Shadow depth is always reversed.
    if (pc.shadow_filter_radius > 2.0f)
    {
        float blockerSum = 0.0f;
        float blockers = 0.0f;
        [unroll]
        for (int i = 0; i < 9; ++i)
        {
            float2 uv = sc.xy + float2(i % 3 - 1, i / 3 - 1) * offsetScaled;
            int2 pixel = clamp(int2(uv * SHADOWMAP_SIZE), 0, int(SHADOWMAP_SIZE) - 1);
            float depth = shadowTex.Load(int3(pixel, 0)).r;
            if (depth > sc.z)
            {
                blockerSum += depth;
                blockers += 1.0f;
            }
        }

        if (blockers > 0.0f)
        {
            float blocker = blockerSum / blockers;
            float penumbra = (blocker - sc.z) / max(1.0f - blocker, 1e-5f);
            offsetScaled = max(SHADOWMAP_TEXEL_SIZE, offsetScaled * saturate(penumbra));
        }
    }

    float dx            = offsetScaled;
    float dy            = offsetScaled;

    // Radius 0: the nine taps would all land on one point, so take it once.
    if (offsetScaled <= 0.0f)
        return ShadowProjLinear(shadowTex, sampler_shadow, sc, 0.0f);

#ifndef PE_WEB_PROFILE
    // Nine gathers cover all 6x6 texels. Only skip the weighted filter when every comparison agrees.
    float2 middle;
    if (ShadowGatherFootprint(sc, offsetScaled, middle))
    {
        float4 matches = 0.0f;
        [unroll]
        for (int j = -2; j <= 2; j += 2)
        {
            [unroll]
            for (int k = -2; k <= 2; k += 2)
            {
                const float2 uv = (middle + float2(k, j)) / SHADOWMAP_SIZE;
                matches += shadowTex.GatherCmp(sampler_shadow, uv, sc.z);
            }
        }

        const float total = dot(matches, float4(1, 1, 1, 1));
        [branch]
        if (total == 0.0f || total == 36.0f)
            return total / 36.0f;
    }
#endif

    float shadowFactor  = 0.0;
    int count           = 0;
    int range           = 1;

    for (int x = -range; x <= range; x++) {
        for (int y = -range; y <= range; y++) {
            shadowFactor += ShadowProjLinear(shadowTex, sampler_shadow, float4(sc.xy + float2(dx * x, dy * y), sc.z, sc.w), offsetScaled);
            count++;
        }
    }

    return shadowFactor / count;
}

static const float4x4 biasMat = float4x4(
    0.5, 0.0, 0.0, 0.0,
    0.0, 0.5, 0.0, 0.0,
    0.0, 0.0, 1.0, 0.0,
    0.5, 0.5, 0.0, 1.0
);

int SelectShadowCascade(float depth)
{
    for (int i = 0; i < SHADOWMAP_CASCADES; i++)
    {
        if (depth < pc.max_cascade_dist[i])
            return i;
    }

    return -1;
}

float3 ShadowCascadeDebugColor(int cascade)
{
    if (cascade == 0)
        return float3(0.95f, 0.15f, 0.12f);
    if (cascade == 1)
        return float3(0.15f, 0.85f, 0.20f);
    if (cascade == 2)
        return float3(0.12f, 0.35f, 1.00f);
    return float3(1.00f, 0.85f, 0.15f);
}

#ifdef PE_WEB_PROFILE
// The cascade's own bindings (decision 10): a texture cannot be indexed at runtime without an array.
float ShadowPCF(int i, float4 coords)
{
#if SHADOWMAP_CASCADES > 3
    if (i == 3)
        return FilterPCF(coords, ShadowDepth3, sampler_Shadow);
#endif
#if SHADOWMAP_CASCADES > 2
    if (i == 2)
        return FilterPCF(coords, ShadowDepth2, sampler_Shadow);
#endif
#if SHADOWMAP_CASCADES > 1
    if (i == 1)
        return FilterPCF(coords, ShadowDepth1, sampler_Shadow);
#endif
    return FilterPCF(coords, ShadowDepth0, sampler_Shadow);
}

float4 LoadShadowTint(int i, int2 texel)
{
#if SHADOWMAP_CASCADES > 3
    if (i == 3)
        return ShadowTint3.Load(int3(texel, 0));
#endif
#if SHADOWMAP_CASCADES > 2
    if (i == 2)
        return ShadowTint2.Load(int3(texel, 0));
#endif
#if SHADOWMAP_CASCADES > 1
    if (i == 1)
        return ShadowTint1.Load(int3(texel, 0));
#endif
    return ShadowTint0.Load(int3(texel, 0));
}
#endif

// Transmittance of the Transmission casters between the light and coords: ShadowPass's half-size tint map of cascade i,
// bilinear over 2x2 texels, each tinting only receivers behind its surface nearest the light (alpha, reverse-Z).
float3 SampleShadowTint(int i, float4 coords)
{
    const float size = SHADOWMAP_SIZE * 0.5f;
    const float2 pixel = coords.xy / coords.w * size - 0.5f;
    const int2 base = int2(floor(pixel));
    const float2 f = pixel - float2(base);

    float3 taps[4];
    for (int t = 0; t < 4; t++)
    {
        const int2 texel = clamp(base + int2(t & 1, t >> 1), 0, int(size) - 1);
#ifdef PE_WEB_PROFILE
        const float4 tint = LoadShadowTint(i, texel);
#else
        const float4 tint = Shadow[NonUniformResourceIndex(SHADOWMAP_CASCADES + i)].Load(int3(texel, 0));
#endif
        taps[t] = coords.z < tint.a ? tint.rgb : 1.0f;
    }

    return lerp(lerp(taps[0], taps[1], f.x), lerp(taps[2], taps[3], f.x), f.y);
}

float SampleShadowMap(int i, float zBias, float3 worldPos, float3 normal, float normalBiasScale, out float3 tint)
{
    tint = 1.0f;
    worldPos += normal * pc.shadow_normal_bias * normalBiasScale * pc.cascade_texel_size_world[i];
    float4 coords   = mul(float4(worldPos, 1.0), mul(cb_cascades[i], biasMat));
    coords.z        += zBias;
    float3 projCoords = coords.xyz / coords.w;

    if (any(projCoords.xy < 0.0f) || any(projCoords.xy > 1.0f) || projCoords.z < 0.0f || projCoords.z > 1.0f)
        return 1.0f;

    if (pc.shadow_tint != 0u)
        tint = SampleShadowTint(i, coords);

#ifdef PE_WEB_PROFILE
    return ShadowPCF(i, coords);
#else
    // TOTO: fix this annoying looking code snippet
    // Randomly figured how to fix a bug, possibly in the Vulkan or AMD driver (or there is something in my code that other GPU drivers are forgiving)
    // that causes the cascades to be sampled incorrectly, square like artifacts in between cascades and in the middle of the view
    if (i == 0)
        return FilterPCF(coords, Shadow[i], sampler_Shadow);
    else if (i == 1)
        return FilterPCF(coords, Shadow[i], sampler_Shadow);
    else if (i == 2)
        return FilterPCF(coords, Shadow[i], sampler_Shadow);
    else
        return FilterPCF(coords, Shadow[i], sampler_Shadow);
#endif
}

#ifndef PE_WEB_PROFILE
float VsmSampleTexelCmp(uint level, float2 vTexel, float cmpDepth)
{
    float2 clamped = clamp(vTexel,
                           float2(0.0f, 0.0f),
                           float2(float(VSM_VIRTUAL_SIZE) - 1e-3f, float(VSM_VIRTUAL_SIZE) - 1e-3f));
    uint2 texelInt = uint2(floor(clamped));
    uint2 page = texelInt / VSM_PAGE_SIZE;
    uint entry = VsmPageTable[level * VSM_PAGES_PER_LEVEL + page.y * VSM_PAGES_PER_AXIS + page.x];
    if (!VsmPageIsValid(entry))
        return -1.0f;

    float2 local = clamp(clamped - float2(page * VSM_PAGE_SIZE),
                         float2(0.5f, 0.5f),
                         float2(float(VSM_PAGE_SIZE) - 0.5f, float(VSM_PAGE_SIZE) - 0.5f));
    uint physX = VsmPagePhysX(entry);
    uint physY = VsmPagePhysY(entry);
    float2 atlasUV = (float2(physX * VSM_PAGE_SIZE, physY * VSM_PAGE_SIZE) + local) / float(VSM_ATLAS_SIZE);
    return VsmPhysicalAtlas.SampleCmpLevelZero(sampler_Shadow, atlasUV, cmpDepth);
}

float CalculateVirtualShadows(float3 worldPos, float depth, float NdL, float3 normal)
{
    if (depth >= pc.shadow_distance)
        return 1.0f;

    float safeNdL = saturate(NdL);
    float normalBiasScale = lerp(0.35f, 2.5f, 1.0f - safeNdL);
    float filterRadius = max(pc.shadow_filter_radius, 0.0f);
    uint startLevel = VsmSelectClipmapLevel(worldPos, vsmCameraPos.xyz, vsmLevelParams);

    for (uint level = startLevel; level < VSM_CLIPMAP_COUNT; ++level)
    {
        float3 biasedPos = worldPos + normal * pc.shadow_normal_bias * normalBiasScale * vsmLevelParams[level].x;
        float3 proj = VsmProjectToVirtualUV(biasedPos, vsmViewProj[level]);

        if (any(proj.xy < 0.0f) || any(proj.xy > 1.0f) || proj.z < 0.0f || proj.z > 1.0f)
            continue;

        float2 centerTexelF = proj.xy * float(VSM_VIRTUAL_SIZE);
        uint2 centerTexel = uint2(clamp(int2(floor(centerTexelF)),
                                        int2(0, 0),
                                        int2(int(VSM_VIRTUAL_SIZE) - 1, int(VSM_VIRTUAL_SIZE) - 1)));
        uint2 centerPage = centerTexel / VSM_PAGE_SIZE;
        uint centerEntry = VsmPageTable[level * VSM_PAGES_PER_LEVEL + centerPage.y * VSM_PAGES_PER_AXIS + centerPage.x];
        if (!VsmPageIsValid(centerEntry))
            continue;

        float zBias = clamp((1.0f / float(VSM_VIRTUAL_SIZE)) * tan(acos(safeNdL)),
                            0.0f,
                            2.0f / float(VSM_VIRTUAL_SIZE));
        if (filterRadius <= 0.0f)
        {
            float tap = VsmSampleTexelCmp(level, centerTexelF, proj.z + zBias);
            return tap >= 0.0f ? tap : 1.0f;
        }

        float sum = 0.0f;
        float validCount = 0.0f;

        [unroll] for (int dy = -1; dy <= 1; ++dy)
        {
            [unroll] for (int dx = -1; dx <= 1; ++dx)
            {
                float tap = VsmSampleTexelCmp(level,
                                              centerTexelF + float2(float(dx), float(dy)) * filterRadius,
                                              proj.z + zBias);
                if (tap >= 0.0f)
                {
                    sum += tap;
                    validCount += 1.0f;
                }
            }
        }

        return sum / max(validCount, 1.0f);
    }

    return 1.0f;
}

float VsmSampleSpotTexelCmp(uint spotSlot, float2 vTexel, float cmpDepth)
{
    float2 clamped = clamp(vTexel,
                           float2(0.0f, 0.0f),
                           float2(float(VSM_SPOT_VIRTUAL_SIZE) - 1e-3f, float(VSM_SPOT_VIRTUAL_SIZE) - 1e-3f));
    uint2 texelInt = uint2(floor(clamped));
    uint2 page = texelInt / VSM_PAGE_SIZE;
    uint entry = VsmPageTable[VSM_SPOT_PAGE_TABLE_OFFSET +
                              spotSlot * VSM_SPOT_PAGES_PER_LEVEL +
                              page.y * VSM_SPOT_PAGES_PER_AXIS +
                              page.x];
    if (!VsmPageIsValid(entry))
        return -1.0f;

    float2 local = clamp(clamped - float2(page * VSM_PAGE_SIZE),
                         float2(0.5f, 0.5f),
                         float2(float(VSM_PAGE_SIZE) - 0.5f, float(VSM_PAGE_SIZE) - 0.5f));
    uint physX = VsmPagePhysX(entry);
    uint physY = VsmPagePhysY(entry);
    float2 atlasUV = (float2(physX * VSM_PAGE_SIZE, physY * VSM_PAGE_SIZE) + local) / float(VSM_ATLAS_SIZE);
    return VsmPhysicalAtlas.SampleCmpLevelZero(sampler_Shadow, atlasUV, cmpDepth);
}

uint VsmSelectPointFace(float3 d)
{
    float3 ad = abs(d);
    if (ad.x >= ad.y && ad.x >= ad.z)
        return d.x >= 0.0f ? 0u : 1u;
    if (ad.y >= ad.z)
        return d.y >= 0.0f ? 2u : 3u;
    return d.z >= 0.0f ? 4u : 5u;
}

bool ReprojectPointTap(uint faceBase,
                       float4x4 centerVP,
                       float3 lightPos,
                       float3 biasedDir,
                       float2 tapUV,
                       out uint neighborFaceLevel,
                       out float2 neighborUV,
                       out float neighborCmpDepth)
{
    neighborUV = 0.0f;
    neighborCmpDepth = 0.0f;

    float2 tapNdcXY = tapUV * 2.0f - 1.0f;
    float3 axisX = float3(centerVP[0][0], centerVP[1][0], centerVP[2][0]);
    float3 axisY = float3(centerVP[0][1], centerVP[1][1], centerVP[2][1]);
    float3 axisZ = float3(centerVP[0][3], centerVP[1][3], centerVP[2][3]);
    float3 tapDir = tapNdcXY.x * axisX + tapNdcXY.y * axisY + axisZ;

    uint neighborFace = VsmSelectPointFace(tapDir);
    neighborFaceLevel = faceBase + neighborFace;

    // Extend the same constant center-face receiver depth used by the in-face taps.
    float3 tapWorldPos = lightPos + tapDir * dot(biasedDir, axisZ);
    float4 neighborClip = mul(float4(tapWorldPos, 1.0f), vsmPointFaceViewProj[neighborFaceLevel]);
    if (neighborClip.w <= 1e-5f)
        return false;

    float3 neighborNdc = neighborClip.xyz / neighborClip.w;
    float3 neighborProj = float3(neighborNdc.xy * 0.5f + 0.5f, neighborNdc.z);
    if (neighborProj.z < 0.0f || neighborProj.z > 1.0f)
        return false;

    float neighborZBias = max(neighborProj.z * 0.005f, 1e-6f);
    neighborCmpDepth = saturate(neighborProj.z + neighborZBias);
    neighborUV = neighborProj.xy;
    return true;
}

static const float LOCAL_TILE_SIZE = 512.0f;

float SampleLocalDepth(uint tile, float2 uv, float cmpDepth)
{
    const uint2 cell = uint2(tile % 7u, tile / 7u);
    const float2 pixel = clamp(uv * LOCAL_TILE_SIZE, 0.5f, LOCAL_TILE_SIZE - 0.5f);
    const float2 atlasUV = (float2(cell) + pixel / LOCAL_TILE_SIZE) / float2(7.0f, 4.0f);
    return VsmPhysicalAtlas.SampleCmpLevelZero(sampler_Shadow, atlasUV, cmpDepth);
}

float3 SampleLocalTint(uint tile, float2 uv, float cmpDepth)
{
    // Depth-test each tint sample before interpolation, without crossing atlas cells.
    const uint2 cell = uint2(tile % 7u, tile / 7u);
    const int size = int(LOCAL_TILE_SIZE);
    const float2 tintPixel = saturate(uv) * float(size) - 0.5f;
    const int2 base = int2(floor(tintPixel));
    const float2 f = frac(tintPixel);
    float3 taps[4];
    [unroll]
    for (int t = 0; t < 4; ++t)
    {
        const int2 texel = clamp(base + int2(t & 1, t >> 1), 0, size - 1);
        const float4 tint = LocalShadowTint.Load(int3(int2(cell) * size + texel, 0));
        taps[t] = cmpDepth < tint.a ? tint.rgb : 1.0f;
    }

    return lerp(lerp(taps[0], taps[1], f.x), lerp(taps[2], taps[3], f.x), f.y);
}

float3 SampleLocalTile(uint tile, float2 uv, float cmpDepth)
{
    const float visibility = SampleLocalDepth(tile, uv, cmpDepth);
    if (pc.shadow_tint == 0u)
        return visibility;

    return visibility * SampleLocalTint(tile, uv, cmpDepth);
}

// At radius <= 1, three linear comparisons per axis touch at most four texels.
// Group adjacent texels into pairs. Each pair takes one linear comparison at its weighted center.
float FilterLocalDepth(uint tile, float2 uv, float cmpDepth, float radius)
{
    const float2 pixel = uv * LOCAL_TILE_SIZE - 0.5f;
    const float2 f = frac(pixel);
    const float2 left = max(radius - f, 0.0f);
    const float2 right = max(radius + f - 1.0f, 0.0f);
    const float2 high = f + saturate(f - radius) + saturate(f + radius);
    const float2 low = 3.0f - high;
    const float2 center = floor(pixel) + 0.5f;
    const float2 lo = (center - left / max(low, 1e-6f)) / LOCAL_TILE_SIZE;
    const float2 hi = (center + 1.0f + right / max(high, 1e-6f)) / LOCAL_TILE_SIZE;

    const float a = SampleLocalDepth(tile, lo, cmpDepth);
    const float b = SampleLocalDepth(tile, float2(hi.x, lo.y), cmpDepth);
    const float c = SampleLocalDepth(tile, float2(lo.x, hi.y), cmpDepth);
    const float d = SampleLocalDepth(tile, hi, cmpDepth);
    const float2 weight = high / 3.0f;
    return lerp(lerp(a, b, weight.x), lerp(c, d, weight.x), weight.y);
}

float3 FilterTintEdge(uint tile, float2 uv, float cmpDepth, float radius, float fade)
{
    const float step = radius / LOCAL_TILE_SIZE;

    // Keep every opaque comparison on the original PCF grid, including at crossed silhouettes.
    const float2 x = float2(step, 0);
    const float2 y = float2(0, step);

    const float3 center = SampleLocalTint(tile, uv, cmpDepth);
    const float span = 1.0f - 0.15f * fade;
    const float3 tl = SampleLocalTint(tile, uv - (x + y) * span, cmpDepth);
    const float3 br = SampleLocalTint(tile, uv + (x + y) * span, cmpDepth);
    const float3 tr = SampleLocalTint(tile, uv + (x - y) * span, cmpDepth);
    const float3 bl = SampleLocalTint(tile, uv - (x - y) * span, cmpDepth);

    // Estimate both slopes across the whole cell, not a single texel row.
    const float3 weights = float3(0.2126f, 0.7152f, 0.0722f);
    const float u = dot(br - tl, weights);
    const float v = dot(tr - bl, weights);
    const float2 gradient = 0.5f * float2(u + v, u - v);
    const float strength = length(gradient);
    const float2 normal = gradient / max(strength, 1e-5f);
    const float2 tangent = float2(-normal.y, normal.x) * 2.25f;
    const float blend = fade * saturate(strength * 16.0f);
    const float2 a = lerp(float2(1, 0), normal * 0.85f + tangent, blend) * step;
    const float2 b = lerp(float2(0, 1), normal * 0.85f - tangent, blend) * step;

    float3 sum = center * SampleLocalDepth(tile, uv, cmpDepth);
    sum += tl * SampleLocalDepth(tile, uv - (x + y), cmpDepth);
    sum += br * SampleLocalDepth(tile, uv + (x + y), cmpDepth);
    sum += tr * SampleLocalDepth(tile, uv + (x - y), cmpDepth);
    sum += bl * SampleLocalDepth(tile, uv - (x - y), cmpDepth);
    sum += SampleLocalTint(tile, uv + a, cmpDepth) * SampleLocalDepth(tile, uv + x, cmpDepth);
    sum += SampleLocalTint(tile, uv - a, cmpDepth) * SampleLocalDepth(tile, uv - x, cmpDepth);
    sum += SampleLocalTint(tile, uv + b, cmpDepth) * SampleLocalDepth(tile, uv + y, cmpDepth);
    sum += SampleLocalTint(tile, uv - b, cmpDepth) * SampleLocalDepth(tile, uv - y, cmpDepth);
    return sum / 9.0f;
}

float3 FilterLocalShadow(uint tile, float3 proj, float3 biasedDir)
{
    const float cmpDepth = saturate(proj.z + max(proj.z * 0.005f, 1e-6f));
    const float radius = clamp(vsmPointFilterRadius, 0.0f, LOCAL_TILE_SIZE);
    if (radius == 0.0f)
        return SampleLocalTile(tile, proj.xy, cmpDepth);

    // Tint multiplies each tap separately; edge taps can also belong to another cube face.
    const bool interior = all(abs(proj.xy - 0.5f) <= 0.5f - (radius + 0.5f) / LOCAL_TILE_SIZE);
    if (pc.shadow_tint == 0u && radius <= 1.0f && interior)
        return FilterLocalDepth(tile, proj.xy, cmpDepth, radius);

    const bool tintedPoint = pc.shadow_tint != 0u && tile >= VSM_MAX_SPOT_LIGHTS;
    if (tintedPoint && radius <= 1.0f && interior)
    {
        const float2 margin = (0.5f - abs(proj.xy - 0.5f)) * LOCAL_TILE_SIZE - 0.5f;
        const float fade = saturate((min(margin.x, margin.y) - radius) / (1.5f * radius));
        return FilterTintEdge(tile, proj.xy, cmpDepth, radius, fade);
    }

    float3 sum = 0.0f;
    [loop]
    for (int i = 0; i < 9; ++i)
    {
        float2 uv = proj.xy + float2(i % 3 - 1, i / 3 - 1) * (radius / LOCAL_TILE_SIZE);
        float depth = cmpDepth;
        uint tapTile = tile;
        if (tile >= VSM_MAX_SPOT_LIGHTS && any(abs(uv - 0.5f) > 0.5f))
        {
            const uint level = tile - VSM_MAX_SPOT_LIGHTS;
            const uint slot = level / VSM_POINT_FACES_PER_LIGHT;
            const uint faceBase = slot * VSM_POINT_FACES_PER_LIGHT;
            uint neighbor;
            float2 neighborUV;
            if (!ReprojectPointTap(faceBase, vsmPointFaceViewProj[level], vsmPointPosRange[slot].xyz,
                                   biasedDir, uv, neighbor, neighborUV, depth))
            {
                sum += 1.0f;
                continue;
            }

            uv = neighborUV;
            tapTile = VSM_MAX_SPOT_LIGHTS + neighbor;
        }

        sum += SampleLocalTile(tapTile, uv, depth);
    }

    return sum / 9.0f;
}

float3 SampleVsmSpotShadow(uint spotIndex, float3 worldPos, float3 worldNormal)
{
    const bool disabled = vsmEnabled == 0u || (vsmEnabled == 1u && cb_shadows == 0u);
    if (disabled || vsmSpotCount == 0u)
        return 1.0f;

    uint count = min(vsmSpotCount, VSM_MAX_SPOT_LIGHTS);
    int matchedSlot = -1;
    for (uint k = 0u; k < count; ++k)
    {
        if (vsmSpotParams[k].w > 0.5f && uint(vsmSpotParams[k].x + 0.5f) == spotIndex)
        {
            matchedSlot = int(k);
            break;
        }
    }

    if (matchedSlot < 0)
        return 1.0f;

    uint slot = uint(matchedSlot);
    const float normalBias = vsmEnabled == 2u ? vsmPointNormalBias : pc.shadow_normal_bias;
    float3 biasedPos = worldPos + worldNormal * normalBias * vsmSpotParams[slot].z;
    float4 clip = mul(float4(biasedPos, 1.0f), vsmSpotViewProj[slot]);
    if (clip.w <= 1e-5f)
        return 1.0f;

    float3 ndc = clip.xyz / clip.w;
    float3 proj = float3(ndc.xy * 0.5f + 0.5f, ndc.z);
    if (any(proj.xy < 0.0f) || any(proj.xy > 1.0f) || proj.z < 0.0f || proj.z > 1.0f)
        return 1.0f;

    if (vsmEnabled == 2u)
        return FilterLocalShadow(slot, proj, 0.0f);

    float2 centerTexelF = proj.xy * float(VSM_SPOT_VIRTUAL_SIZE);
    uint2 centerTexel = uint2(clamp(int2(floor(centerTexelF)),
                                    int2(0, 0),
                                    int2(int(VSM_SPOT_VIRTUAL_SIZE) - 1, int(VSM_SPOT_VIRTUAL_SIZE) - 1)));
    uint2 centerPage = centerTexel / VSM_PAGE_SIZE;
    uint centerEntry = VsmPageTable[VSM_SPOT_PAGE_TABLE_OFFSET +
                                    slot * VSM_SPOT_PAGES_PER_LEVEL +
                                    centerPage.y * VSM_SPOT_PAGES_PER_AXIS +
                                    centerPage.x];
    if (!VsmPageIsValid(centerEntry))
        return 1.0f;

    float zBias = max(proj.z * 0.005f, 1e-6f);
    float cmpDepth = saturate(proj.z + zBias);
    float filterRadius = max(pc.shadow_filter_radius, 0.0f);
    if (filterRadius <= 0.0f)
    {
        float tap = VsmSampleSpotTexelCmp(slot, centerTexelF, cmpDepth);
        return tap >= 0.0f ? tap : 1.0f;
    }

    float sum = 0.0f;
    float validCount = 0.0f;

    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            float tap = VsmSampleSpotTexelCmp(slot,
                                              centerTexelF + float2(float(dx), float(dy)) * filterRadius,
                                              cmpDepth);
            if (tap >= 0.0f)
            {
                sum += tap;
                validCount += 1.0f;
            }
        }
    }

    return sum / max(validCount, 1.0f);
}

float VsmSamplePointTexelCmp(uint faceLevel, float2 vTexel, float cmpDepth)
{
    float2 clamped = clamp(vTexel,
                           float2(0.0f, 0.0f),
                           float2(float(VSM_POINT_VIRTUAL_SIZE) - 1e-3f, float(VSM_POINT_VIRTUAL_SIZE) - 1e-3f));
    uint2 texelInt = uint2(floor(clamped));
    uint2 page = texelInt / VSM_PAGE_SIZE;
    uint entry = VsmPageTable[VSM_POINT_PAGE_TABLE_OFFSET +
                              faceLevel * VSM_POINT_PAGES_PER_LEVEL +
                              page.y * VSM_POINT_PAGES_PER_AXIS +
                              page.x];
    if (!VsmPageIsValid(entry))
        return -1.0f;

    float2 local = clamp(clamped - float2(page * VSM_PAGE_SIZE),
                         float2(0.5f, 0.5f),
                         float2(float(VSM_PAGE_SIZE) - 0.5f, float(VSM_PAGE_SIZE) - 0.5f));
    uint physX = VsmPagePhysX(entry);
    uint physY = VsmPagePhysY(entry);
    float2 atlasUV = (float2(physX * VSM_PAGE_SIZE, physY * VSM_PAGE_SIZE) + local) / float(VSM_ATLAS_SIZE);
    return VsmPhysicalAtlas.SampleCmpLevelZero(sampler_Shadow, atlasUV, cmpDepth);
}

float VsmSamplePointTapCmp(uint faceBase,
                           uint centerFace,
                           float4x4 centerVP,
                           float3 lightPos,
                           float3 biasedDir,
                           float2 tapTexelF,
                           float centerCmpDepth)
{
    float2 tapUV = tapTexelF / float(VSM_POINT_VIRTUAL_SIZE);
    if (all(tapUV >= 0.0f) && all(tapUV <= 1.0f))
        return VsmSamplePointTexelCmp(faceBase + centerFace, tapTexelF, centerCmpDepth);

    uint neighborFaceLevel;
    float2 neighborUV;
    float neighborCmpDepth;
    if (!ReprojectPointTap(faceBase, centerVP, lightPos, biasedDir, tapUV,
                           neighborFaceLevel, neighborUV, neighborCmpDepth))
    {
        return 1.0f;
    }

    float2 neighborTexelF = neighborUV * float(VSM_POINT_VIRTUAL_SIZE);
    return VsmSamplePointTexelCmp(neighborFaceLevel, neighborTexelF, neighborCmpDepth);
}

float3 SampleVsmPointShadow(int pointLightIdx, float3 worldPos, float3 worldNormal)
{
    const bool disabled = vsmEnabled == 0u || (vsmEnabled == 1u && cb_shadows == 0u);
    if (disabled || vsmPointLightCount == 0u || pointLightIdx < 0)
        return 1.0f;

    uint count = min(vsmPointLightCount, VSM_MAX_POINT_LIGHTS);
    int matchedSlot = -1;
    for (uint k = 0u; k < count; ++k)
    {
        if (vsmPointParams[k].z > 0.5f && uint(vsmPointParams[k].x + 0.5f) == uint(pointLightIdx))
        {
            matchedSlot = int(k);
            break;
        }
    }

    if (matchedSlot < 0)
        return 1.0f;

    uint slot = uint(matchedSlot);
    float3 lightPos = vsmPointPosRange[slot].xyz;
    float range = vsmPointPosRange[slot].w;
    float3 lightToPixel = worldPos - lightPos;
    float dist = length(lightToPixel);
    if (dist <= 1e-4f || dist > range)
        return 1.0f;

    const float normalBias = vsmEnabled == 2u ? vsmPointNormalBias : pc.shadow_normal_bias;
    float3 biasedPos = worldPos + worldNormal * normalBias * vsmPointParams[slot].y;
    float3 biasedDir = biasedPos - lightPos;
    float biasedDist = length(biasedDir);
    if (biasedDist <= 1e-4f)
        return 1.0f;

    uint face = VsmSelectPointFace(biasedDir);
    uint faceBase = slot * VSM_POINT_FACES_PER_LIGHT;
    uint faceLevel = faceBase + face;
    float4x4 centerVP = vsmPointFaceViewProj[faceLevel];
    float4 clip = mul(float4(biasedPos, 1.0f), centerVP);
    if (clip.w <= 1e-5f)
        return 1.0f;

    float3 ndc = clip.xyz / clip.w;
    float3 proj = float3(ndc.xy * 0.5f + 0.5f, ndc.z);
    if (proj.z < 0.0f || proj.z > 1.0f)
        return 1.0f;

    if (vsmEnabled == 2u)
        return FilterLocalShadow(VSM_MAX_SPOT_LIGHTS + faceLevel, proj, biasedDir);

    float2 centerTexelF = proj.xy * float(VSM_POINT_VIRTUAL_SIZE);
    uint2 centerTexel = uint2(clamp(int2(floor(centerTexelF)),
                                    int2(0, 0),
                                    int2(int(VSM_POINT_VIRTUAL_SIZE) - 1, int(VSM_POINT_VIRTUAL_SIZE) - 1)));
    uint2 centerPage = centerTexel / VSM_PAGE_SIZE;
    uint centerEntry = VsmPageTable[VSM_POINT_PAGE_TABLE_OFFSET +
                                    faceLevel * VSM_POINT_PAGES_PER_LEVEL +
                                    centerPage.y * VSM_POINT_PAGES_PER_AXIS +
                                    centerPage.x];
    if (!VsmPageIsValid(centerEntry))
        return 1.0f;

    float zBias = max(proj.z * 0.005f, 1e-6f);
    float cmpDepth = saturate(proj.z + zBias);
    float filterRadius = max(pc.shadow_filter_radius, 0.0f);
    if (filterRadius <= 0.0f)
    {
        float tap = VsmSamplePointTapCmp(faceBase,
                                         face,
                                         centerVP,
                                         lightPos,
                                         biasedDir,
                                         centerTexelF,
                                         cmpDepth);
        return tap >= 0.0f ? tap : 1.0f;
    }

    float sum = 0.0f;
    float validCount = 0.0f;

    [unroll]
    for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx)
        {
            float2 tapTexelF = centerTexelF + float2(float(dx), float(dy)) * filterRadius;
            float tap = VsmSamplePointTapCmp(faceBase,
                                             face,
                                             centerVP,
                                             lightPos,
                                             biasedDir,
                                             tapTexelF,
                                             cmpDepth);
            if (tap >= 0.0f)
            {
                sum += tap;
                validCount += 1.0f;
            }
        }
    }

    return sum / max(validCount, 1.0f);
}

float3 VsmDebugLevelColor(uint level)
{
    if (level == 0u)
        return float3(0.95f, 0.18f, 0.15f);
    if (level == 1u)
        return float3(0.98f, 0.55f, 0.12f);
    if (level == 2u)
        return float3(0.95f, 0.88f, 0.15f);
    if (level == 3u)
        return float3(0.18f, 0.85f, 0.25f);
    if (level == 4u)
        return float3(0.15f, 0.78f, 0.95f);
    return float3(0.22f, 0.38f, 0.98f);
}

float3 VsmDebugHashColor(uint h)
{
    h = (h ^ 61u) ^ (h >> 16u);
    h *= 9u;
    h = h ^ (h >> 4u);
    h *= 0x27d4eb2du;
    h = h ^ (h >> 15u);
    float hue = float(h & 0xFFFFu) / 65536.0f;
    float3 p = abs(frac(hue + float3(1.0f, 2.0f / 3.0f, 1.0f / 3.0f)) * 6.0f - 3.0f);
    return lerp(float3(1.0f, 1.0f, 1.0f), saturate(p - 1.0f), 0.85f) * 0.92f;
}

float3 VsmDebugColor(float3 worldPos, uint debugMode)
{
    uint startLevel = VsmSelectClipmapLevel(worldPos, vsmCameraPos.xyz, vsmLevelParams);

    for (uint level = startLevel; level < VSM_CLIPMAP_COUNT; ++level)
    {
        float3 proj = VsmProjectToVirtualUV(worldPos, vsmViewProj[level]);
        if (any(proj.xy < 0.0f) || any(proj.xy > 1.0f) || proj.z < 0.0f || proj.z > 1.0f)
            continue;

        int2 texel = clamp(int2(floor(proj.xy * float(VSM_VIRTUAL_SIZE))),
                           int2(0, 0),
                           int2(int(VSM_VIRTUAL_SIZE) - 1, int(VSM_VIRTUAL_SIZE) - 1));
        uint2 page = uint2(texel) / VSM_PAGE_SIZE;
        uint entry = VsmPageTable[level * VSM_PAGES_PER_LEVEL + page.y * VSM_PAGES_PER_AXIS + page.x];
        if (!VsmPageIsValid(entry))
            continue;

        float2 localTexel = fmod(proj.xy * float(VSM_VIRTUAL_SIZE), float(VSM_PAGE_SIZE));
        bool isBorder = localTexel.x < 1.5f ||
                        localTexel.x > float(VSM_PAGE_SIZE) - 1.5f ||
                        localTexel.y < 1.5f ||
                        localTexel.y > float(VSM_PAGE_SIZE) - 1.5f;

        if (debugMode == 1u)
        {
            float3 col = VsmDebugLevelColor(level);
            return isBorder ? col * 0.25f : col;
        }

        uint physSlot = VsmPagePhysY(entry) * VSM_ATLAS_PAGES_PER_AXIS + VsmPagePhysX(entry);
        float3 col = VsmDebugHashColor(physSlot);
        if (level > startLevel)
            col = lerp(col, float3(1.0f, 0.25f, 0.08f), 0.5f);

        return isBorder ? col * 0.2f : col;
    }

    return (debugMode == 1u) ? float3(0.08f, 0.08f, 0.08f) : float3(1.0f, 0.0f, 0.85f);
}
#endif

// The first directional light's visibility from the depth maps; tint is the light's colour through Transmission casters.
float CalculateShadows(float3 worldPos, float depth, float NdL, float3 normal, out float3 tint)
{
    float shadow = 1.0;
    tint = 1.0;

    if (cb_shadows)
    {
#ifndef PE_WEB_PROFILE
        if (vsmEnabled == 1u)
        {
            shadow = CalculateVirtualShadows(worldPos, depth, NdL, normal);
        }
        else
#endif
        {
            float safeNdL = saturate(NdL);
            float zBias = clamp(SHADOWMAP_TEXEL_SIZE * tan(acos(safeNdL)), 0, SHADOWMAP_TEXEL_SIZE * 2.0f);
            float normalBiasScale = lerp(0.35f, 2.5f, 1.0f - safeNdL);

            for (int i = 0; i < SHADOWMAP_CASCADES; i++)
            {
                if (depth < pc.max_cascade_dist[i])
                {
                    // Blend between cascades
                    float dist      = pc.max_cascade_dist[i] - depth;
                    float blendDist = 1.0;
                    shadow          = SampleShadowMap(i, zBias, worldPos, normal, normalBiasScale, tint);

                    if (i < SHADOWMAP_CASCADES - 1 && dist < blendDist)
                    {
                        float3 nextTint;
                        const float next = SampleShadowMap(i + 1, zBias, worldPos, normal, normalBiasScale, nextTint);
                        const float t = 1.0 - dist / blendDist;
                        shadow = lerp(shadow, next, t);
                        tint = lerp(tint, nextTint, t);
                    }

                    break;
                }
            }
        }

        if (pc.shadow_fade_distance > 0.0f)
        {
            float fadeStart = max(pc.shadow_distance - pc.shadow_fade_distance, 0.0f);
            float fade = saturate((depth - fadeStart) / pc.shadow_fade_distance);
            shadow = lerp(shadow, 1.0f, fade);
            tint = lerp(tint, 1.0f, fade);
        }
    }

    return shadow;
}

float3 DirectLight(DirectionalLight light, Material material, float3 worldPos, float3 V, float3 materialNormal, float3 occlusion, float shadow, float3 energyCompensation)
{
    float roughness = max(material.roughness, 0.04);

    // Compute directional light.
    float3 lightDir = RotateVectorByQuat(float3(0, 0, -1), light.rotation); // Ray direction (from light)
    float3 L        = -lightDir;           // To-light vector for PBR
    // V passed in from LightingPS (projection-aware for perspective and orthographic)
    float3 H        = normalize(V + L);
    float3 N        = materialNormal;

    float NoV       = clamp(dot(N, V), 0.001, 1.0);
    float NoL       = clamp(dot(N, L), 0.001, 1.0);
    float HoV       = clamp(dot(H, V), 0.001, 1.0);
    float LoV       = clamp(dot(L, V), 0.001, 1.0);

    float3 F0               = ComputeF0(material.albedo, material.metallic);
    float3 specularFresnel  = Fresnel(F0, HoV);
    
    // Specular
    float3 specRef;
    if (cb_use_Disney_PBR)
        specRef = light.color.xyz * NoL * shadow * CookTorranceSpecular_Disney(N, H, NoL, NoV, specularFresnel, roughness);
    else
        specRef = light.color.xyz * NoL * shadow * CookTorranceSpecular_GSchlick(N, H, NoL, NoV, specularFresnel, roughness);
    
    specRef *= energyCompensation;
    
    // Diffuse
    float3 diffRef;
    if (cb_use_Disney_PBR)
    {
        float LoH = clamp(dot(L, H), 0.001, 1.0);
        float3 disneyDiffuse = DisneyDiffuse(material.albedo, NoV, NoL, LoH, roughness);
        diffRef = light.color.xyz * NoL * shadow * (1.0 - specularFresnel) * disneyDiffuse;
    }
    else
    {
        diffRef = light.color.xyz * NoL * shadow * (1.0 - specularFresnel) * (material.albedo / PI);
    }

    float3 reflectedLight   = specRef;
    float3 diffuseLight     = diffRef * (1.0 - material.metallic) * occlusion;
    float3 lighting         = reflectedLight + diffuseLight;

    return lighting * light.color.a;
}

float3 ComputePointLight(int lightIndex, Material material, float3 worldPos, float3 V, float3 materialNormal, float3 occlusion, float3 energyCompensation)
{
    PointLight light = LoadPointLight(lightIndex);
    float3 lightDirFull = worldPos - light.position.xyz; // position is .xyz
    float  range        = light.position.w; // radius is .w
    float  lightDist    = max(0.1, length(lightDirFull));

    if (lightDist > range) // max range
        return 0.0;

    float lightDistRatio    = lightDist / range;
    float attenuation       = (1.0 - lightDistRatio * lightDistRatio);
    attenuation             = max(0.0, attenuation);  // Clamp to [0, 1]
    attenuation             *= attenuation; // Quadratic fall-off
    if (cb_physicalPointFalloff > 0.5)
    {
        // Physical mode: windowed inverse-square. The range window above only
        // fades the hard cutoff; intensity is luminance * distance^2.
        attenuation /= max(lightDist * lightDist, 1e-4);
    }
    float3 lightDir         = normalize(-lightDirFull);
    float3 pointColor       = light.color.xyz * attenuation; // color is .xyz
    pointColor              *= light.color.w; // intensity is .w

    float roughness = max(material.roughness, 0.04);

    float3 L = lightDir;
    // V passed in from LightingPS (projection-aware for perspective and orthographic)
    float3 H = normalize(V + L);
    float3 N = materialNormal;

    float NoV = clamp(dot(N, V), 0.001, 1.0);
    float NoL = clamp(dot(N, L), 0.001, 1.0);
    float HoV = clamp(dot(H, V), 0.001, 1.0);
    float LoV = clamp(dot(L, V), 0.001, 1.0);

    float3 F0               = ComputeF0(material.albedo, material.metallic);
    float3 specularFresnel  = Fresnel(F0, HoV);
    
    // Specular
    float3 specRef;
    if (cb_use_Disney_PBR)
    {
        specRef = NoL * CookTorranceSpecular_Disney(N, H, NoL, NoV, specularFresnel, roughness);
    }
    else
        specRef = NoL * CookTorranceSpecular_GSchlick(N, H, NoL, NoV, specularFresnel, roughness);
    
    specRef *= energyCompensation;
    
    // Diffuse
    float3 diffRef;
    if (cb_use_Disney_PBR)
    {
        float LoH = clamp(dot(L, H), 0.001, 1.0);
        float3 disneyDiffuse = DisneyDiffuse(material.albedo, NoV, NoL, LoH, roughness);
        diffRef = NoL * (1.0 - specularFresnel) * disneyDiffuse;
    }
    else
    {
        diffRef = NoL * (1.0 - specularFresnel) * (material.albedo / PI);
    }
    
    float3 reflectedLight   = specRef;
    float3 diffuseLight     = diffRef * (1.0 - material.metallic) * occlusion;

    float3 pointShadow = 1.0f;
#ifndef PE_WEB_PROFILE
    pointShadow = SampleVsmPointShadow(lightIndex, worldPos, materialNormal);
#endif

    return pointColor * (reflectedLight + diffuseLight) * pointShadow;
}

float3 ComputeSpotLight(int lightIndex, Material material, float3 worldPos, float3 V, float3 materialNormal, float3 occlusion, float3 energyCompensation)
{
    SpotLight light = LoadSpotLight(lightIndex);
    float3 lightPos = light.position.xyz; // .xyz
    float3 lightDirFull = worldPos - lightPos;
    float  range        = light.position.w; // range is .w
    float  lightDist    = max(0.1, length(lightDirFull));

    if (lightDist > range)
        return 0.0;

    // Convert to Direction Vector using Quaternion
    float3 L = normalize(-lightDirFull);
    float3 spotDir = normalize(RotateVectorByQuat(float3(0, 0, -1), light.rotation));
    float theta = dot(-L, spotDir);

    // Cone attenuation and Falloff
    float cutoffCos = cos(radians(light.params.x)); // Angle is params.x
    float outerCutoffCos = cos(radians(light.params.x + light.params.y)); // Falloff is params.y
    
    if (theta < outerCutoffCos) // Check against outer cutoff
        return 0.0;
    
    // Use smoothstep for smooth transition between outer (0.0) and inner (1.0).
    float spotIntensity = smoothstep(outerCutoffCos, cutoffCos, theta);

    // Distance attenuation
    float lightDistRatio    = lightDist / range;
    float attenuation       = (1.0 - lightDistRatio * lightDistRatio);
    attenuation             = max(0.0, attenuation);
    attenuation             *= attenuation;
    if (cb_physicalPointFalloff > 0.5)
        attenuation /= max(lightDist * lightDist, 1e-4);

    float3 spotColor = light.color.xyz * attenuation * spotIntensity;
    spotColor       *= light.color.w; // intensity is .w

    float roughness = max(material.roughness, 0.04);
    // V passed in from LightingPS (projection-aware for perspective and orthographic)
    float3 H = normalize(V + L);
    float3 N = materialNormal;
    float NoV = clamp(dot(N, V), 0.001, 1.0);
    float NoL = clamp(dot(N, L), 0.001, 1.0);
    float HoV = clamp(dot(H, V), 0.001, 1.0);

    float3 F0               = ComputeF0(material.albedo, material.metallic);
    float3 specularFresnel  = Fresnel(F0, HoV);
    
    // Specular
    float3 specRef;
    if (cb_use_Disney_PBR)
        specRef = NoL * CookTorranceSpecular_Disney(N, H, NoL, NoV, specularFresnel, roughness);
    else
        specRef = NoL * CookTorranceSpecular_GSchlick(N, H, NoL, NoV, specularFresnel, roughness);
    specRef *= energyCompensation;
    
    // Diffuse
    float3 diffRef;
    if (cb_use_Disney_PBR)
    {
        float LoH = clamp(dot(L, H), 0.001, 1.0);
        float3 disneyDiffuse = DisneyDiffuse(material.albedo, NoV, NoL, LoH, roughness);
        diffRef = NoL * (1.0 - specularFresnel) * disneyDiffuse;
    }
    else
    {
        diffRef = NoL * (1.0 - specularFresnel) * (material.albedo / PI);
    }

    float3 reflectedLight   = specRef;
    float3 diffuseLight     = diffRef * (1.0 - material.metallic) * occlusion;

    float3 spotShadow        = 1.0f;
#ifndef PE_WEB_PROFILE
    spotShadow              = SampleVsmSpotShadow(uint(lightIndex), worldPos, materialNormal);
#endif

    return spotColor * (reflectedLight + diffuseLight) * spotShadow;
}

float3 ComputeAreaLight(int lightIndex, Material material, float3 worldPos, float3 V, float3 materialNormal, float3 occlusion, float3 energyCompensation)
{
    AreaLight light = LoadAreaLight(lightIndex);
    float3 lightPos = light.position.xyz;
    float  range    = light.position.w;
    float width     = light.size.x;
    float height    = light.size.y;

    // Conservative range test before constructing the rectangle basis and closest point.
    float3 toLight = worldPos - lightPos;
    float bound = range + 0.5f * length(light.size.xy);
    if (dot(toLight, toLight) > bound * bound)
        return 0.0f;

    float3 lightForward = normalize(RotateVectorByQuat(float3(0, 0, -1), light.rotation));
    float3 lightRight = normalize(RotateVectorByQuat(float3(1, 0, 0), light.rotation));
    float3 lightUp    = normalize(cross(lightRight, lightForward));

    // 2. Find closest point on area light to WorldPos for Attenuation/Range
    float distPlane = dot(toLight, lightForward);
    float3 pointOnPlane = worldPos - lightForward * distPlane;
    float3 localPoint = pointOnPlane - lightPos;

    float u = dot(localPoint, lightRight);
    float v = dot(localPoint, lightUp);

    u = clamp(u, -width * 0.5, width * 0.5);
    v = clamp(v, -height * 0.5, height * 0.5);

    float3 closestPoint = lightPos + lightRight * u + lightUp * v;
    float3 L_closest_vec = closestPoint - worldPos;
    float closestDist = length(L_closest_vec);

    if (closestDist > range)
        return 0.0;

    // 3. Specular Representative Point (Karis)
    // V passed in from LightingPS (projection-aware for perspective and orthographic)
    float3 N = materialNormal;
    float3 R = reflect(-V, N);

    // Intersect reflection ray with plane
    float denom = dot(R, lightForward);
    float3 targetPoint = closestPoint; // Default to closest point

    if (abs(denom) > 0.001)
    {
        float t = dot(lightPos - worldPos, lightForward) / denom;
        if (t > 0)
        {
            float3 intersectP = worldPos + t * R;
            float3 localP = intersectP - lightPos;
            float u_spec = dot(localP, lightRight);
            float v_spec = dot(localP, lightUp);
            
            u_spec = clamp(u_spec, -width * 0.5, width * 0.5);
            v_spec = clamp(v_spec, -height * 0.5, height * 0.5);
            
            targetPoint = lightPos + lightRight * u_spec + lightUp * v_spec;
        }
    }

    // Use targetPoint for lighting vector L
    float3 L_vec = targetPoint - worldPos;
    float distToTarget = length(L_vec);
    float3 L = normalize(L_vec);
    
    // Attenuation
    // Use closestDist for range falloff to maintain shape
    float lightDistRatio = closestDist / range;
    float attenuation = (1.0 - lightDistRatio * lightDistRatio);
    attenuation = max(0.0, attenuation);
    attenuation *= attenuation;
    
    // Use distToTarget for inverse square to keep intensity correct at distance (softened unless physical)
    const float distSq = distToTarget * distToTarget;
    attenuation /= cb_physicalPointFalloff > 0.5 ? max(distSq, 1e-4) : distSq + 1.0;

    float lightOutputCos = dot(-L, lightForward);
    if (lightOutputCos <= 0.0) return 0.0;

    float3 areaColor = light.color.xyz * light.color.w * attenuation * lightOutputCos;

    // Standard PBR ...
    float roughness = max(material.roughness, 0.04);
    float3 H = normalize(V + L);
    
    float NoV = clamp(dot(N, V), 0.001, 1.0);
    float NoL = clamp(dot(N, L), 0.001, 1.0);
    float HoV = clamp(dot(H, V), 0.001, 1.0);

    float3 F0               = ComputeF0(material.albedo, material.metallic);
    float3 specularFresnel  = Fresnel(F0, HoV);
    
    float3 specRef;
    if (cb_use_Disney_PBR)
        specRef = NoL * CookTorranceSpecular_Disney(N, H, NoL, NoV, specularFresnel, roughness);
    else
        specRef = NoL * CookTorranceSpecular_GSchlick(N, H, NoL, NoV, specularFresnel, roughness);
    specRef *= energyCompensation;
    
    float3 diffRef;
    if (cb_use_Disney_PBR)
    {
        float LoH = clamp(dot(L, H), 0.001, 1.0);
        float3 disneyDiffuse = DisneyDiffuse(material.albedo, NoV, NoL, LoH, roughness);
        diffRef = NoL * (1.0 - specularFresnel) * disneyDiffuse;
    }
    else
    {
        diffRef = NoL * (1.0 - specularFresnel) * (material.albedo / PI);
    }
    
    float3 reflectedLight   = specRef;
    float3 diffuseLight     = diffRef * (1.0 - material.metallic) * occlusion;

    return areaColor * (reflectedLight + diffuseLight);
}

float3 SampleEnvironment(TextureCube cube, SamplerState sampler_cube, float3 dir, float mipLevel)
{
    float2 texelSize = TexelSize(uint(mipLevel), cube);

    float dx = 1.0f * texelSize.x;
    float dy = 1.0f * texelSize.y;
    float dz = 0.5f * (texelSize.x + texelSize.y);

    float3 d0 = cube.SampleLevel(sampler_cube, dir + float3(0.0, 0.0, 0.0), mipLevel).rgb;
    float3 d1 = cube.SampleLevel(sampler_cube, dir + float3(-dx, -dy, -dz), mipLevel).rgb;
    float3 d2 = cube.SampleLevel(sampler_cube, dir + float3(-dx, -dy, +dz), mipLevel).rgb;
    float3 d3 = cube.SampleLevel(sampler_cube, dir + float3(-dx, +dy, +dz), mipLevel).rgb;
    float3 d4 = cube.SampleLevel(sampler_cube, dir + float3(+dx, -dy, -dz), mipLevel).rgb;
    float3 d5 = cube.SampleLevel(sampler_cube, dir + float3(+dx, -dy, +dz), mipLevel).rgb;
    float3 d6 = cube.SampleLevel(sampler_cube, dir + float3(+dx, +dy, -dz), mipLevel).rgb;
    float3 d7 = cube.SampleLevel(sampler_cube, dir + float3(+dx, +dy, +dz), mipLevel).rgb;

    return (d0 + d1 + d2 + d3 + d4 + d5 + d6 + d7) * 0.125f;
}

float3 GetSpecularDominantDir(float3 normal, float3 reflection, float roughness)
{
    const float smoothness = 1.0f - roughness;
    const float lerpFactor = smoothness * (sqrt(smoothness) + roughness);
    
    return lerp(normal, reflection, lerpFactor);
}

float3 FresnelSchlickRoughness(float cosTheta, float3 F0, float roughness)
{
    float smoothness = 1.0 - roughness;
    return F0 + (max(float3(smoothness, smoothness, smoothness), F0) - F0) * pow(1.0 - cosTheta, 5.0);
}

// https://www.unrealengine.com/blog/physically-based-shading-on-mobile
float3 EnvBRDFApprox(float3 specColor, float roughness, float NdV)
{
    const float4 c0 = float4(-1.0f, -0.0275f, -0.572f, 0.022f);
    const float4 c1 = float4(1.0f, 0.0425f, 1.0f, -0.04f);
    float4 r        = roughness * c0 + c1;
    float a004      = min(r.x * r.x, exp2(-9.28f * NdV)) * r.x + r.y;
    float2 AB       = float2(-1.04f, 1.04f) * a004 + r.zw;

    return specColor * AB.x + AB.y;
}

struct IBL
{
    float3 final_color;
    float3 reflectivity;
};

float3 ImageBasedLighting(Material material,
                        float3 normal,
                        float3 V,
                        TextureCube cube, SamplerState sampler_cube,
                        float2 envBRDF,
                        float3 diffuseOcclusion,
                        float specularOcclusion,
                        float3 diffuseNormal,
                        float diffuseWeight = 1.0,
                        float specularWeight = 1.0)
{
    return ComputeIBL_Common(
        diffuseNormal, normal, V, material.albedo, material.metallic, material.roughness, material.F0,
        diffuseOcclusion, specularOcclusion, cube, sampler_cube, envBRDF, diffuseWeight, specularWeight
    );
}

float3 DitherValve(float2 screenPos)
{
    float _dot      = dot(float2(171.0, 231.0), screenPos);
    float3 dither   = float3(_dot, _dot, _dot);
    dither          = frac(dither / float3(103.0, 71.0, 97.0));

    return dither / 255.0;
}

// https://www.shadertoy.com/view/MslGR8
float3 Dither(float2 uv)
{
    // bit-depth of display. Normally 8 but some LCD monitors are 7 or even 6-bit.
    float ditherBit = 8.0;

    // compute grid position
    float gridPosition = frac(dot(uv - float2(0.5, 0.5), float2(1.0/16.0, 10.0/36.0) + 0.25));

    // compute how big the shift should be
    float ditherShift = 0.25 * (1.0 / (pow(2.0, ditherBit) - 1.0));

    // shift the individual colors differently, thus making it even harder to see the dithering pattern
    //float3 ditherShiftRGB = float3(ditherShift, -ditherShift, ditherShift); //subpixel dithering (chromatic)
    float3 ditherShiftRGB = float3(ditherShift, ditherShift, ditherShift); //non-chromatic dithering

    // modify shift acording to grid position.
    ditherShiftRGB = lerp(2.0 * ditherShiftRGB, -2.0 * ditherShiftRGB, gridPosition); //shift acording to grid position.

    // return dither shift
    return 0.5 / 255.0 + ditherShiftRGB;
}

// Mie scattering approximated with Henyey-Greenstein phase function.
float ComputeScattering(float dirDotL)
{
    float scat = 0.95f;
    float e = abs(1.0f + scat * scat - (2.0f * scat) * dirDotL);

    return (1.0f - scat * scat) / pow(e, 0.1f);
}

#endif
