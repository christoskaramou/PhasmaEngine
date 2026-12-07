#include "../Common/Structures.hlsl"
#include "../Common/DeformedGeometry.hlsl"
#include "ClusterCommon.hlsl"

[[vk::binding(0, 0)]] StructuredBuffer<Mesh_Constants> MeshConstants;
[[vk::binding(1, 0)]] ByteAddressBuffer NodeData;
[[vk::binding(2, 0)]] StructuredBuffer<ClusterBvhNode> ClusterBvhNodes;
[[vk::binding(3, 0)]] RWByteAddressBuffer ClusterWorkQueue;

[[vk::binding(4, 0)]] cbuffer LodUBO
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

#ifdef HIZ_OCCLUSION
[[vk::binding(5, 0)]] Texture2D<float> HiZPyramid;

[[vk::binding(6, 0)]] cbuffer OcclusionUBO
{
    float4x4 occViewProj;
    uint occPyrWidth;
    uint occPyrHeight;
    uint occMipCount;
    float occBias;
};
#endif

[[vk::binding(7, 0)]] StructuredBuffer<uint> ClusterPageTable;
[[vk::binding(8, 0)]] StructuredBuffer<MaterialGpuData> MaterialTable;
[[vk::binding(9, 0)]] ByteAddressBuffer MaterialBytes;

[[vk::push_constant]] PushConstants_ClusterCull pc;

// 1024-entry workgroup ring buffer (8 KiB LDS) guarantees >= 2 BVH levels per pass:
// step 0 expands <= 64 roots into <= 512 level-1 nodes (zero spill), and steps 1..8
// expand all <= 512 level-1 nodes before any remaining/spilled nodes touch level 2+.
static const uint PE_LOCAL_QUEUE_CAP = 1024u;
static const uint PE_LOCAL_QUEUE_MASK = PE_LOCAL_QUEUE_CAP - 1u;
static const uint PE_LOCAL_TRAVERSE_STEPS = 64u;

groupshared uint2 s_localQueue[PE_LOCAL_QUEUE_CAP];
groupshared uint s_localHead;
groupshared uint s_localTail;

void EvaluateClusterBvhChild(uint childIdx,
                             float4x4 world,
                             float scale,
                             float3 camPos,
                             bool isDeformed,
                             float dispPad,
                             out bool emitInternal,
                             out bool emitLeaf)
{
    emitInternal = false;
    emitLeaf = false;

    ClusterBvhNode child = ClusterBvhNodes[childIdx];
    bool allowFinerPrune = true;
    if (clusterStreamingEnabled != 0u)
    {
        uint word = ClusterPageTable[clusterPageCount + (childIdx >> 5u)];
        allowFinerPrune = (word & (1u << (childIdx & 31u))) != 0u;
    }

    float3 aabbMin;
    float3 aabbMax;
    bool pass = PeClusterNodePassesLodAndFrustumPadded(child,
                                                       world,
                                                       scale,
                                                       camPos,
                                                       pc.clusterProjectionScale,
                                                       pc.clusterOrthographic,
                                                       pc.clusterErrorPixels,
                                                       isDeformed ? 0u : pc.enableFrustumCulling,
                                                       pc.frustumPlanes,
                                                       allowFinerPrune,
                                                       dispPad,
                                                       aabbMin,
                                                       aabbMax);

#ifdef HIZ_OCCLUSION
    if (pass &&
        !isDeformed &&
        PeAABBOccluded(aabbMin, aabbMax, HiZPyramid, occViewProj, occPyrWidth, occPyrHeight, occMipCount, occBias))
    {
        pass = false;
    }
#endif

    if (pass)
    {
        bool isLeaf = (child.childCount & PE_CLUSTER_BVH_LEAF_BIT) != 0u;
        emitLeaf = isLeaf;
        emitInternal = !isLeaf;
    }
}

[numthreads(64, 1, 1)]
void mainCS(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    uint inCtrlOffset = pc.pingPong == 0u ? PE_CLUSTER_QUEUE_A_CTRL : PE_CLUSTER_QUEUE_B_CTRL;
    uint outCtrlOffset = pc.pingPong == 0u ? PE_CLUSTER_QUEUE_B_CTRL : PE_CLUSTER_QUEUE_A_CTRL;
    uint inPayloadBase = pc.pingPong == 0u
                             ? PE_CLUSTER_PAYLOAD_OFFSET
                             : PE_CLUSTER_PAYLOAD_OFFSET + clusterNodeQueueCapacity * 8u;
    uint outPayloadBase = pc.pingPong == 0u
                              ? PE_CLUSTER_PAYLOAD_OFFSET + clusterNodeQueueCapacity * 8u
                              : PE_CLUSTER_PAYLOAD_OFFSET;
    uint leafBase = PE_CLUSTER_PAYLOAD_OFFSET + clusterNodeQueueCapacity * 16u;

    uint inCount = min(ClusterWorkQueue.Load(inCtrlOffset), clusterNodeQueueCapacity);
    uint groupStart = (group.x + group.y * 65535u) * 64u;
    if (groupStart >= inCount)
        return;

    uint groupCount = min(64u, inCount - groupStart);
    if (thread.x < groupCount)
        s_localQueue[thread.x] = ClusterWorkQueue.Load2(inPayloadBase + (groupStart + thread.x) * 8u);

    if (thread.x == 0u)
    {
        s_localHead = 0u;
        s_localTail = groupCount;
    }

    GroupMemoryBarrierWithGroupSync();

    float3 camPos = float3(pc.cameraPositionX, pc.cameraPositionY, pc.cameraPositionZ);

    for (uint step = 0u; step < PE_LOCAL_TRAVERSE_STEPS; ++step)
    {
        uint head = s_localHead;
        uint tail = s_localTail;
        if (head >= tail)
            break;

        uint batch = min(tail - head, 64u);
        uint newHead = head + batch;
        uint localCapLimit = newHead + PE_LOCAL_QUEUE_CAP;
        bool isActive = thread.x < batch;

        uint2 queueItem = uint2(0u, 0u);
        if (isActive)
            queueItem = s_localQueue[(head + thread.x) & PE_LOCAL_QUEUE_MASK];

        if (thread.x == 0u)
            s_localHead = newHead;

        GroupMemoryBarrierWithGroupSync();

        uint rawInstanceIdx = queueItem.x;
        uint instanceIdx = rawInstanceIdx & 0x7FFFFFFFu;
        uint nodeIdx = queueItem.y;
        uint childCount = 0u;
        uint childOffset = 0u;
        float4x4 world = (float4x4)0;
        float scale = 1.0f;
        bool isDeformed = false;
        float dispPad = 0.0f;

        if (isActive)
        {
            ClusterBvhNode node = ClusterBvhNodes[nodeIdx];
            childCount = (node.childCount & PE_CLUSTER_BVH_LEAF_BIT) == 0u ? node.childCount : 0u;
            childOffset = node.childOffset;

            if (childCount > 0u)
            {
                Mesh_Constants constants = MeshConstants[instanceIdx];
                world = PeLoadMatrix(NodeData, constants.meshDataOffset);
                scale = PeMatrixMaxScale(world);
                isDeformed = (constants.editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u;
                float wpoPad = ((constants.editorFlags & PE_EDITOR_FLAG_WPO) != 0u) ? abs(constants.wpoAmplitude) : 0.0f;
                dispPad = abs(PeLoadDisplacementScale(constants, MaterialTable, MaterialBytes)) * scale + wpoPad;
            }
        }

        uint maxChildren = WaveActiveMax(childCount);
        for (uint c = 0u; c < maxChildren; ++c)
        {
            bool emitInternal = false;
            bool emitLeaf = false;
            uint childIdx = 0u;

            if (isActive && c < childCount)
            {
                childIdx = childOffset + c;
                EvaluateClusterBvhChild(childIdx, world, scale, camPos, isDeformed, dispPad, emitInternal, emitLeaf);
            }

            uint2 outItem = uint2(rawInstanceIdx, childIdx);
            uint localLaneSlot = WavePrefixCountBits(emitInternal);
            uint waveInternalCount = WaveActiveCountBits(emitInternal);
            uint localBase = 0u;

            if (waveInternalCount > 0u && WaveIsFirstLane())
                InterlockedAdd(s_localTail, waveInternalCount, localBase);

            localBase = WaveReadLaneFirst(localBase);

            bool pushLocal = emitInternal &&
                             (localBase < localCapLimit) &&
                             (localLaneSlot < localCapLimit - localBase);
            bool spillGlobal = emitInternal && !pushLocal;

            if (pushLocal)
                s_localQueue[(localBase + localLaneSlot) & PE_LOCAL_QUEUE_MASK] = outItem;

            PeWaveAppendClusterQueue(ClusterWorkQueue,
                                     outCtrlOffset,
                                     outPayloadBase,
                                     clusterNodeQueueCapacity,
                                     64u,
                                     1u,
                                     spillGlobal,
                                     outItem);
            PeWaveAppendClusterQueue(ClusterWorkQueue,
                                     PE_CLUSTER_LEAF_CTRL,
                                     leafBase,
                                     clusterLeafQueueCapacity,
                                     1u,
                                     2u,
                                     emitLeaf,
                                     outItem);
        }

        GroupMemoryBarrierWithGroupSync();

        if (thread.x == 0u)
            s_localTail = min(s_localTail, localCapLimit);

        GroupMemoryBarrierWithGroupSync();
    }

    uint remHead = s_localHead;
    uint remTail = s_localTail;
    for (uint baseIdx = remHead; baseIdx < remTail; baseIdx += 64u)
    {
        uint idx = baseIdx + thread.x;
        bool emitSpill = idx < remTail;
        uint2 spillItem = emitSpill ? s_localQueue[idx & PE_LOCAL_QUEUE_MASK] : uint2(0u, 0u);
        PeWaveAppendClusterQueue(ClusterWorkQueue,
                                 outCtrlOffset,
                                 outPayloadBase,
                                 clusterNodeQueueCapacity,
                                 64u,
                                 1u,
                                 emitSpill,
                                 spillItem);
    }
}
