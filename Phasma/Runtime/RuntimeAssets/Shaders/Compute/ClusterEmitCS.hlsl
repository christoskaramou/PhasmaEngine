#include "../Common/Structures.hlsl"
#include "../Common/MaterialFlags.hlsl"
#include "ClusterCommon.hlsl"

[[vk::binding(0, 0)]] StructuredBuffer<DrawIndexedIndirectCommand> IndirectCommandsIn;
[[vk::binding(1, 0)]] StructuredBuffer<Mesh_Constants> MeshConstants;
[[vk::binding(2, 0)]] ByteAddressBuffer NodeData;
[[vk::binding(3, 0)]] StructuredBuffer<ClusterBvhNode> ClusterBvhNodes;
[[vk::binding(4, 0)]] StructuredBuffer<GeometryCluster> GeometryClusters;
[[vk::binding(5, 0)]] RWByteAddressBuffer ClusterWorkQueue;

[[vk::binding(6, 0)]] cbuffer LodUBO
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

[[vk::binding(7, 0)]] RWStructuredBuffer<uint> Counters;
[[vk::binding(8, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectOut0;
#ifndef SHADOW
[[vk::binding(9, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectOut1;
#endif
#ifdef HIZ_OCCLUSION
[[vk::binding(10, 0)]] Texture2D<float> HiZPyramid;

[[vk::binding(11, 0)]] cbuffer OcclusionUBO
{
    float4x4 occViewProj;
    uint occPyrWidth;
    uint occPyrHeight;
    uint occMipCount;
    float occBias;
};
#endif
#ifndef SHADOW
[[vk::binding(12, 0)]] RWByteAddressBuffer ClusterSwQueue;
#endif
[[vk::binding(13, 0)]] StructuredBuffer<uint> ClusterPageTable;
[[vk::binding(14, 0)]] StructuredBuffer<uint2> ClusterPageRefs;
[[vk::binding(15, 0)]] RWStructuredBuffer<uint> ClusterPageRequests;
#ifdef PHASE2_PREV_HIZ
[[vk::binding(16, 0)]] Texture2D<float> PrevHiZPyramid;

[[vk::binding(17, 0)]] cbuffer PrevOcclusionUBO
{
    float4x4 prevOccViewProj;
    uint prevOccPyrWidth;
    uint prevOccPyrHeight;
    uint prevOccMipCount;
    float prevOccBias;
};
#endif

[[vk::push_constant]] PushConstants_ClusterCull pc;

[numthreads(32, 1, 1)]
void mainCS(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    uint leafIdx = group.x + group.y * 65535u;
    uint leafBase = PE_CLUSTER_PAYLOAD_OFFSET + clusterNodeQueueCapacity * 16u;
    uint leafCount = min(ClusterWorkQueue.Load(PE_CLUSTER_LEAF_CTRL), clusterLeafQueueCapacity);
    if (leafIdx >= leafCount)
        return;

    uint2 queueItem = ClusterWorkQueue.Load2(leafBase + leafIdx * 8u);
    uint rawInstanceIdx = queueItem.x;
    uint instanceIdx = rawInstanceIdx & 0x7FFFFFFFu;
    bool instanceWasVisible = (rawInstanceIdx & 0x80000000u) != 0u;
    uint nodeIdx = queueItem.y;
    ClusterBvhNode node = ClusterBvhNodes[nodeIdx];

    uint clusterOffset = node.childOffset;
    uint clusterCount = node.childCount & ~PE_CLUSTER_BVH_LEAF_BIT;
    if (clusterCount == 0u)
        return;

    DrawIndexedIndirectCommand baseCmd = IndirectCommandsIn[instanceIdx];
    baseCmd.firstInstance = instanceIdx;

    Mesh_Constants constants = MeshConstants[instanceIdx];
    float4x4 world = PeLoadMatrix(NodeData, constants.meshDataOffset);
    float scale = PeMatrixMaxScale(world);
    float3 camPos = float3(pc.cameraPositionX, pc.cameraPositionY, pc.cameraPositionZ);

#ifdef SHADOW
    uint counterIdx = 0u;
#else
    bool doubleSided = (constants.editorFlags & 2u) != 0u;
    uint counterIdx = (clusterVisBufferEnabled != 0u) ? (doubleSided ? 11u : 10u) : (doubleSided ? 5u : 0u);

    // Mesh_Constants.editorFlags bit 10 (PE_EDITOR_FLAG_BASE_COLOR_HAS_ZERO_ALPHA) is set on CPU when
    // a mesh's base-color texture actually contains zero-alpha pixels, allowing fully opaque textured
    // meshes to use the SW micro-triangle rasterizer.
    bool canSwAlphaDiscard = (constants.editorFlags & PE_EDITOR_FLAG_BASE_COLOR_HAS_ZERO_ALPHA) != 0u ||
                             constants.baseColorAlpha <= 0.0f ||
                             constants.alphaCut > 0.0f;
    bool swRoutingEnabled = clusterVisBufferEnabled != 0u &&
                            clusterSwQueueCapacity > 0u &&
                            clusterViewportWidth > 0u &&
                            clusterViewportHeight > 0u &&
                            (constants.editorFlags & 512u) == 0u &&
                            !canSwAlphaDiscard;
    float4x4 viewProj = swRoutingEnabled ? PeLoadMatrix(NodeData, 0u) : (float4x4)0;
#endif

    for (uint baseI = 0u; baseI < clusterCount; baseI += 32u)
    {
        uint i = baseI + thread.x;
        bool emit = false;
        uint resolvedFirstIndex = 0u;
        GeometryCluster cluster = (GeometryCluster)0;
        float3 aabbMin = float3(0.0, 0.0, 0.0);
        float3 aabbMax = float3(0.0, 0.0, 0.0);

        if (i < clusterCount)
        {
            cluster = GeometryClusters[clusterOffset + i];
            float coarserErr = PeClusterProjectedError(cluster.coarserBounds, cluster.coarserError, world, scale,
                                                       camPos, pc.clusterProjectionScale, pc.clusterOrthographic);
            float finerErr = PeClusterProjectedError(cluster.finerBounds, cluster.finerError, world, scale,
                                                     camPos, pc.clusterProjectionScale, pc.clusterOrthographic);
            if (cluster.indexCount >= 3u && coarserErr > pc.clusterErrorPixels &&
                (clusterStreamingEnabled != 0u || finerErr <= pc.clusterErrorPixels))
            {
                float3 center = mul(float4(cluster.bounds.xyz, 1.0), world).xyz;
                float radius = cluster.bounds.w * scale;
                aabbMin = center - radius;
                aabbMax = center + radius;
                bool visible = pc.enableFrustumCulling == 0u || PeAABBInFrustum(aabbMin, aabbMax, pc.frustumPlanes);
#ifdef HIZ_OCCLUSION
                if (visible && PeAABBOccluded(aabbMin, aabbMax, HiZPyramid,
                                              occViewProj, occPyrWidth, occPyrHeight, occMipCount, occBias))
                {
                    visible = false;
                }
#endif
#ifdef PHASE2_PREV_HIZ
                if (visible && instanceWasVisible &&
                    !PeAABBOccluded(aabbMin, aabbMax, PrevHiZPyramid,
                                    prevOccViewProj, prevOccPyrWidth, prevOccPyrHeight, prevOccMipCount, prevOccBias))
                {
                    visible = false;
                }
#endif
                if (visible)
                {
                    if (clusterStreamingEnabled == 0u)
                    {
                        resolvedFirstIndex = cluster.firstIndex;
                        emit = true;
                    }
                    else
                    {
                        uint2 pageRef = ClusterPageRefs[clusterOffset + i];
                        uint myPage = pageRef.x;
                        uint refinedPage = pageRef.y;
                        uint mySlot = (myPage != PE_CLUSTER_PAGE_INVALID)
                                          ? ClusterPageTable[myPage]
                                          : PE_CLUSTER_PAGE_INVALID;
                        bool myResident = (mySlot != PE_CLUSTER_PAGE_INVALID);
                        bool refinedExists = (refinedPage != PE_CLUSTER_PAGE_INVALID);
                        uint refinedSlot = refinedExists
                                               ? ClusterPageTable[refinedPage]
                                               : PE_CLUSTER_PAGE_INVALID;
                        bool refinedResident = (refinedSlot != PE_CLUSTER_PAGE_INVALID);
                        float priorityErr = max(coarserErr, finerErr);
                        uint reqPriority = max(1u, (priorityErr > 0.0 && priorityErr < 1e30)
                                                       ? asuint(priorityErr)
                                                       : 0x7F7FFFFFu);

                        if (!myResident)
                        {
                            if (myPage != PE_CLUSTER_PAGE_INVALID)
                            {
                                uint dummyReq;
                                InterlockedMax(ClusterPageRequests[myPage], reqPriority, dummyReq);
                            }
                        }
                        else if (finerErr <= pc.clusterErrorPixels)
                        {
                            // Ideal cut is resident: touch LRU and emit!
                            uint dummyTouch;
                            InterlockedMax(ClusterPageRequests[myPage], reqPriority, dummyTouch);
                            resolvedFirstIndex = clusterPagePoolIndexBase +
                                                 mySlot * PE_CLUSTER_PAGE_INDICES +
                                                 cluster.firstIndex;
                            emit = true;
                        }
                        else if (refinedExists && !refinedResident)
                        {
                            // Finer page not resident yet: request finer page, keep myPage hot, and emit as crack-free fallback!
                            uint dummyReq;
                            InterlockedMax(ClusterPageRequests[refinedPage], reqPriority, dummyReq);
                            uint dummyTouch;
                            InterlockedMax(ClusterPageRequests[myPage], reqPriority, dummyTouch);
                            resolvedFirstIndex = clusterPagePoolIndexBase +
                                                 mySlot * PE_CLUSTER_PAGE_INDICES +
                                                 cluster.firstIndex;
                            emit = true;
                        }
                    }
                }
            }
        }

#ifdef SHADOW
        uint laneSlot = WavePrefixCountBits(emit);
        uint waveCount = WaveActiveCountBits(emit);
        uint baseSlot = 0u;

        if (waveCount > 0u && WaveIsFirstLane())
        {
            InterlockedAdd(Counters[counterIdx], waveCount, baseSlot);
            if (baseSlot >= clusterDrawCapacity || waveCount > clusterDrawCapacity - baseSlot)
            {
                uint dummyMin;
                InterlockedMin(Counters[counterIdx], clusterDrawCapacity, dummyMin);
            }
        }

        baseSlot = WaveReadLaneFirst(baseSlot);
        if (emit && baseSlot < clusterDrawCapacity && laneSlot < clusterDrawCapacity - baseSlot)
        {
            uint slot = baseSlot + laneSlot;
            DrawIndexedIndirectCommand drawCmd = baseCmd;
            drawCmd.firstIndex = resolvedFirstIndex;
            drawCmd.indexCount = cluster.indexCount;
            IndirectOut0[slot] = drawCmd;
        }
#else
        bool emitSw = false;
        bool emitHw = false;
        ClusterSwDraw swDraw = (ClusterSwDraw)0;

        if (emit)
        {
            bool routeSw = false;
            if (swRoutingEnabled && cluster.indexCount <= 384u)
            {
                float3 corners[8] = {
                    float3(aabbMin.x, aabbMin.y, aabbMin.z), float3(aabbMax.x, aabbMin.y, aabbMin.z),
                    float3(aabbMin.x, aabbMax.y, aabbMin.z), float3(aabbMax.x, aabbMax.y, aabbMin.z),
                    float3(aabbMin.x, aabbMin.y, aabbMax.z), float3(aabbMax.x, aabbMin.y, aabbMax.z),
                    float3(aabbMin.x, aabbMax.y, aabbMax.z), float3(aabbMax.x, aabbMax.y, aabbMax.z)};

                float2 ndcMin = float2(1e30, 1e30);
                float2 ndcMax = float2(-1e30, -1e30);
                bool allInFront = true;

                [unroll] for (int c = 0; c < 8; ++c)
                {
                    float4 clip = mul(float4(corners[c], 1.0), viewProj);
                    if (clip.w <= 0.001)
                    {
                        allInFront = false;
                        break;
                    }

                    float2 ndc = clip.xy / clip.w;
                    ndcMin = min(ndcMin, ndc);
                    ndcMax = max(ndcMax, ndc);
                }

                if (allInFront)
                {
                    float pxW = (ndcMax.x - ndcMin.x) * 0.5 * float(clusterViewportWidth);
                    float pxH = (ndcMax.y - ndcMin.y) * 0.5 * float(clusterViewportHeight);
                    routeSw = max(pxW, pxH) <= PE_CLUSTER_SW_MAX_PIXELS;
                }
            }

            if (routeSw)
            {
                emitSw = true;
                swDraw.instanceIdx = instanceIdx;
                swDraw.firstIndex = resolvedFirstIndex;
                swDraw.indexCount = cluster.indexCount;
                swDraw.vertexOffset = baseCmd.vertexOffset;
            }
            else
            {
                emitHw = true;
            }
        }

        if (swRoutingEnabled)
        {
            bool appendedSw = PeWaveAppendSwQueue(ClusterSwQueue, clusterSwQueueCapacity, emitSw, swDraw);
            if (emitSw && !appendedSw)
                emitHw = true;
        }

        uint laneSlot = WavePrefixCountBits(emitHw);
        uint waveCount = WaveActiveCountBits(emitHw);
        uint baseSlot = 0u;

        if (waveCount > 0u && WaveIsFirstLane())
        {
            InterlockedAdd(Counters[counterIdx], waveCount, baseSlot);
            if (baseSlot >= clusterDrawCapacity || waveCount > clusterDrawCapacity - baseSlot)
            {
                uint dummyMin;
                InterlockedMin(Counters[counterIdx], clusterDrawCapacity, dummyMin);
            }
        }

        baseSlot = WaveReadLaneFirst(baseSlot);
        if (emitHw && baseSlot < clusterDrawCapacity && laneSlot < clusterDrawCapacity - baseSlot)
        {
            uint slot = baseSlot + laneSlot;
            DrawIndexedIndirectCommand drawCmd = baseCmd;
            drawCmd.firstIndex = resolvedFirstIndex;
            drawCmd.indexCount = cluster.indexCount;
            if (doubleSided)
                IndirectOut1[slot] = drawCmd;
            else
                IndirectOut0[slot] = drawCmd;
        }
#endif
    }
}
