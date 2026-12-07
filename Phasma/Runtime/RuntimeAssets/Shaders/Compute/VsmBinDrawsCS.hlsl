#include "../Common/Structures.hlsl"
#include "../Shadows/VsmCommon.hlsl"
#include "ClusterCommon.hlsl"

[[vk::binding(0, 0)]] StructuredBuffer<DrawIndexedIndirectCommand> RegularIndirectIn;
[[vk::binding(1, 0)]] StructuredBuffer<uint> ShadowCounters;
[[vk::binding(2, 0)]] StructuredBuffer<Mesh_Constants> MeshConstants;
[[vk::binding(3, 0)]] ByteAddressBuffer NodeData;
[[vk::binding(4, 0)]] StructuredBuffer<uint4> DirtyPages;
[[vk::binding(5, 0)]] RWStructuredBuffer<uint> PageCounters;
[[vk::binding(6, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> PageIndirectOut;

static const uint VSM_MAX_DIRTY_PAGES_PER_LEVEL = 64u;

struct PushConstants_VsmBinDraws
{
    float4x4 levelViewProj;
    uint dirtyPageOffset;
    uint dirtyPageCount;
    uint maxInputDraws;
    uint maxDrawsPerPage;
    uint dispatchStride;
    uint counterIndex;
    uint pad1;
    uint pad2;
};
[[vk::push_constant]] PushConstants_VsmBinDraws pc;

void TransformAABB(float3 localMin,
                   float3 localMax,
                   float4x4 worldMatrix,
                   out float3 worldMin,
                   out float3 worldMax)
{
    float3 translation = float3(worldMatrix[3][0], worldMatrix[3][1], worldMatrix[3][2]);
    worldMin = translation;
    worldMax = translation;

    for (int i = 0; i < 3; ++i)
    {
        float3 col = float3(worldMatrix[i][0], worldMatrix[i][1], worldMatrix[i][2]);
        float3 a = col * localMin[i];
        float3 b = col * localMax[i];
        worldMin += min(a, b);
        worldMax += max(a, b);
    }
}

void AppendDrawToPage(uint pageIdx, DrawIndexedIndirectCommand cmd, uint totalInputDraws)
{
    uint slot = 0u;
    InterlockedAdd(PageCounters[pageIdx], 1u, slot);

    if (slot < pc.maxDrawsPerPage)
    {
        PageIndirectOut[pageIdx * pc.maxDrawsPerPage + slot] = cmd;
    }
    else
    {
        uint dummy = 0u;
        InterlockedMin(PageCounters[pageIdx], pc.maxDrawsPerPage, dummy);
        InterlockedMax(PageCounters[VSM_MAX_DIRTY_PAGES_PER_LEVEL + pageIdx], totalInputDraws, dummy);
    }
}

bool ComputeCasterPageBounds(float3 aabbMin,
                             float3 aabbMax,
                             out uint minPx,
                             out uint maxPx,
                             out uint minPy,
                             out uint maxPy)
{
    minPx = 0u;
    maxPx = 0u;
    minPy = 0u;
    maxPy = 0u;

    float3 corners[8] = {
        float3(aabbMin.x, aabbMin.y, aabbMin.z),
        float3(aabbMax.x, aabbMin.y, aabbMin.z),
        float3(aabbMin.x, aabbMax.y, aabbMin.z),
        float3(aabbMax.x, aabbMax.y, aabbMin.z),
        float3(aabbMin.x, aabbMin.y, aabbMax.z),
        float3(aabbMax.x, aabbMin.y, aabbMax.z),
        float3(aabbMin.x, aabbMax.y, aabbMax.z),
        float3(aabbMax.x, aabbMax.y, aabbMax.z)
    };

    float minU = 1e30;
    float minV = 1e30;
    float maxU = -1e30;
    float maxV = -1e30;
    float minZ = 1e30;
    float maxZ = -1e30;
    bool anyValid = false;

    [unroll]
    for (int i = 0; i < 8; ++i)
    {
        float4 clip = mul(float4(corners[i], 1.0), pc.levelViewProj);
        if (abs(clip.w) < 1e-6)
            continue;

        float3 ndc = clip.xyz / clip.w;
        float2 uv = ndc.xy * 0.5 + 0.5;
        minU = min(minU, uv.x);
        minV = min(minV, uv.y);
        maxU = max(maxU, uv.x);
        maxV = max(maxV, uv.y);
        minZ = min(minZ, ndc.z);
        maxZ = max(maxZ, ndc.z);
        anyValid = true;
    }

    if (!anyValid)
        return false;

    float padUV = 1.5 / float(VSM_VIRTUAL_SIZE);
    minU -= padUV;
    minV -= padUV;
    maxU += padUV;
    maxV += padUV;

    if (maxU < 0.0 || minU > 1.0 || maxV < 0.0 || minV > 1.0 || maxZ < 0.0 || minZ > 1.0)
        return false;

    int maxIdx = int(VSM_PAGES_PER_AXIS) - 1;
    minPx = uint(clamp(int(floor(minU * float(VSM_PAGES_PER_AXIS))), 0, maxIdx));
    maxPx = uint(clamp(int(floor(maxU * float(VSM_PAGES_PER_AXIS))), 0, maxIdx));
    minPy = uint(clamp(int(floor(minV * float(VSM_PAGES_PER_AXIS))), 0, maxIdx));
    maxPy = uint(clamp(int(floor(maxV * float(VSM_PAGES_PER_AXIS))), 0, maxIdx));
    return true;
}

[numthreads(64, 1, 1)]
void mainCS(uint3 dtid : SV_DispatchThreadID)
{
    if (pc.dirtyPageCount == 0u || pc.dispatchStride == 0u)
        return;

    uint drawCount = min(ShadowCounters[pc.counterIndex], pc.maxInputDraws);

    for (uint drawIdx = dtid.x; drawIdx < drawCount; drawIdx += pc.dispatchStride)
    {
        DrawIndexedIndirectCommand cmd = RegularIndirectIn[drawIdx];
        if (cmd.indexCount == 0u || cmd.instanceCount == 0u)
            continue;

        // Batched skinned draws encode DrawInstanceIds offsets in firstInstance rather than mesh indices.
        if (cmd.instanceCount > 1u)
        {
            for (uint p = 0u; p < pc.dirtyPageCount; ++p)
                AppendDrawToPage(p, cmd, drawCount);

            continue;
        }

        Mesh_Constants mc = MeshConstants[cmd.firstInstance];
        float3 localMin = float3(mc.aabbMinX, mc.aabbMinY, mc.aabbMinZ);
        float3 localMax = float3(mc.aabbMaxX, mc.aabbMaxY, mc.aabbMaxZ);
        float4x4 world = PeLoadMatrix(NodeData, mc.meshDataOffset);

        float3 aabbMin;
        float3 aabbMax;
        TransformAABB(localMin, localMax, world, aabbMin, aabbMax);

        uint2 nodeVisibility = NodeData.Load2(mc.meshDataOffset + 128u);
        if (nodeVisibility.y != 0u)
        {
            aabbMin = asfloat(NodeData.Load3(nodeVisibility.y));
            aabbMax = asfloat(NodeData.Load3(nodeVisibility.y + 16u));
        }

        if ((mc.editorFlags & PE_EDITOR_FLAG_WPO) != 0u)
        {
            float wpoPad = abs(mc.wpoAmplitude);
            aabbMin -= wpoPad;
            aabbMax += wpoPad;
        }

        uint minPx;
        uint maxPx;
        uint minPy;
        uint maxPy;
        if (!ComputeCasterPageBounds(aabbMin, aabbMax, minPx, maxPx, minPy, maxPy))
            continue;

        for (uint p = 0u; p < pc.dirtyPageCount; ++p)
        {
            uint4 dp = DirtyPages[pc.dirtyPageOffset + p];
            if (dp.x >= minPx && dp.x <= maxPx && dp.y >= minPy && dp.y <= maxPy)
                AppendDrawToPage(p, cmd, drawCount);
        }
    }
}
