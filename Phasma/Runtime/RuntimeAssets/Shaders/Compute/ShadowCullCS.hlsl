#include "../Common/Structures.hlsl"
#include "../Shadows/ShadowCoverage.hlsl"
#include "../Common/DeformedGeometry.hlsl"
#include "ClusterCommon.hlsl"

[[vk::binding(0, 0)]] StructuredBuffer<DrawIndexedIndirectCommand> IndirectCommandsIn;
[[vk::binding(1, 0)]] StructuredBuffer<Mesh_Constants> MeshConstants;
#ifndef PE_WEB_PROFILE // the web profile writes each caster's draw at its slot in binding 3 (WebGPU RHI spec decision 9)
[[vk::binding(2, 0)]] RWStructuredBuffer<uint> Counters; // [regular, voxels, instance batches, generated masks, tints]
#endif
[[vk::binding(3, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectRegularOut;
#ifndef PE_WEB_PROFILE
[[vk::binding(4, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectVoxelsOut;
[[vk::binding(5, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectMaskOut;
[[vk::binding(6, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectTintOut; // Transmission: ShadowPass tint maps
#endif
[[vk::binding(12, 0)]] ByteAddressBuffer NodeData;

// Same LOD params buffer the main CullingCS consumes (Scene::UpdateLodUniforms, binding 16). Lets the
// shadow cull pick each caster's LOD by camera distance instead of always emitting LOD0.
[[vk::binding(16, 0)]] cbuffer LodUBO
{
    uint lodEnabled;
    uint drawCapacity;
    float lodBias;
    uint skinnedInstancing;
    float4 lodDistances;
    uint clustersEnabled;
    float clusterErrorPixels;
    float clusterProjectionScale;
    uint clusterOrthographic;
    uint clusterNodeQueueCapacity;
    uint clusterLeafQueueCapacity;
    uint clusterDrawCapacity;
    uint clusterSwQueueCapacity;
    uint clusterViewportWidth;
    uint clusterViewportHeight;
    uint clusterVisBufferEnabled;
    uint clusterStreamingEnabled;  // byte 76: 1 when disk-to-VRAM cluster page streaming is active
    uint clusterPageCount;         // byte 80: number of virtual pages (start offset of nodeFinerResident bits in ClusterPageTable)
    uint clusterPagePoolIndexBase; // byte 84: uint32 index offset of physical page pool inside GeometryBuffer (m_indexStore.size())
    uint clusterPad1;              // byte 88
    uint clusterPad2;              // byte 92
};

struct PushConstants
{
    uint maxDrawCount;
    uint arenaSlotBase;
    uint generatedMasks; // the shadow pipeline skips generated-mask casters: list them for the mask replays
    float shadowClusterProjScale;
    float4 frustumPlanes[6];
    float3 cameraPos;    // for distance-based LOD selection (matches CullingCS)
    float shadowLodBias; // extra coarsening on top of lodBias; <=0 disables LOD (full-res casters)
};
[[vk::push_constant]] PushConstants pc;

#ifndef PE_WEB_PROFILE // instance batching and cluster culling are off on the web (spec decision 6)
[[vk::binding(20, 0)]] StructuredBuffer<ClusterBvhNode> ClusterBvhNodes;
[[vk::binding(21, 0)]] RWByteAddressBuffer ClusterWorkQueue;

#include "InstanceBatch.hlsl"
#endif

void TransformAABB(float3 localMin, float3 localMax, float4x4 worldMatrix,
                   out float3 worldMin, out float3 worldMax)
{
    float3 translation = float3(worldMatrix[3][0], worldMatrix[3][1], worldMatrix[3][2]);
    worldMin = translation;
    worldMax = translation;

    for (int i = 0; i < 3; i++)
    {
        float3 col = float3(worldMatrix[i][0], worldMatrix[i][1], worldMatrix[i][2]);
        float3 a = col * localMin[i];
        float3 b = col * localMax[i];
        worldMin += min(a, b);
        worldMax += max(a, b);
    }
}

#ifndef PE_WEB_PROFILE
uint WaveAppend(uint counterIndex, bool emit)
{
    uint laneSlot = WavePrefixCountBits(emit);
    uint waveCount = WaveActiveCountBits(emit);
    uint base = 0;
    if (waveCount > 0 && WaveIsFirstLane())
        InterlockedAdd(Counters[counterIndex], waveCount, base);
    base = WaveReadLaneFirst(base);
    return base + laneSlot;
}
#endif

#ifdef PE_WEB_PROFILE
// Web profile (WebGPU RHI spec decision 9): every caster's draw goes to its own slot for this cascade, a culled one with
// zero instances, so there are no counters, buckets, wave ops or zero fills. Scene::DrawWebShadowCasters picks the
// slots of each list (regular casters, Transmission tint casters) on the CPU; the cascades cull and draw in turn.
[numthreads(64, 1, 1)] void mainCS(uint3 DTid : SV_DispatchThreadID)
{
    uint idx = DTid.x;
    if (idx >= pc.maxDrawCount)
        return;

    DrawIndexedIndirectCommand cmd = IndirectCommandsIn[idx];
    Mesh_Constants constants = MeshConstants[idx];
    uint2 nodeVisibility = NodeData.Load2(constants.meshDataOffset + 128u);
    bool visible = cmd.indexCount != 0u && cmd.instanceCount != 0u && nodeVisibility.x != 0u;

    float3 localMin = float3(constants.aabbMinX, constants.aabbMinY, constants.aabbMinZ);
    float3 localMax = float3(constants.aabbMaxX, constants.aabbMaxY, constants.aabbMaxZ);
    float3 aabbMin, aabbMax;
    TransformAABB(localMin, localMax, PeLoadMatrix(NodeData, constants.meshDataOffset), aabbMin, aabbMax);
    if (nodeVisibility.y != 0u)
    {
        aabbMin = asfloat(NodeData.Load3(nodeVisibility.y));
        aabbMax = asfloat(NodeData.Load3(nodeVisibility.y + 16u));
    }

    if ((constants.editorFlags & PE_EDITOR_FLAG_WPO) != 0u)
    {
        float wpoPad = abs(constants.wpoAmplitude);
        aabbMin -= wpoPad;
        aabbMax += wpoPad;
    }

    visible = visible && PeAABBInFrustum(aabbMin, aabbMax, pc.frustumPlanes);
    if (lodEnabled != 0u && constants.lodMeshEnabled != 0u && constants.lodCount > 1u && pc.shadowLodBias > 0.0)
    {
        float lodDist = distance(pc.cameraPos, clamp(pc.cameraPos, aabbMin, aabbMax)) * lodBias * constants.lodMeshBias *
                        pc.shadowLodBias;
        uint lod = 0u;
        if (lodDist > lodDistances.x)
            lod = 1u;
        if (lodDist > lodDistances.y)
            lod = 2u;
        if (lodDist > lodDistances.z)
            lod = 3u;
        lod = min(lod + constants.lodShift, constants.lodCount - 1u);
        cmd.firstIndex = constants.lodIndexOffset[lod];
        cmd.indexCount = constants.lodIndexCount[lod];
    }

    cmd.instanceCount = visible ? cmd.instanceCount : 0u;
    cmd.firstInstance = idx;
    IndirectRegularOut[idx] = cmd;
}
#else
[numthreads(64, 1, 1)] void mainCS(uint3 DTid : SV_DispatchThreadID)
{
    uint idx = DTid.x;
    if (idx >= pc.maxDrawCount)
        return;

    DrawIndexedIndirectCommand cmd = IndirectCommandsIn[idx];
    if (cmd.indexCount == 0 || cmd.instanceCount == 0)
        return;

    Mesh_Constants constants = MeshConstants[idx];
    uint2 nodeVisibility = NodeData.Load2(constants.meshDataOffset + 128u);
    if (nodeVisibility.x == 0u || (constants.editorFlags & 256u) != 0u)
        return;

    float3 localMin = float3(constants.aabbMinX, constants.aabbMinY, constants.aabbMinZ);
    float3 localMax = float3(constants.aabbMaxX, constants.aabbMaxY, constants.aabbMaxZ);

    float4x4 worldMatrix = PeLoadMatrix(NodeData, constants.meshDataOffset);
    float3 aabbMin, aabbMax;
    TransformAABB(localMin, localMax, worldMatrix, aabbMin, aabbMax);
    uint skinBoundsOffset = nodeVisibility.y;
    if (skinBoundsOffset != 0u)
    {
        aabbMin = asfloat(NodeData.Load3(skinBoundsOffset));
        aabbMax = asfloat(NodeData.Load3(skinBoundsOffset + 16u));
    }

    if ((constants.editorFlags & PE_EDITOR_FLAG_WPO) != 0u)
    {
        float wpoPad = abs(constants.wpoAmplitude);
        aabbMin -= wpoPad;
        aabbMax += wpoPad;
    }

    if (!PeAABBInFrustum(aabbMin, aabbMax, pc.frustumPlanes))
        return;

    const bool isVoxel = idx >= pc.arenaSlotBase;
    const bool isMask = !isVoxel && (pc.generatedMasks & 1u) != 0u && PeUsesGeneratedMask(constants);
    const bool isTint = !isVoxel && PeCastsTint(constants);
#ifdef VSM_ALPHA_CUT
    const bool isAlphaCut = !isVoxel && !isTint &&
                            (constants.renderType == 2u ||
                             constants.alphaCut > 0.0f ||
                             constants.baseColorAlpha <= 0.0f ||
                             (constants.editorFlags & PE_EDITOR_FLAG_BASE_COLOR_HAS_ZERO_ALPHA) != 0u);
#else
    const bool isAlphaCut = false;
#endif
    const bool isClustered = !isVoxel && !isMask && !isTint &&
                             (constants.renderType == 1u || constants.renderType == 2u) &&
                             (constants.editorFlags & 272u) == 0u && clustersEnabled != 0u &&
                             (pc.generatedMasks & 4u) != 0u &&
                             pc.shadowClusterProjScale > 0.0 && constants.clusterBvhRootCount != 0u;

    // Discrete LOD: override this draw's index range by distance so shadow casters shed vertices
    // instead of transforming full-res geometry. Cached VSM sets bit 1 to derive a camera-independent
    // clipmap-level distance from shadowClusterProjScale so cached pages stay silhouette-consistent.
    if (!isClustered && lodEnabled != 0u && constants.lodMeshEnabled != 0u &&
        constants.lodCount > 1u && pc.shadowLodBias > 0.0)
    {
        float lodDist = 0.0;
        if ((pc.generatedMasks & 2u) != 0u)
        {
            lodDist = (pc.shadowClusterProjScale > 0.0)
                          ? ((8192.0 * 0.45) / pc.shadowClusterProjScale) * lodBias * constants.lodMeshBias
                          : 0.0;
        }
        else
        {
            lodDist = distance(pc.cameraPos, clamp(pc.cameraPos, aabbMin, aabbMax)) * lodBias *
                      constants.lodMeshBias * pc.shadowLodBias;
        }
        uint lod = 0u;
        if (lodDist > lodDistances.x) lod = 1u;
        if (lodDist > lodDistances.y) lod = 2u;
        if (lodDist > lodDistances.z) lod = 3u;
        lod = min(lod + constants.lodShift, constants.lodCount - 1u);
        cmd.firstIndex = constants.lodIndexOffset[lod];
        cmd.indexCount = constants.lodIndexCount[lod];
    }

    const uint bucket = isTint ? 2u : ((isMask || isAlphaCut) ? 1u : 0u);
    const bool eligible = !isClustered && skinnedInstancing != 0u && skinBoundsOffset != 0u && !isVoxel;
    const bool batchLeader = BatchInstances(cmd, idx, bucket, eligible, drawCapacity * 4u, 2u);
    const bool emitRegular = !isVoxel && !isMask && !isTint && !isAlphaCut && !isClustered && batchLeader;
    const bool emitMask = (isMask || (isAlphaCut && !isClustered)) && batchLeader;
    const bool emitTint = isTint && batchLeader;
    const bool emitVoxel = isVoxel;

    uint slot;
    slot = WaveAppend(0, emitRegular);
    if (emitRegular)
        IndirectRegularOut[slot] = cmd;

    slot = WaveAppend(1, emitVoxel);
    if (emitVoxel)
        IndirectVoxelsOut[slot] = cmd;

    slot = WaveAppend(3, emitMask);
    if (emitMask)
        IndirectMaskOut[slot] = cmd;

    slot = WaveAppend(4, emitTint);
    if (emitTint)
        IndirectTintOut[slot] = cmd;

    uint rootCount = isClustered ? constants.clusterBvhRootCount : 0u;
    uint maxRoots = WaveActiveMax(rootCount);
    if (maxRoots == 0u)
        return;

    float scale = isClustered ? PeMatrixMaxScale(worldMatrix) : 1.0;
    uint leafBase = PE_CLUSTER_PAYLOAD_OFFSET + clusterNodeQueueCapacity * 16u;

    for (uint r = 0u; r < maxRoots; ++r)
    {
        bool emitInternal = false;
        bool emitLeaf = false;
        uint nodeIdx = 0u;

        if (r < rootCount)
        {
            nodeIdx = constants.clusterBvhRootOffset + r;
            ClusterBvhNode node = ClusterBvhNodes[nodeIdx];
            float wpoPad = ((constants.editorFlags & PE_EDITOR_FLAG_WPO) != 0u) ? abs(constants.wpoAmplitude) : 0.0f;
            bool isDeformed = (constants.editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u;
            uint frustumEnable = isDeformed ? 0u : 1u;
            float3 nodeMin;
            float3 nodeMax;
            if (PeClusterNodePassesLodAndFrustumPadded(node, worldMatrix, scale, pc.cameraPos,
                                                       pc.shadowClusterProjScale, 1u,
                                                       clusterErrorPixels, frustumEnable, pc.frustumPlanes,
                                                       clusterStreamingEnabled == 0u,
                                                       wpoPad,
                                                       nodeMin, nodeMax))
            {
                bool isLeaf = (node.childCount & PE_CLUSTER_BVH_LEAF_BIT) != 0u;
                emitLeaf = isLeaf;
                emitInternal = !isLeaf;
            }
        }

        uint2 item = uint2(idx, nodeIdx);
        PeWaveAppendClusterQueue(ClusterWorkQueue, PE_CLUSTER_QUEUE_A_CTRL, PE_CLUSTER_PAYLOAD_OFFSET,
                                 clusterNodeQueueCapacity, 64u, 1u, emitInternal, item);
        PeWaveAppendClusterQueue(ClusterWorkQueue, PE_CLUSTER_LEAF_CTRL, leafBase,
                                 clusterLeafQueueCapacity, 1u, 2u, emitLeaf, item);
    }
}
#endif
