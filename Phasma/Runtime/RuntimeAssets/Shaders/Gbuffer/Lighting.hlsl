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

#define FORWARD_PLUS_MAX_AREA_LIGHTS_PER_TILE 32u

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
    uint        cb_padding;
    float4x4    cb_viewProj;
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

uint ForwardPlusLightIndex(uint entry)
{
    return entry & 65535u;
}

uint ForwardPlusListBase(uint tileIndex)
{
    return tileIndex * FORWARD_PLUS_MAX_LIGHTS_PER_TILE;
}

// Index the array at each sample: DXC drops NonUniform when the texture is a parameter.
#ifdef PE_WEB_PROFILE
#define ShadowMapRef Texture2D
#define SHADOW_MAP(map) map
#else
#define ShadowMapRef int
#define SHADOW_MAP(cascade) Shadow[NonUniformResourceIndex(cascade)]
#endif

float ShadowProjLinear(ShadowMapRef shadowMap, SamplerComparisonState sampler_shadow, float4 sc, float offsetScaled)
{
    float2 pixelPos = sc.xy * SHADOWMAP_SIZE + 0.5f;
    float2 f        = frac(pixelPos);
    float2 pos      = (pixelPos - f) * SHADOWMAP_TEXEL_SIZE;
    float dx        = offsetScaled;
    float dy        = offsetScaled;

    float tlTexel   = SHADOW_MAP(shadowMap).SampleCmpLevelZero(sampler_shadow, float2((pos + float2(-dx, +dy)) / sc.w), sc.z);
    float trTexel   = SHADOW_MAP(shadowMap).SampleCmpLevelZero(sampler_shadow, float2((pos + float2(+dx, +dy)) / sc.w), sc.z);
    float blTexel   = SHADOW_MAP(shadowMap).SampleCmpLevelZero(sampler_shadow, float2((pos + float2(-dx, -dy)) / sc.w), sc.z);
    float brTexel   = SHADOW_MAP(shadowMap).SampleCmpLevelZero(sampler_shadow, float2((pos + float2(+dx, -dy)) / sc.w), sc.z);

    float mixA      = lerp(tlTexel, trTexel, f.x);
    float mixB      = lerp(blTexel, brTexel, f.x);

    return lerp(mixA, mixB, 1 - f.y);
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

float FilterPCF(float4 sc, ShadowMapRef shadowMap, SamplerComparisonState sampler_shadow)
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
            float depth = SHADOW_MAP(shadowMap).Load(int3(pixel, 0)).r;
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
        return ShadowProjLinear(shadowMap, sampler_shadow, sc, 0.0f);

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
                matches += SHADOW_MAP(shadowMap).GatherCmp(sampler_shadow, uv, sc.z);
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
            shadowFactor += ShadowProjLinear(shadowMap, sampler_shadow, float4(sc.xy + float2(dx * x, dy * y), sc.z, sc.w), offsetScaled);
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
    return FilterPCF(coords, i, sampler_Shadow);
#endif
}

#ifndef PE_WEB_PROFILE
// One square virtual map of a light: where its page-table entries start and how large it is.
struct VsmMap
{
    uint firstPage;
    uint pagesPerAxis;
    float size;
};

VsmMap VsmSunMap(uint level)
{
    VsmMap map;
    map.firstPage = level * VSM_PAGES_PER_LEVEL;
    map.pagesPerAxis = VSM_PAGES_PER_AXIS;
    map.size = float(VSM_VIRTUAL_SIZE);
    return map;
}

VsmMap VsmSpotMap(uint slot)
{
    VsmMap map;
    map.firstPage = VSM_SPOT_PAGE_TABLE_OFFSET + slot * VSM_SPOT_PAGES_PER_LEVEL;
    map.pagesPerAxis = VSM_SPOT_PAGES_PER_AXIS;
    map.size = float(VSM_SPOT_VIRTUAL_SIZE);
    return map;
}

VsmMap VsmPointFaceMap(uint face)
{
    VsmMap map;
    map.firstPage = VSM_POINT_PAGE_TABLE_OFFSET + face * VSM_POINT_PAGES_PER_LEVEL;
    map.pagesPerAxis = VSM_POINT_PAGES_PER_AXIS;
    map.size = float(VSM_POINT_VIRTUAL_SIZE);
    return map;
}

float2 VsmClampTexel(VsmMap map, float2 texel)
{
    return clamp(texel, float2(0.0f, 0.0f), float2(map.size - 1e-3f, map.size - 1e-3f));
}

uint VsmPageEntry(VsmMap map, uint2 page)
{
    return VsmPageTable[map.firstPage + page.y * map.pagesPerAxis + page.x];
}

bool VsmHasPage(VsmMap map, float2 texel)
{
    const uint2 page = uint2(floor(VsmClampTexel(map, texel))) / VSM_PAGE_SIZE;
    return VsmPageIsValid(VsmPageEntry(map, page));
}

// Lit fraction of one linear comparison, or -1 when the page is not resident.
float VsmCompare(VsmMap map, float2 texel, float cmpDepth)
{
    const float2 clamped = VsmClampTexel(map, texel);
    const uint2 page = uint2(floor(clamped)) / VSM_PAGE_SIZE;
    const uint entry = VsmPageEntry(map, page);
    if (!VsmPageIsValid(entry))
        return -1.0f;

    // Keep the linear footprint inside the page: its atlas neighbours belong to other pages.
    const float2 local = clamp(clamped - float2(page * VSM_PAGE_SIZE),
                               float2(0.5f, 0.5f),
                               float2(float(VSM_PAGE_SIZE) - 0.5f, float(VSM_PAGE_SIZE) - 0.5f));
    const uint2 physicalPage = uint2(VsmPagePhysX(entry), VsmPagePhysY(entry));
    const float2 atlasUV = (float2(physicalPage * VSM_PAGE_SIZE) + local) / float(VSM_ATLAS_SIZE);
    return VsmPhysicalAtlas.SampleCmpLevelZero(sampler_Shadow, atlasUV, cmpDepth);
}

// 3x3 comparisons filterRadius texels apart, averaged over the resident ones.
float VsmFilter(VsmMap map, float2 centerTexel, float cmpDepth, float filterRadius)
{
    if (filterRadius <= 0.0f)
    {
        const float tap = VsmCompare(map, centerTexel, cmpDepth);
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
            const float2 texel = centerTexel + float2(float(dx), float(dy)) * filterRadius;
            const float tap = VsmCompare(map, texel, cmpDepth);
            if (tap >= 0.0f)
            {
                sum += tap;
                validCount += 1.0f;
            }
        }
    }

    return sum / max(validCount, 1.0f);
}

bool OutsideShadowMap(float3 proj)
{
    return any(proj.xy < 0.0f) || any(proj.xy > 1.0f) || proj.z < 0.0f || proj.z > 1.0f;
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

        if (OutsideShadowMap(proj))
            continue;

        const VsmMap map = VsmSunMap(level);
        const float2 centerTexel = proj.xy * map.size;
        if (!VsmHasPage(map, centerTexel))
            continue;

        const float zBias = clamp((1.0f / map.size) * tan(acos(safeNdL)), 0.0f, 2.0f / map.size);
        return VsmFilter(map, centerTexel, proj.z + zBias, filterRadius);
    }

    return 1.0f;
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

float BiasLocalDepth(float depth)
{
    return saturate(depth + max(depth * 0.005f, 1e-6f));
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

    neighborCmpDepth = BiasLocalDepth(neighborProj.z);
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
    const float cmpDepth = BiasLocalDepth(proj.z);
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
    if (OutsideShadowMap(proj))
        return 1.0f;

    if (vsmEnabled == 2u)
        return FilterLocalShadow(slot, proj, 0.0f);

    const VsmMap map = VsmSpotMap(slot);
    const float2 centerTexel = proj.xy * map.size;
    if (!VsmHasPage(map, centerTexel))
        return 1.0f;

    return VsmFilter(map, centerTexel, BiasLocalDepth(proj.z), max(pc.shadow_filter_radius, 0.0f));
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
        return VsmCompare(VsmPointFaceMap(faceBase + centerFace), tapTexelF, centerCmpDepth);

    uint neighborFaceLevel;
    float2 neighborUV;
    float neighborCmpDepth;
    if (!ReprojectPointTap(faceBase, centerVP, lightPos, biasedDir, tapUV,
                           neighborFaceLevel, neighborUV, neighborCmpDepth))
    {
        return 1.0f;
    }

    float2 neighborTexelF = neighborUV * float(VSM_POINT_VIRTUAL_SIZE);
    return VsmCompare(VsmPointFaceMap(neighborFaceLevel), neighborTexelF, neighborCmpDepth);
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

    const VsmMap map = VsmPointFaceMap(faceLevel);
    const float2 centerTexelF = proj.xy * map.size;
    if (!VsmHasPage(map, centerTexelF))
        return 1.0f;

    const float cmpDepth = BiasLocalDepth(proj.z);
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
        if (OutsideShadowMap(proj))
            continue;

        int2 texel = clamp(int2(floor(proj.xy * float(VSM_VIRTUAL_SIZE))),
                           int2(0, 0),
                           int2(int(VSM_VIRTUAL_SIZE) - 1, int(VSM_VIRTUAL_SIZE) - 1));
        uint2 page = uint2(texel) / VSM_PAGE_SIZE;
        uint entry = VsmPageEntry(VsmSunMap(level), page);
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

// Light a surface point reflects to V per unit of light arriving along L, cosine included. L is above the surface.
float3 EvaluateBrdf(Material material, float3 N, float3 V, float3 L, float3 occlusion, float3 energyCompensation)
{
    const float roughness = max(material.roughness, 0.04);
    const float3 H = normalize(V + L);
    const float NoV = clamp(dot(N, V), 0.001, 1.0);
    const float NoL = clamp(dot(N, L), 0.001, 1.0);
    const float HoV = clamp(dot(H, V), 0.001, 1.0);
    const float3 fresnel = Fresnel(ComputeF0(material.albedo, material.metallic), HoV);

    float3 specular;
    float3 diffuse;
    if (cb_use_Disney_PBR)
    {
        const float LoH = clamp(dot(L, H), 0.001, 1.0);
        specular = CookTorranceSpecular_Disney(N, H, NoL, NoV, fresnel, roughness);
        diffuse = DisneyDiffuse(material.albedo, NoV, NoL, LoH, roughness);
    }
    else
    {
        specular = CookTorranceSpecular_GSchlick(N, H, NoL, NoV, fresnel, roughness);
        diffuse = material.albedo / PI;
    }

    const float3 diffuseWeight = (1.0 - fresnel) * (1.0 - material.metallic) * occlusion;
    return NoL * (specular * energyCompensation + diffuse * diffuseWeight);
}

// Fades to zero at the light's range.
float RangeWindow(float lightDist, float range)
{
    const float ratio = lightDist / range;
    const float window = max(0.0, 1.0 - ratio * ratio);
    return window * window;
}

float PunctualAttenuation(float lightDist, float range)
{
    const float window = RangeWindow(lightDist, range);

    // Physical mode: intensity is luminance * distance^2.
    return cb_physicalPointFalloff > 0.5 ? window / max(lightDist * lightDist, 1e-4) : window;
}

float3 DirectLight(DirectionalLight light, Material material, float3 worldPos, float3 V, float3 N, float3 occlusion, float shadow, float3 energyCompensation)
{
    const float3 L = -RotateVectorByQuat(float3(0, 0, -1), light.rotation);
    if (dot(N, L) <= 0.0)
        return 0.0;

    const float3 radiance = light.color.rgb * light.color.a * shadow;
    return radiance * EvaluateBrdf(material, N, V, L, occlusion, energyCompensation);
}

float3 ComputePointLight(int lightIndex, Material material, float3 worldPos, float3 V, float3 N, float3 occlusion, float3 energyCompensation)
{
    const PointLight light = LoadPointLight(lightIndex);
    const float3 toLight = light.position.xyz - worldPos;
    const float range = light.position.w;
    const float lightDist = max(0.1, length(toLight));
    if (lightDist > range)
        return 0.0;

    const float3 L = normalize(toLight);
    if (dot(N, L) <= 0.0)
        return 0.0;

    float3 radiance = light.color.rgb * light.color.w * PunctualAttenuation(lightDist, range);
#ifndef PE_WEB_PROFILE
    radiance *= SampleVsmPointShadow(lightIndex, worldPos, N);
#endif

    return radiance * EvaluateBrdf(material, N, V, L, occlusion, energyCompensation);
}

float3 ComputeSpotLight(int lightIndex, Material material, float3 worldPos, float3 V, float3 N, float3 occlusion, float3 energyCompensation)
{
    const SpotLight light = LoadSpotLight(lightIndex);
    const float3 toLight = light.position.xyz - worldPos;
    const float range = light.position.w;
    const float lightDist = max(0.1, length(toLight));
    if (lightDist > range)
        return 0.0;

    // params.x: inner half angle, params.y: width of the falloff outside it, both in degrees
    const float3 L = normalize(toLight);
    const float3 spotDir = normalize(RotateVectorByQuat(float3(0, 0, -1), light.rotation));
    const float cosAngle = dot(-L, spotDir);
    const float cosInner = cos(radians(light.params.x));
    const float cosOuter = cos(radians(light.params.x + light.params.y));
    if (cosAngle < cosOuter || dot(N, L) <= 0.0)
        return 0.0;

    const float cone = smoothstep(cosOuter, cosInner, cosAngle);
    float3 radiance = light.color.rgb * light.color.w * PunctualAttenuation(lightDist, range) * cone;
#ifndef PE_WEB_PROFILE
    radiance *= SampleVsmSpotShadow(uint(lightIndex), worldPos, N);
#endif

    return radiance * EvaluateBrdf(material, N, V, L, occlusion, energyCompensation);
}

struct AreaRect
{
    float3 center;
    float3 forward;
    float3 right;
    float3 up;
    float2 halfSize;
};

AreaRect AreaLightRect(AreaLight light)
{
    AreaRect rect;
    rect.center = light.position.xyz;
    rect.forward = normalize(RotateVectorByQuat(float3(0, 0, -1), light.rotation));
    rect.right = normalize(RotateVectorByQuat(float3(1, 0, 0), light.rotation));
    rect.up = normalize(cross(rect.right, rect.forward));
    rect.halfSize = light.size.xy * 0.5;
    return rect;
}

// The point of the rectangle nearest to a point on its plane.
float3 ClampToRect(AreaRect rect, float3 pointOnPlane)
{
    const float3 local = pointOnPlane - rect.center;
    const float2 uv = clamp(float2(dot(local, rect.right), dot(local, rect.up)), -rect.halfSize, rect.halfSize);
    return rect.center + rect.right * uv.x + rect.up * uv.y;
}

// Karis' representative point: where the mirror ray meets the rectangle, else the closest point.
float3 AreaRepresentativePoint(AreaRect rect, float3 worldPos, float3 R, float3 closestPoint)
{
    const float denom = dot(R, rect.forward);
    if (abs(denom) <= 0.001)
        return closestPoint;

    const float t = dot(rect.center - worldPos, rect.forward) / denom;
    return t > 0 ? ClampToRect(rect, worldPos + t * R) : closestPoint;
}

struct LightPathPoint
{
    float4 position; // .w = reach
    float strength;
};

LightPathPoint LoadLightPathPoint(uint index)
{
    const uint offset = cb_offsetAreaLights + cb_numAreaLights * 64 + index * 32;
    LightPathPoint pathPoint;
    pathPoint.position = asfloat(LightsBuffer.Load4(offset));
    pathPoint.strength = asfloat(LightsBuffer.Load(offset + 16));
    return pathPoint;
}

struct LightPathSum
{
    float3 arriving; // towards the light, as long as it is strong
    float3 source;   // where most of it comes from
    float3 along;    // the way the path runs there
};

// Every straight piece of the path is a line light: the closed integral of toLight / (distance^2 + soften)^1.5.
LightPathSum GatherLightPath(AreaLight light, float3 worldPos, float3 N)
{
    const uint first = uint(light.size.z);
    const uint count = uint(light.size.w);
    const float soften = cb_physicalPointFalloff > 0.5 ? 1e-4 : 1.0;

    LightPathSum sum = (LightPathSum)0;
    float weight = 1e-6f;
    LightPathPoint end = LoadLightPathPoint(first);
    for (uint i = 1u; i < count; ++i)
    {
        const LightPathPoint start = end;
        end = LoadLightPathPoint(first + i);

        const float3 piece = end.position.xyz - start.position.xyz;
        const float span = max(length(piece), 1e-4f);
        const float3 along = piece / span;
        const float3 toStart = start.position.xyz - worldPos;
        const float foot = -dot(toStart, along);
        const float nearest = saturate(foot / span);
        const float nearestDist = length(toStart + piece * nearest);
        const float reach = lerp(start.position.w, end.position.w, nearest);
        if (nearestDist >= reach)
            continue;

        const float3 toFoot = toStart + along * foot;
        const float height = dot(toFoot, toFoot) + soften;
        const float2 ends = float2(-foot, span - foot);
        const float2 inv = rsqrt(height + ends * ends);
        float3 arriving = toFoot * ((ends.y * inv.y - ends.x * inv.x) / height) + along * (inv.x - inv.y);
        arriving *= 0.5f * (start.strength + end.strength) * RangeWindow(nearestDist, reach);
        if (dot(N, arriving) <= 0.0f)
            continue;

        const float strength = length(arriving);
        sum.arriving += arriving;
        sum.source += strength * (start.position.xyz + piece * lerp(0.5f, nearest, 0.5f));
        sum.along += strength * along;
        weight += strength;
    }

    sum.source /= weight;
    sum.along /= weight;
    return sum;
}

// How much of the way is free: a march through the depth picture. Loads, for a filtered depth is a wall at every edge.
float ScreenVisibility(float3 from, float3 to, float offset)
{
    const uint steps = 14u;
    const float4 clipFrom = mul(float4(from, 1.0f), cb_viewProj);
    const float4 clipTo = mul(float4(to, 1.0f), cb_viewProj);
    const float4 seenDepth = mul(cb_invViewProj, float4(cb_camForward.xyz, 0.0f));
    const float4 seenScale = mul(cb_invViewProj, float4(0.0f, 0.0f, 0.0f, 1.0f));
    const float2 depths = float2(dot(from, cb_camForward.xyz), dot(to, cb_camForward.xyz));
    const float way = length(to - from);

    float hidden = 0.0f;
    for (uint i = 0u; i < steps; ++i)
    {
        const float at = (float(i) + offset) / float(steps);
        const float t = at * lerp(at, 1.0f, 0.5f); // closer together near the surface
        const float4 clip = lerp(clipFrom, clipTo, t);
        const float2 ndc = clip.xy / clip.w;
        const float2 uv = NdcToUv(ndc);
        if (any(uv != saturate(uv)))
            break;

        // What is seen there hides the light if the way runs less than half a metre behind it.
        const float4 seen = float4(ndc, Depth.Load(int3(uv * pc.framebufferSize, 0)).r, 1.0f);
        const float behind = lerp(depths.x, depths.y, t) - dot(seen, seenDepth) / dot(seen, seenScale);
        const float soft = 0.05f + 0.25f * t * way;
        hidden = max(hidden, smoothstep(0.03f, 0.03f + soft, behind) * (1.0f - smoothstep(0.5f, 0.9f, behind)));
    }

    return 1.0f - hidden;
}

float3 ComputeLightPath(AreaLight light, Material material, float3 worldPos, float3 V, float3 N, float3 occlusion, float3 energyCompensation)
{
    const float3 fromLight = worldPos - light.position.xyz;
    if (dot(fromLight, fromLight) > light.position.w * light.position.w)
        return 0.0f;

    const LightPathSum sum = GatherLightPath(light, worldPos, N);
    const float strength = length(sum.arriving);
    if (strength * light.color.w <= 1e-3f)
        return 0.0f;

    // The light is a little wide, so its shadows are soft: rays to four places round its middle, with steps between each other's.
    const uint rays = 4u;
    const float halfWidth = 0.18f;
    float visible = 0.0f;
    for (uint i = 0u; i < rays; ++i)
    {
        const float at = (float(i) + 0.5f) / float(rays);
        const float3 target = sum.source + sum.along * halfWidth * (2.0f * at - 1.0f);
        visible += ScreenVisibility(worldPos + N * 0.04f, target, frac(at + 0.5f * float(i & 1u)));
    }

    const float3 radiance = light.color.rgb * light.color.w * strength * visible / float(rays);
    return radiance * EvaluateBrdf(material, N, V, sum.arriving / strength, occlusion, energyCompensation);
}

float3 ComputeAreaLight(int lightIndex, Material material, float3 worldPos, float3 V, float3 N, float3 occlusion, float3 energyCompensation)
{
    const AreaLight light = LoadAreaLight(lightIndex);
    if (light.size.w > 0.0f)
        return ComputeLightPath(light, material, worldPos, V, N, occlusion, energyCompensation);

    const float range = light.position.w;

    // Conservative range test before constructing the rectangle basis and closest point.
    const float3 fromLight = worldPos - light.position.xyz;
    const float bound = range + 0.5f * length(light.size.xy);
    if (dot(fromLight, fromLight) > bound * bound)
        return 0.0f;

    const AreaRect rect = AreaLightRect(light);
    const float3 pointOnPlane = worldPos - rect.forward * dot(fromLight, rect.forward);
    const float3 closestPoint = ClampToRect(rect, pointOnPlane);
    const float closestDist = length(closestPoint - worldPos);
    if (closestDist > range)
        return 0.0;

    const float3 target = AreaRepresentativePoint(rect, worldPos, reflect(-V, N), closestPoint);
    const float3 toTarget = target - worldPos;
    const float3 L = normalize(toTarget);
    const float emitterCos = dot(-L, rect.forward);
    if (emitterCos <= 0.0 || dot(N, L) <= 0.0)
        return 0.0;

    // The window follows the rectangle's outline; the inverse square (softened unless physical) follows the target.
    const float distSq = dot(toTarget, toTarget);
    const float falloff = cb_physicalPointFalloff > 0.5 ? max(distSq, 1e-4) : distSq + 1.0;
    const float attenuation = RangeWindow(closestDist, range) / falloff;
    const float3 radiance = light.color.rgb * light.color.w * attenuation * emitterCos;
    return radiance * EvaluateBrdf(material, N, V, L, occlusion, energyCompensation);
}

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

#endif
