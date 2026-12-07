#include "../Common/Structures.hlsl"
#include "../Common/MaterialFlags.hlsl"
#include "../Common/DeformedGeometry.hlsl"
#include "../Compute/ClusterCommon.hlsl"

struct PushConstants_ClusterClassify
{
    uint width;
    uint height;
    uint tileCountX;
    uint maxTilesPerBucket;
    uint flags;
};

[[vk::push_constant]] PushConstants_ClusterClassify pc;

[[vk::binding(0, 0)]] Texture2D<uint4> pe_visibility;
[[vk::binding(1, 0)]] StructuredBuffer<Mesh_Constants> pe_constants;
[[vk::binding(2, 0)]] RWByteAddressBuffer TileIndirectArgs;
[[vk::binding(3, 0)]] RWStructuredBuffer<uint> TileLists;

groupshared uint gs_mask;

[numthreads(1, 1, 1)]
void mainResetCS()
{
    [unroll]
    for (uint b = 0u; b < 3u; ++b)
    {
        TileIndirectArgs.Store4(b * 16u, uint4(6u, 0u, 0u, 0u));
    }
}

[numthreads(8, 8, 1)]
void mainClassifyCS(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    if (index == 0u)
        gs_mask = 0u;

    GroupMemoryBarrierWithGroupSync();

    const bool openpbrActive = (pc.flags & 1u) != 0u;
    const bool skipLightingPass = (pc.flags & 2u) != 0u;
    const uint2 basePx = group.xy * 16u + local.xy * 2u;

    uint localMask = 0u;

    [unroll]
    for (uint dy = 0u; dy < 2u; ++dy)
    {
        [unroll]
        for (uint dx = 0u; dx < 2u; ++dx)
        {
            const uint2 px = basePx + uint2(dx, dy);
            if (px.x >= pc.width || px.y >= pc.height)
                continue;

            const uint4 vis = pe_visibility.Load(int3(px, 0));
            if (vis.x == 0u)
            {
                localMask |= 1u;
                continue;
            }

            const Mesh_Constants mc = pe_constants[vis.x - 1u];
            const bool ineligible = (openpbrActive && (mc.editorFlags & 32u) != 0u) ||
                                    mc.clusterBvhRootCount == 0u ||
                                    (mc.renderType != 1u && mc.renderType != 2u) ||
                                    (mc.editorFlags & 20u) != 0u;
            if (ineligible)
                continue;

            localMask |= 2u;

            const bool isSimple = (mc.editorFlags & PE_EDITOR_FLAG_CLUSTER_PACKED_VERTICES) != 0u &&
                                  (mc.editorFlags & PE_EDITOR_FLAG_DEFORMED) == 0u &&
                                  (mc.editorFlags & PE_EDITOR_FLAG_DISPLACED) == 0u &&
                                  (mc.editorFlags & PE_EDITOR_FLAG_WPO) == 0u &&
                                  !HasTexture(mc.textureMask, TEX_EMISSIVE_BIT);
            if (!isSimple)
                localMask |= 4u;
        }
    }

    const uint waveMask = WaveActiveBitOr(localMask);
    if (WaveIsFirstLane() && waveMask != 0u)
        InterlockedOr(gs_mask, waveMask);

    GroupMemoryBarrierWithGroupSync();

    if (index != 0u)
        return;

    const uint mask = gs_mask;
    const bool hasSky = (mask & 1u) != 0u;
    const bool hasCluster = (mask & 2u) != 0u;
    const bool hasComplex = (mask & 4u) != 0u;

    uint bucket = 0xFFFFFFFFu;
    if (!hasCluster)
    {
        if (hasSky && skipLightingPass)
            bucket = 0u;
    }
    else if (!hasComplex)
    {
        bucket = 1u;
    }
    else
    {
        bucket = 2u;
    }

    if (bucket == 0xFFFFFFFFu)
        return;

    uint slot = 0u;
    TileIndirectArgs.InterlockedAdd(bucket * 16u + 4u, 1u, slot);
    if (slot < pc.maxTilesPerBucket)
    {
        const uint packedTile = (group.y << 16u) | group.x;
        TileLists[bucket * pc.maxTilesPerBucket + slot] = packedTile;
    }
}
