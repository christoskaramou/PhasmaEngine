#include "../Common/Common.hlsl"
#include "../Common/Structures.hlsl"

#ifndef FORWARD_PLUS_TILE_SIZE
#define FORWARD_PLUS_TILE_SIZE 16
#endif

#ifndef FORWARD_PLUS_MAX_LIGHTS_PER_TILE
#define FORWARD_PLUS_MAX_LIGHTS_PER_TILE 128
#endif

[[vk::binding(0, 0)]] RWStructuredBuffer<uint4> TileLightData : register(u0, space0);
[[vk::binding(1, 0)]] RWStructuredBuffer<uint> PointLightIndices : register(u1, space0);
[[vk::binding(2, 0)]] RWStructuredBuffer<uint> SpotLightIndices : register(u2, space0);

[[vk::binding(3, 0)]] cbuffer LightSystemUBO : register(b3, space0)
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

[[vk::binding(4, 0)]] cbuffer ForwardPlusCullingUBO : register(b4, space0)
{
    float4x4 cb_viewProj;
    float4 cb_cameraRight;
    float4 cb_cameraUp;
    float4 cb_framebufferAndTiles; // xy: framebuffer size, zw: tile counts
};

[[vk::binding(5, 0)]] ByteAddressBuffer LightsBuffer : register(t5, space0);

groupshared uint gs_pointCount;
groupshared uint gs_spotCount;
groupshared uint gs_overflowMask;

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

bool SphereOverlapsTile(float3 center, float radius, float2 ndcMin, float2 ndcMax)
{
    // Pull the four inward clip-space tile planes back into world space.
    // Testing before dividing by w also handles spheres crossing the eye.
    float4 clip = mul(float4(center, 1.0f), cb_viewProj);
    float4x4 columns = transpose(cb_viewProj);
    float3 x = columns[0].xyz;
    float3 y = columns[1].xyz;
    float3 w = columns[3].xyz;

    float4 distances = float4(clip.xy - ndcMin * clip.w, ndcMax * clip.w - clip.xy);
    float4 scales = float4(length(x - ndcMin.x * w), length(y - ndcMin.y * w),
                           length(x - ndcMax.x * w), length(y - ndcMax.y * w));
    return all(distances >= -radius * scales);
}

[numthreads(64, 1, 1)]
void mainCS(uint3 groupId : SV_GroupID, uint3 groupThreadId : SV_GroupThreadID)
{
    uint tileCountX = (uint)cb_framebufferAndTiles.z;
    uint tileCountY = (uint)cb_framebufferAndTiles.w;
    if (groupId.x >= tileCountX || groupId.y >= tileCountY)
        return;

    uint tileIndex = groupId.y * tileCountX + groupId.x;
    uint listBase = tileIndex * FORWARD_PLUS_MAX_LIGHTS_PER_TILE;

    if (groupThreadId.x == 0)
    {
        gs_pointCount = 0;
        gs_spotCount = 0;
        gs_overflowMask = 0;
        TileLightData[tileIndex] = uint4(0, 0, 0, 0);
    }

    GroupMemoryBarrierWithGroupSync();

    float2 tileMin = float2(groupId.xy) * FORWARD_PLUS_TILE_SIZE;
    float2 tileMax = min(tileMin + FORWARD_PLUS_TILE_SIZE, cb_framebufferAndTiles.xy);

    float2 ndcMin = UvToNdc(tileMin / cb_framebufferAndTiles.xy);
    float2 ndcMax = UvToNdc(tileMax / cb_framebufferAndTiles.xy);

    for (uint i = groupThreadId.x; i < cb_numPointLights; i += 64)
    {
        PointLight light = LoadPointLight(i);
        if (SphereOverlapsTile(light.position.xyz, light.position.w, ndcMin, ndcMax))
        {
            uint slot;
            InterlockedAdd(gs_pointCount, 1, slot);
            if (slot < FORWARD_PLUS_MAX_LIGHTS_PER_TILE)
                PointLightIndices[listBase + slot] = i;
            else
                InterlockedOr(gs_overflowMask, 1);
        }
    }

    for (uint j = groupThreadId.x; j < cb_numSpotLights; j += 64)
    {
        SpotLight light = LoadSpotLight(j);
        if (SphereOverlapsTile(light.position.xyz, light.position.w, ndcMin, ndcMax))
        {
            uint slot;
            InterlockedAdd(gs_spotCount, 1, slot);
            if (slot < FORWARD_PLUS_MAX_LIGHTS_PER_TILE)
                SpotLightIndices[listBase + slot] = j;
            else
                InterlockedOr(gs_overflowMask, 2);
        }
    }

    GroupMemoryBarrierWithGroupSync();

    if (groupThreadId.x == 0)
    {
        TileLightData[tileIndex] = uint4(min(gs_pointCount, (uint)FORWARD_PLUS_MAX_LIGHTS_PER_TILE),
                                         min(gs_spotCount, (uint)FORWARD_PLUS_MAX_LIGHTS_PER_TILE),
                                         gs_overflowMask,
                                         0);
    }
}
