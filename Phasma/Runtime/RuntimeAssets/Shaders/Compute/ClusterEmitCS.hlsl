#include "../Common/Structures.hlsl"
#include "../Common/MaterialFlags.hlsl"
#include "../Common/DeformedGeometry.hlsl"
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
[[vk::binding(8, 0)]] RWByteAddressBuffer IndirectOut0;
#if !defined(SHADOW) || defined(VSM_ALPHA_CUT)
[[vk::binding(9, 0)]] RWByteAddressBuffer IndirectOut1;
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
#ifndef SHADOW
[[vk::binding(15, 0)]] RWStructuredBuffer<uint> ClusterPageRequests;
#endif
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
[[vk::binding(18, 0)]] StructuredBuffer<MaterialGpuData> MaterialTable;
[[vk::binding(19, 0)]] ByteAddressBuffer MaterialBytes;

[[vk::push_constant]] PushConstants_ClusterCull pc;

#ifndef SHADOW
void PeWaveMaxPageRequest(uint pageId, uint priority)
{
    bool pending = (pageId != PE_CLUSTER_PAGE_INVALID) && (priority > 0u);
    while (WaveActiveAnyTrue(pending))
    {
        uint leader = WaveActiveMin(pending ? WaveGetLaneIndex() : 0xFFFFFFFFu);
        uint leaderPage = WaveReadLaneAt(pageId, leader);
        bool match = pending && (pageId == leaderPage);
        uint maxPriority = WaveActiveMax(match ? priority : 0u);

        if (WaveGetLaneIndex() == leader && maxPriority > 0u)
        {
            uint dummyReq;
            InterlockedMax(ClusterPageRequests[leaderPage], maxPriority, dummyReq);
        }

        pending = pending && !match;
    }
}
#endif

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
#ifdef PHASE2_PREV_HIZ
    if (instanceWasVisible && (prevOccPyrWidth == 0u || prevOccPyrHeight == 0u || prevOccMipCount == 0u))
        return;
#endif
    uint nodeIdx = queueItem.y;
    ClusterBvhNode node = ClusterBvhNodes[nodeIdx];

    uint clusterOffset = node.childOffset;
    uint clusterCount = node.childCount & ~PE_CLUSTER_BVH_LEAF_BIT;
    if (clusterCount == 0u)
        return;

    DrawIndexedIndirectCommand baseCmd = IndirectCommandsIn[instanceIdx];
    baseCmd.firstInstance = instanceIdx;

    Mesh_Constants constants = MeshConstants[instanceIdx];
    bool streamedVerts = (constants.editorFlags & PE_EDITOR_FLAG_CLUSTER_STREAMED_VERTICES) != 0u;
    int emitVertexOffset = streamedVerts ? 0 : baseCmd.vertexOffset;
    float4x4 world = PeLoadMatrix(NodeData, constants.meshDataOffset);
    float scale = PeMatrixMaxScale(world);
    float3 camPos = float3(pc.cameraPositionX, pc.cameraPositionY, pc.cameraPositionZ);
    bool isDeformed = (constants.editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u;
    float wpoPad = ((constants.editorFlags & PE_EDITOR_FLAG_WPO) != 0u) ? abs(constants.wpoAmplitude) : 0.0f;
    float dispPad = abs(PeLoadDisplacementScale(constants, MaterialTable, MaterialBytes)) * scale + wpoPad;

#ifdef SHADOW
#ifdef VSM_ALPHA_CUT
    bool isAlphaCutShadow = constants.renderType == 2u ||
                            constants.alphaCut > 0.0f ||
                            constants.baseColorAlpha <= 0.0f ||
                            (constants.editorFlags & PE_EDITOR_FLAG_BASE_COLOR_HAS_ZERO_ALPHA) != 0u;
    uint counterIdx = isAlphaCutShadow ? 3u : 0u;
#else
    bool isAlphaCutShadow = false;
    uint counterIdx = 0u;
#endif
#else
    bool doubleSided = (constants.editorFlags & 2u) != 0u;
    uint counterIdx = (clusterVisBufferEnabled != 0u) ? (doubleSided ? 11u : 10u) : (doubleSided ? 5u : 0u);

    // Keep zero-alpha-factor, cutaway, and OpenPBR generated-mask meshes on HW raster;
    // standard AlphaCut / zero-alpha-texture clusters are alpha-tested in ClusterSwRasterCS.
    bool keepHwAlpha = constants.baseColorAlpha <= 0.0f || PeUsesGeneratedMask(constants);
    // Bind-pose bounds cannot certify the SW eye-plane and pixel guards after skinning.
    bool swRoutingEnabled = clusterVisBufferEnabled != 0u &&
                            !isDeformed &&
                            clusterSwQueueCapacity > 0u &&
                            clusterViewportWidth > 0u &&
                            clusterViewportHeight > 0u &&
                            (constants.editorFlags & 512u) == 0u &&
                            !keepHwAlpha;
    float4x4 viewProj = swRoutingEnabled ? PeLoadMatrix(NodeData, 0u) : (float4x4)0;
#endif

    for (uint baseI = 0u; baseI < clusterCount; baseI += 32u)
    {
        uint i = baseI + thread.x;
        bool emit = false;
        uint resolvedFirstIndex = 0u;
        GeometryCluster cluster = (GeometryCluster)0;
        float3 clusterCenter = float3(0.0, 0.0, 0.0);
        float clusterRadius = 0.0;
        float3 aabbMin = float3(0.0, 0.0, 0.0);
        float3 aabbMax = float3(0.0, 0.0, 0.0);
        uint reqPage0 = PE_CLUSTER_PAGE_INVALID;
        uint reqPrio0 = 0u;
        uint reqPage1 = PE_CLUSTER_PAGE_INVALID;
        uint reqPrio1 = 0u;

        if (i < clusterCount)
        {
            cluster = GeometryClusters[clusterOffset + i];
            float coarserErr = PeClusterProjectedError(cluster.coarserBounds, cluster.coarserError, world, scale,
                                                       camPos, pc.clusterProjectionScale, pc.clusterOrthographic, dispPad);
            if (cluster.indexCount >= 3u && coarserErr > pc.clusterErrorPixels)
            {
                float finerErr = PeClusterProjectedError(cluster.finerBounds, cluster.finerError, world, scale,
                                                         camPos, pc.clusterProjectionScale, pc.clusterOrthographic, dispPad);
                if (clusterStreamingEnabled != 0u || finerErr <= pc.clusterErrorPixels)
                {
                    clusterCenter = mul(float4(cluster.bounds.xyz, 1.0), world).xyz;
                    clusterRadius = cluster.bounds.w * scale + dispPad;
                    aabbMin = clusterCenter - clusterRadius;
                    aabbMax = clusterCenter + clusterRadius;
                    bool visible = isDeformed || pc.enableFrustumCulling == 0u || PeAABBInFrustum(aabbMin, aabbMax, pc.frustumPlanes);
#ifdef PHASE2_PREV_HIZ
                    if (visible && instanceWasVisible &&
                        (isDeformed || !PeAABBOccluded(aabbMin, aabbMax, PrevHiZPyramid,
                                                       prevOccViewProj, prevOccPyrWidth, prevOccPyrHeight, prevOccMipCount, prevOccBias)))
                    {
                        visible = false;
                    }
#endif
#ifdef HIZ_OCCLUSION
                    if (visible && !isDeformed &&
                        PeAABBOccluded(aabbMin, aabbMax, HiZPyramid,
                                       occViewProj, occPyrWidth, occPyrHeight, occMipCount, occBias))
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
                            uint myPriority = max(1u, (coarserErr > 0.0 && coarserErr < 1e30)
                                                          ? asuint(coarserErr)
                                                          : 0x7F7FFFFFu);
                            uint childPriority = max(1u, (finerErr > 0.0 && finerErr < 1e30)
                                                             ? asuint(finerErr)
                                                             : 0x7F7FFFFFu);

                            if (!myResident)
                            {
                                reqPage0 = myPage;
                                reqPrio0 = myPriority;
                            }
                            else if (finerErr <= pc.clusterErrorPixels)
                            {
                                // Ideal cut is resident: touch LRU and emit!
                                reqPage0 = myPage;
                                reqPrio0 = myPriority;
                                resolvedFirstIndex = clusterPagePoolIndexBase +
                                                     mySlot * PE_CLUSTER_PAGE_INDICES +
                                                     cluster.firstIndex;
                                emit = true;
                            }
                            else if (refinedExists && !refinedResident)
                            {
                                // Finer page not resident yet: request finer page with its own error
                                // (finerErr) so newly streamed pages match the scale of resident pages
                                // and never ping-pong evict each other.
                                reqPage0 = myPage;
                                reqPrio0 = myPriority;
                                reqPage1 = refinedPage;
                                reqPrio1 = childPriority;
                                resolvedFirstIndex = clusterPagePoolIndexBase +
                                                     mySlot * PE_CLUSTER_PAGE_INDICES +
                                                     cluster.firstIndex;
                                emit = true;
                            }
                            else if (refinedExists)
                            {
                                // Refined page is resident, but its tighter children may be frustum or
                                // Hi-Z culled while this coarser parent still passes culling. Keep both
                                // pages touched so refinedPage cannot be evicted and immediately
                                // re-requested by this parent on the next frame.
                                reqPage0 = myPage;
                                reqPrio0 = myPriority;
                                reqPage1 = refinedPage;
                                reqPrio1 = childPriority;
                            }
                        }
                    }
                }
            }
        }

#ifndef SHADOW
        if (clusterStreamingEnabled != 0u)
        {
            PeWaveMaxPageRequest(reqPage0, reqPrio0);
            PeWaveMaxPageRequest(reqPage1, reqPrio1);
        }
#endif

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
            drawCmd.vertexOffset = emitVertexOffset;
            uint4 rawCmd = uint4(drawCmd.indexCount,
                                 drawCmd.instanceCount,
                                 drawCmd.firstIndex,
                                 asuint(drawCmd.vertexOffset));
            uint cmdByteOffset = slot * 20u;
#ifdef VSM_ALPHA_CUT
            if (isAlphaCutShadow)
            {
                IndirectOut1.Store4(cmdByteOffset, rawCmd);
                IndirectOut1.Store(cmdByteOffset + 16u, drawCmd.firstInstance);
            }
            else
            {
                IndirectOut0.Store4(cmdByteOffset, rawCmd);
                IndirectOut0.Store(cmdByteOffset + 16u, drawCmd.firstInstance);
            }
#else
            IndirectOut0.Store4(cmdByteOffset, rawCmd);
            IndirectOut0.Store(cmdByteOffset + 16u, drawCmd.firstInstance);
#endif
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
                float3 ext = aabbMax - aabbMin;
                float4 c000 = mul(float4(aabbMin, 1.0), viewProj);
                float4 dx = viewProj[0] * ext.x;
                float4 dy = viewProj[1] * ext.y;
                float4 dz = viewProj[2] * ext.z;

                float4 c100 = c000 + dx;
                float4 c010 = c000 + dy;
                float4 c110 = c100 + dy;
                float4 c001 = c000 + dz;
                float4 c101 = c100 + dz;
                float4 c011 = c010 + dz;
                float4 c111 = c110 + dz;

                float minW = min(min(min(c000.w, c100.w), min(c010.w, c110.w)),
                                 min(min(c001.w, c101.w), min(c011.w, c111.w)));
                if (minW > 0.001)
                {
                    float2 n000 = c000.xy / c000.w;
                    float2 n100 = c100.xy / c100.w;
                    float2 n010 = c010.xy / c010.w;
                    float2 n110 = c110.xy / c110.w;
                    float2 n001 = c001.xy / c001.w;
                    float2 n101 = c101.xy / c101.w;
                    float2 n011 = c011.xy / c011.w;
                    float2 n111 = c111.xy / c111.w;

                    float2 ndcMin = min(min(min(n000, n100), min(n010, n110)),
                                        min(min(n001, n101), min(n011, n111)));
                    float2 ndcMax = max(max(max(n000, n100), max(n010, n110)),
                                        max(max(n001, n101), max(n011, n111)));

                    float pxW = (ndcMax.x - ndcMin.x) * 0.5 * float(clusterViewportWidth);
                    float pxH = (ndcMax.y - ndcMin.y) * 0.5 * float(clusterViewportHeight);
                    float maxPx = max(pxW, pxH);
                    uint triCount = cluster.indexCount / 3u;

                    float4 clipCenter = mul(float4(clusterCenter, 1.0), viewProj);
                    float sphereDiamPx = maxPx;
                    if (pc.clusterOrthographic != 0u)
                    {
                        sphereDiamPx = 2.0 * clusterRadius * pc.clusterProjectionScale;
                    }
                    else if (clipCenter.w > clusterRadius)
                    {
                        sphereDiamPx = (2.0 * clusterRadius * pc.clusterProjectionScale) /
                                       max(clipCenter.w - clusterRadius, 0.01);
                    }

                    float avgTriSpan = sphereDiamPx * rsqrt(max(float(triCount), 1.0));
                    bool fitsSwGuard = (pxW + 1.5) * (pxH + 1.5) <= PE_CLUSTER_SW_MAX_BBOX_AREA;
                    routeSw = (maxPx <= PE_CLUSTER_SW_TINY_PIXELS) ||
                              (fitsSwGuard &&
                               maxPx <= PE_CLUSTER_SW_MAX_PIXELS &&
                               avgTriSpan <= PE_CLUSTER_SW_MAX_AVG_TRI_PIXELS);

                    // Orthographic far-plane samples can equal the clear depth. Only HW accepts equality.
                    if (pc.clusterOrthographic != 0u)
                    {
                        float minZ = c000.z + min(dx.z, 0.0) + min(dy.z, 0.0) + min(dz.z, 0.0);
                        routeSw = routeSw && minZ > 0.0;
                    }
                }
            }

            if (routeSw)
            {
                emitSw = true;
                swDraw.instanceIdx = instanceIdx;
                swDraw.firstIndex = resolvedFirstIndex;
                swDraw.indexCount = cluster.indexCount;
                swDraw.vertexOffset = emitVertexOffset;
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

            uint clampedBase = min(baseSlot, clusterDrawCapacity);
            uint endSlot = clampedBase + min(waveCount, clusterDrawCapacity - clampedBase);
            if (endSlot > 0u)
            {
                uint gx = min(endSlot, 65535u);
                uint gy = (endSlot + 65534u) / 65535u;
                uint argBase = doubleSided ? 15u : 12u;
                uint dummyMax;
                InterlockedMax(Counters[argBase + 0u], gx, dummyMax);
                InterlockedMax(Counters[argBase + 1u], gy, dummyMax);
                InterlockedMax(Counters[argBase + 2u], 1u, dummyMax);
            }
        }

        baseSlot = WaveReadLaneFirst(baseSlot);
        if (emitHw && baseSlot < clusterDrawCapacity && laneSlot < clusterDrawCapacity - baseSlot)
        {
            uint slot = baseSlot + laneSlot;
            DrawIndexedIndirectCommand drawCmd = baseCmd;
            drawCmd.firstIndex = resolvedFirstIndex;
            drawCmd.indexCount = cluster.indexCount;
            drawCmd.vertexOffset = emitVertexOffset;
            uint4 rawCmd = uint4(drawCmd.indexCount,
                                 drawCmd.instanceCount,
                                 drawCmd.firstIndex,
                                 asuint(drawCmd.vertexOffset));
            uint cmdByteOffset = slot * 20u;
            uint idByteOffset = clusterDrawCapacity * 20u + slot * 4u;
            uint clusterId = clusterOffset + i;

            if (doubleSided)
            {
                IndirectOut1.Store4(cmdByteOffset, rawCmd);
                IndirectOut1.Store(cmdByteOffset + 16u, drawCmd.firstInstance);
                IndirectOut1.Store(idByteOffset, clusterId);
            }
            else
            {
                IndirectOut0.Store4(cmdByteOffset, rawCmd);
                IndirectOut0.Store(cmdByteOffset + 16u, drawCmd.firstInstance);
                IndirectOut0.Store(idByteOffset, clusterId);
            }
        }
#endif
    }
}
