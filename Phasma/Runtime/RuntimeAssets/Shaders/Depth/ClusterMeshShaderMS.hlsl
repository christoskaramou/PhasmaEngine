#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"
#include "../Common/MaterialFlags.hlsl"
#include "../Common/DeformedGeometry.hlsl"
#include "../Compute/ClusterCommon.hlsl"

static const uint MAX_CLUSTER_VERTS = 128u;
static const uint MAX_CLUSTER_PRIMS = 128u;
static const uint VERTEX_HASH_SIZE = 256u;

[[vk::push_constant]] PushConstants_DepthPass pc;
[[vk::binding(0, 0)]] ByteAddressBuffer data;
[[vk::binding(1, 0)]] StructuredBuffer<Mesh_Constants> constants;
[[vk::binding(2, 0)]] ByteAddressBuffer GeometryBuffer;
[[vk::binding(3, 0)]] ByteAddressBuffer ClusterPositions;
[[vk::binding(4, 0)]] ByteAddressBuffer ClusterAttributes;
[[vk::binding(5, 0)]] StructuredBuffer<DrawIndexedIndirectCommand> ClusterDraws;
[[vk::binding(6, 0)]] StructuredBuffer<uint> Counters;
[[vk::binding(7, 0)]] ByteAddressBuffer pe_deformed;
[[vk::binding(8, 0)]] StructuredBuffer<MaterialGpuData> MaterialTable;
[[vk::binding(9, 0)]] ByteAddressBuffer MaterialBytes;

[[vk::binding(1, 1)]] SamplerState material_sampler : register(s1, space1);
[[vk::binding(0, 2)]] Texture2D pe_textures[] : register(t0, space100);

groupshared uint gs_hashKeys[VERTEX_HASH_SIZE];
groupshared uint gs_hashVals[VERTEX_HASH_SIZE];
groupshared uint gs_uniqueVerts[MAX_CLUSTER_VERTS];
groupshared uint gs_vertCount;
groupshared uint gs_triCount;
groupshared float4 gs_clipPos[MAX_CLUSTER_VERTS];
groupshared uint3 gs_triLocalIndices[MAX_CLUSTER_PRIMS];

float4x4 LoadMatrix(uint offset)
{
    float4x4 result;
    result[0] = asfloat(data.Load4(offset + 0u));
    result[1] = asfloat(data.Load4(offset + 16u));
    result[2] = asfloat(data.Load4(offset + 32u));
    result[3] = asfloat(data.Load4(offset + 48u));
    return result;
}

void InsertVertexKey(uint key)
{
    uint h = (key * 2654435761u) & (VERTEX_HASH_SIZE - 1u);
    for (uint probe = 0u; probe < VERTEX_HASH_SIZE; ++probe)
    {
        uint slot = (h + probe) & (VERTEX_HASH_SIZE - 1u);
        uint prev;
        InterlockedCompareExchange(gs_hashKeys[slot], 0xFFFFFFFFu, key, prev);
        if (prev == 0xFFFFFFFFu || prev == key)
            return;
    }
}

uint LookupVertex(uint key)
{
    uint h = (key * 2654435761u) & (VERTEX_HASH_SIZE - 1u);
    for (uint probe = 0u; probe < VERTEX_HASH_SIZE; ++probe)
    {
        uint slot = (h + probe) & (VERTEX_HASH_SIZE - 1u);
        if (gs_hashKeys[slot] == key)
            return gs_hashVals[slot];
        if (gs_hashKeys[slot] == 0xFFFFFFFFu)
            return 0xFFFFFFFFu;
    }
    return 0xFFFFFFFFu;
}

[outputtopology("triangle")]
[numthreads(128, 1, 1)]
void mainMS(uint3 gid : SV_GroupID,
            uint gtid : SV_GroupThreadID,
            out vertices VS_OUTPUT_Position_Uv_ID verts[MAX_CLUSTER_VERTS],
            out indices uint3 tris[MAX_CLUSTER_PRIMS])
{
    uint counterIdx = asuint(pc.padding0);
    uint clusterCap = asuint(pc.padding1);
    uint positionsOffset = asuint(pc.padding2);
    uint clusterSlot = gid.y * 65535u + gid.x;
    uint activeCount = min(Counters[counterIdx], clusterCap);

    uint outVertCount = 0u;
    uint outTriCount = 0u;
    uint instanceIdx = 0u;
    uint globalVertId = 0u;
    float alphaFactor = 1.0f;
    float2 vertUv = float2(0.0f, 0.0f);
    float4 vertClipPos = float4(0.0f, 0.0f, 0.0f, 1.0f);

    if (clusterSlot < activeCount)
    {
        DrawIndexedIndirectCommand cmd = ClusterDraws[clusterSlot];
        uint triCount = min(cmd.indexCount / 3u, MAX_CLUSTER_PRIMS);
        if (triCount > 0u && cmd.instanceCount > 0u)
        {
            gs_hashKeys[gtid] = 0xFFFFFFFFu;
            gs_hashKeys[gtid + 128u] = 0xFFFFFFFFu;
            gs_hashVals[gtid] = 0xFFFFFFFFu;
            gs_hashVals[gtid + 128u] = 0xFFFFFFFFu;
            if (gtid == 0u)
            {
                gs_vertCount = 0u;
                gs_triCount = 0u;
            }
            GroupMemoryBarrierWithGroupSync();

            uint3 triGlobal = uint3(0u, 0u, 0u);
            bool triActive = gtid < triCount;
            if (triActive)
            {
                uint3 rawIdx = GeometryBuffer.Load3((cmd.firstIndex + gtid * 3u) * 4u);
                triGlobal = uint3(
                    uint(int(rawIdx.x) + cmd.vertexOffset),
                    uint(int(rawIdx.y) + cmd.vertexOffset),
                    uint(int(rawIdx.z) + cmd.vertexOffset));

                if (triGlobal.x == triGlobal.y || triGlobal.y == triGlobal.z || triGlobal.x == triGlobal.z)
                {
                    triActive = false;
                }
                else
                {
                    InsertVertexKey(triGlobal.x);
                    InsertVertexKey(triGlobal.y);
                    InsertVertexKey(triGlobal.z);
                }
            }
            GroupMemoryBarrierWithGroupSync();

            uint slotA = gtid;
            uint slotB = gtid + 128u;
            if (gs_hashKeys[slotA] != 0xFFFFFFFFu)
            {
                uint vIdx;
                InterlockedAdd(gs_vertCount, 1u, vIdx);
                if (vIdx < MAX_CLUSTER_VERTS)
                {
                    gs_hashVals[slotA] = vIdx;
                    gs_uniqueVerts[vIdx] = gs_hashKeys[slotA];
                }
            }
            if (gs_hashKeys[slotB] != 0xFFFFFFFFu)
            {
                uint vIdx;
                InterlockedAdd(gs_vertCount, 1u, vIdx);
                if (vIdx < MAX_CLUSTER_VERTS)
                {
                    gs_hashVals[slotB] = vIdx;
                    gs_uniqueVerts[vIdx] = gs_hashKeys[slotB];
                }
            }
            GroupMemoryBarrierWithGroupSync();

            uint vertCount = min(gs_vertCount, MAX_CLUSTER_VERTS);
            if (vertCount > 0u)
            {
                instanceIdx = cmd.firstInstance;
                Mesh_Constants mc = constants[instanceIdx];
                alphaFactor = mc.baseColorAlpha;
                float4x4 world = LoadMatrix(mc.meshDataOffset);
                float4x4 vp = LoadMatrix(0u);
                float4x4 finalMat = mul(world, vp);
                uint verticesOffset = asuint(pc.cutawayParams.w);
                float dispScale = PeLoadDisplacementScale(mc, MaterialTable, MaterialBytes);
                bool useLuminance = false;
                uint heightTexIdx = (abs(dispScale) > 1e-6f)
                                        ? PeSelectHeightTextureIndex(mc, useLuminance)
                                        : 0xFFFFFFFFu;

                if (gtid < vertCount)
                {
                    globalVertId = gs_uniqueVerts[gtid];
                    precise float4 clipPos = float4(0.0f, 0.0f, 0.0f, 0.0f);

                    if ((mc.editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u)
                    {
                        vertUv = asfloat(GeometryBuffer.Load2(positionsOffset + globalVertId * 52u + 12u));
                        PeDeformedVertex dv;
                        if (PeLoadDeformedVertex(pe_deformed, instanceIdx, globalVertId, dv))
                        {
                            if (heightTexIdx != 0xFFFFFFFFu)
                            {
                                float4 hSample = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(
                                    material_sampler, vertUv, 0.0f);
                                dv.position += PeSafeNormalize(dv.normal) *
                                               PeComputeHeightOffset(hSample, useLuminance, dispScale);
                                clipPos = mul(float4(dv.position, 1.0f), vp);
                            }
                            else
                            {
                                clipPos = dv.clip;
                            }
                        }
                    }
                    else
                    {
                        float3 localPos;
                        float3 localNormal = float3(0.0f, 0.0f, 0.0f);
                        if ((mc.editorFlags & PE_EDITOR_FLAG_CLUSTER_PACKED_VERTICES) != 0u)
                        {
                            float3 meshAabbMin = float3(mc.aabbMinX, mc.aabbMinY, mc.aabbMinZ);
                            float3 meshAabbMax = float3(mc.aabbMaxX, mc.aabbMaxY, mc.aabbMaxZ);
                            uint cv = uint(int(globalVertId) + mc.clusterVertexDelta);
                            float dummySign = 1.0f;
                            localPos = PeUnpackClusterPosition(ClusterPositions.Load2(cv * 8u), meshAabbMin, meshAabbMax, dummySign);
                            uint4 attr0 = ClusterAttributes.Load4(cv * 20u);
                            vertUv = float2(asfloat(attr0.z), asfloat(attr0.w));
                            if (heightTexIdx != 0xFFFFFFFFu)
                                localNormal = PeDecodeOctSnorm16(attr0.x);
                        }
                        else if (heightTexIdx != 0xFFFFFFFFu)
                        {
                            uint vo = verticesOffset + globalVertId * 96u;
                            localPos = asfloat(GeometryBuffer.Load3(vo + 0u));
                            vertUv = asfloat(GeometryBuffer.Load2(vo + 12u));
                            localNormal = asfloat(GeometryBuffer.Load3(vo + 20u));
                        }
                        else
                        {
                            localPos = asfloat(GeometryBuffer.Load3(positionsOffset + globalVertId * 52u));
                            vertUv = asfloat(GeometryBuffer.Load2(positionsOffset + globalVertId * 52u + 12u));
                        }

                        if (heightTexIdx != 0xFFFFFFFFu)
                        {
                            float4 hSample = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(
                                material_sampler, vertUv, 0.0f);
                            localPos += PeSafeNormalize(localNormal) *
                                        PeComputeHeightOffset(hSample, useLuminance, dispScale);
                        }

                        clipPos = mul(float4(localPos, 1.0f), finalMat);
                    }

                    vertClipPos = clipPos;
                    gs_clipPos[gtid] = clipPos;
                }
                GroupMemoryBarrierWithGroupSync();

                if (triActive)
                {
                    uint i0 = LookupVertex(triGlobal.x);
                    uint i1 = LookupVertex(triGlobal.y);
                    uint i2 = LookupVertex(triGlobal.z);

                    bool keep = (i0 < vertCount && i1 < vertCount && i2 < vertCount);
                    if (keep)
                    {
                        float4 c0 = gs_clipPos[i0];
                        float4 c1 = gs_clipPos[i1];
                        float4 c2 = gs_clipPos[i2];

                        if (c0.w <= 0.0f && c1.w <= 0.0f && c2.w <= 0.0f)
                            keep = false;

                        if (keep)
                        {
                            bool outLeft = (c0.x < -c0.w) && (c1.x < -c1.w) && (c2.x < -c2.w);
                            bool outRight = (c0.x > c0.w) && (c1.x > c1.w) && (c2.x > c2.w);
                            bool outBottom = (c0.y < -c0.w) && (c1.y < -c1.w) && (c2.y < -c2.w);
                            bool outTop = (c0.y > c0.w) && (c1.y > c1.w) && (c2.y > c2.w);
                            bool outNear = (c0.z < 0.0f) && (c1.z < 0.0f) && (c2.z < 0.0f);
                            bool outFar = (c0.z > c0.w) && (c1.z > c1.w) && (c2.z > c2.w);
                            if (outLeft || outRight || outBottom || outTop || outNear || outFar)
                                keep = false;
                        }

                        if (keep && c0.w > 0.0f && c1.w > 0.0f && c2.w > 0.0f)
                        {
                            float2 ndc0 = c0.xy / c0.w;
                            float2 ndc1 = c1.xy / c1.w;
                            float2 ndc2 = c2.xy / c2.w;

                            bool doubleSided = (counterIdx == 11u);
                            float areaNdc = (ndc1.x - ndc0.x) * (ndc2.y - ndc0.y) - (ndc1.y - ndc0.y) * (ndc2.x - ndc0.x);
                            if (!doubleSided && areaNdc >= 0.0f)
                                keep = false;

                            float2 viewportSize = float2(pc.jointsCount & 0xFFFFu, (pc.jointsCount >> 16u) & 0xFFFFu);
                            if (keep && viewportSize.x > 0.0f && viewportSize.y > 0.0f)
                            {
                                float2 s0 = (ndc0 * 0.5f + 0.5f) * viewportSize;
                                float2 s1 = (ndc1 * 0.5f + 0.5f) * viewportSize;
                                float2 s2 = (ndc2 * 0.5f + 0.5f) * viewportSize;
                                float2 minPx = min(s0, min(s1, s2));
                                float2 maxPx = max(s0, max(s1, s2));
                                if (ceil(minPx.x - 0.5001f) > floor(maxPx.x - 0.4999f) ||
                                    ceil(minPx.y - 0.5001f) > floor(maxPx.y - 0.4999f))
                                    keep = false;
                            }
                        }

                        if (keep)
                        {
                            uint outTriIdx;
                            InterlockedAdd(gs_triCount, 1u, outTriIdx);
                            if (outTriIdx < MAX_CLUSTER_PRIMS)
                                gs_triLocalIndices[outTriIdx] = uint3(i0, i1, i2);
                        }
                    }
                }
                GroupMemoryBarrierWithGroupSync();

                outTriCount = min(gs_triCount, MAX_CLUSTER_PRIMS);
                outVertCount = (outTriCount > 0u) ? vertCount : 0u;
            }
        }
    }

    SetMeshOutputCounts(outVertCount, outTriCount);

    if (gtid < outVertCount)
    {
        VS_OUTPUT_Position_Uv_ID vOut;
        vOut.uv = vertUv;
        vOut.alphaFactor = alphaFactor;
        vOut.id = instanceIdx;
        vOut.nextUv = vertUv;
        vOut.spriteBlend = 0.0f;
        vOut.vertexId = globalVertId;
        vOut.visEligible = 1u;
        vOut.position = ApplyViewportYConvention(vertClipPos);
        verts[gtid] = vOut;
    }

    if (gtid < outTriCount)
        tris[gtid] = gs_triLocalIndices[gtid];
}
