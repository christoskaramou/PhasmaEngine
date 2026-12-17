#include "../Common/Cutaway.hlsl"
#include "../Common/Structures.hlsl"
#include "../Common/DeformedGeometry.hlsl"

#if defined(HIZ_OCCLUSION) || defined(VOXEL_HIZ)
// Hi-Z occlusion test. Used by the OcclusionCullingPass (HIZ_OCCLUSION, regular opaque phase 2) and
// the frustum CullingPass voxel emit (VOXEL_HIZ, tests voxel chunks against last frame's voxel-
// inclusive Hi-Z).
[[vk::binding(13, 0)]] Texture2D<float> HiZPyramid;
[[vk::binding(14, 0)]] cbuffer OcclusionUBO
{
    float4x4 occViewProj;
    uint occPyrWidth;
    uint occPyrHeight;
    uint occMipCount;
    float occBias;
#ifdef VOXEL_HIZ
    uint4 damageRows[8];
    float nearestDamage;
#endif
};
#endif

#include "ClusterCommon.hlsl"

[[vk::binding(0, 0)]] StructuredBuffer<DrawIndexedIndirectCommand> IndirectCommandsIn;
[[vk::binding(1, 0)]] StructuredBuffer<Mesh_Constants> MeshConstants;
#ifndef PE_WEB_PROFILE // the web profile writes each mesh's draw at its slot in binding 3 (WebGPU RHI spec decision 9)
[[vk::binding(2, 0)]] RWStructuredBuffer<uint> Counters; // [opaqueSS, alphaCutSS, alphaBlend, transmission, selected, opaqueDS, alphaCutDS, voxels, terrain]
#endif
[[vk::binding(3, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectOpaqueSS;
#ifndef PE_WEB_PROFILE
[[vk::binding(4, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectAlphaCutSS;
[[vk::binding(5, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectAlphaBlendOut;
[[vk::binding(6, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectTransmissionOut;
[[vk::binding(7, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectSelectedOut;
[[vk::binding(8, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectOpaqueDS;
[[vk::binding(9, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectAlphaCutDS;
[[vk::binding(10, 0)]] RWStructuredBuffer<float> SortKeysAlphaBlend;
[[vk::binding(11, 0)]] RWStructuredBuffer<float> SortKeysTransmission;
#endif
[[vk::binding(12, 0)]] ByteAddressBuffer NodeData;
#if !defined(PHASE1) && !defined(PHASE2) && !defined(PE_WEB_PROFILE)
[[vk::binding(17, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectVoxelsOut;
[[vk::binding(18, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> IndirectTerrainOut;
#endif

struct PushConstants
{
    uint maxDrawCount;
    uint enableFrustumCulling;
    float cameraPositionX;
    float cameraPositionY;
    float cameraPositionZ;
    uint cullFlags; // Bits 0-3: voxel Hi-Z, cluster BVH, instance BVH, merged blend/transmission.
    float4 frustumPlanes[6];
};
[[vk::push_constant]] PushConstants pc;

// LOD params (Scene::UpdateLodUniforms). Present in every cull variant (push constants are full at 128B,
// so the global LOD knobs live here). lodDistances.x/y/z are the world-unit switch points LOD0->1/1->2/2->3.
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

#ifndef PE_WEB_PROFILE // cluster geometry and instance batching are off on the web (spec decision 6)
[[vk::binding(20, 0)]] StructuredBuffer<ClusterBvhNode> ClusterBvhNodes;
[[vk::binding(21, 0)]] RWByteAddressBuffer ClusterWorkQueue;
[[vk::binding(22, 0)]] StructuredBuffer<uint> VisibleInstances;
[[vk::binding(23, 0)]] ByteAddressBuffer VisibleDispatchArgs;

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
float TransparentSortKey(float3 aabbMin, float3 aabbMax)
{
    float3 center = (aabbMin + aabbMax) * 0.5;
    float3 camPos = float3(pc.cameraPositionX, pc.cameraPositionY, pc.cameraPositionZ);
    if (clusterOrthographic != 0u)
    {
        // PerFrameData.invView column 2: live left-handed forward, even with frozen culling planes.
        float3 forward = asfloat(NodeData.Load3(128u + 2u * 16u));
        return -dot(center - camPos, forward);
    }

    return -distance(camPos, center);
}

// Wave-coalesced append into a counter-addressed buffer. The lanes of this wave with `emit==true`
// reserve a contiguous slot range with a SINGLE InterlockedAdd issued by the first active lane
// (waveCount==0 skips the atomic entirely); every lane then returns its own slot = base + (number
// of earlier active emit-lanes in the wave). Replaces the per-lane InterlockedAdd on the hot opaque
// buckets: same-address atomics are warp-coalesced on NVIDIA SPIR-V but serialize on DXIL/DX12, the
// sole cause of the ~55x CullingPass GPU-time gap at 50k draws. All active lanes must call this
// uniformly so the wave ballot sees the full set; `emit` selects which of them actually reserve.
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

#if defined(PHASE1) || defined(PHASE2)
// Two-phase temporal Hi-Z occlusion culling. Per-draw visibility flag carried from the
// previous frame's phase 2. Phase 1 draws last-frame-visible opaque objects (set A) to seed
// this frame's depth/Hi-Z; phase 2 tests every object against THIS frame's Hi-Z, rewrites the
// flag, and emits only the newly-disoccluded opaque objects (set B). Occluded objects end up in
// neither set -> drawn 0x, which is the whole point (cull the depth prepass, not just GBuffer).
[[vk::binding(15, 0)]] RWStructuredBuffer<uint> Visibility;

// Emit a passing OPAQUE draw into the phase output set (descriptor binds set A or B + its
// counter). Transparents/selected are never occlusion-culled — the frustum Culling pass owns
// those — so the phase variants only handle renderType 1/2 (opaque / alpha-cut, SS + DS).
// All active lanes reaching EmitOpaque must execute uniformly across WaveAppend.
void EmitOpaque(DrawIndexedIndirectCommand cmd, uint type, bool doubleSided, bool skinned, bool emitDraw)
{
    uint bucket = (type == 2u ? 1u : 0u) + (doubleSided ? 5u : 0u);
#if defined(PHASE1)
    uint instanceBase = drawCapacity * 2u;
#else
    uint instanceBase = drawCapacity * 3u;
#endif
    bool eligible = emitDraw && skinnedInstancing != 0u && skinned && (type == 1u || type == 2u);
    bool emit = BatchInstances(cmd, cmd.firstInstance, bucket, eligible, instanceBase, 9u);
    bool shouldEmit = emitDraw && emit;

    bool emitOpaqueSS = shouldEmit && (type == 1u) && !doubleSided;
    bool emitOpaqueDS = shouldEmit && (type == 1u) && doubleSided;
    bool emitAlphaCutSS = shouldEmit && (type == 2u) && !doubleSided;
    bool emitAlphaCutDS = shouldEmit && (type == 2u) && doubleSided;

    uint slot;

    slot = WaveAppend(0u, emitOpaqueSS);
    if (emitOpaqueSS)
        IndirectOpaqueSS[slot] = cmd;

    slot = WaveAppend(5u, emitOpaqueDS);
    if (emitOpaqueDS)
        IndirectOpaqueDS[slot] = cmd;

    slot = WaveAppend(1u, emitAlphaCutSS);
    if (emitAlphaCutSS)
        IndirectAlphaCutSS[slot] = cmd;

    slot = WaveAppend(6u, emitAlphaCutDS);
    if (emitAlphaCutDS)
        IndirectAlphaCutDS[slot] = cmd;
}
#endif

// Discrete LOD: pick a level by camera distance to the world AABB and override the draw's index range.
void SelectLod(inout DrawIndexedIndirectCommand cmd, Mesh_Constants constants, float3 aabbMin, float3 aabbMax)
{
    if (lodEnabled == 0u || constants.lodMeshEnabled == 0u || constants.lodCount <= 1u)
        return;

    // Nearest point of the AABB, not its center: a big mesh (an arena floor) stays full-res while the
    // camera is over it instead of dropping to a coarse LOD whose edge chords open holes underfoot.
    float3 lodCam = float3(pc.cameraPositionX, pc.cameraPositionY, pc.cameraPositionZ);
    float lodDist = distance(lodCam, clamp(lodCam, aabbMin, aabbMax)) * lodBias * constants.lodMeshBias;
    uint lod = 0u;
    if (lodDist > lodDistances.x) lod = 1u;
    if (lodDist > lodDistances.y) lod = 2u;
    if (lodDist > lodDistances.z) lod = 3u;
    lod = min(lod + constants.lodShift, constants.lodCount - 1u); // per-mesh shift toward coarser
    cmd.firstIndex = constants.lodIndexOffset[lod];
    cmd.indexCount = constants.lodIndexCount[lod];
}

#ifdef PE_WEB_PROFILE
// Web profile (WebGPU RHI spec decision 9): every mesh's draw goes to its own slot every frame, a culled one with zero
// instances, so there are no counters, buckets, wave ops or zero fills. Scene::DrawBucket picks each pass's meshes.
[numthreads(64, 1, 1)] void mainCS(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    uint idx = (group.x + group.y * 65535u) * 64u + thread.x;
    if (idx >= pc.maxDrawCount)
        return;

#if defined(PHASE1)
    if (Visibility[idx] == 0u)
        return;
#endif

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

    if (pc.enableFrustumCulling != 0u)
        visible = visible && PeAABBInFrustum(aabbMin, aabbMax, pc.frustumPlanes);

    SelectLod(cmd, constants, aabbMin, aabbMax);
    cmd.instanceCount = visible ? cmd.instanceCount : 0u;
    cmd.firstInstance = idx;
    IndirectOpaqueSS[idx] = cmd;
}
#else

void EnqueueClusterBvhRoots(bool emitClusterRoots, uint packedInstanceIdx, Mesh_Constants constants,
                            float4x4 worldMatrix, float boundsPad)
{
    uint rootCount = emitClusterRoots ? constants.clusterBvhRootCount : 0u;
    uint maxRoots = WaveActiveMax(rootCount);
    if (maxRoots == 0u)
        return;

    float scale = emitClusterRoots ? PeMatrixMaxScale(worldMatrix) : 1.0;
    float3 camPos = float3(pc.cameraPositionX, pc.cameraPositionY, pc.cameraPositionZ);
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
            bool isDeformed = (constants.editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u;
            uint frustumEnable = isDeformed ? 0u : pc.enableFrustumCulling;
            float3 nodeMin;
            float3 nodeMax;
            bool pass = PeClusterNodePassesLodAndFrustumPadded(node, worldMatrix, scale, camPos,
                                                               clusterProjectionScale, clusterOrthographic,
                                                               clusterErrorPixels, frustumEnable,
                                                               pc.frustumPlanes, clusterStreamingEnabled == 0u,
                                                               boundsPad,
                                                               nodeMin, nodeMax);
#if defined(HIZ_OCCLUSION) || defined(PHASE2)
            if (pass && !isDeformed && PeAABBOccluded(nodeMin, nodeMax, HiZPyramid,
                                                      occViewProj, occPyrWidth, occPyrHeight, occMipCount, occBias))
            {
                pass = false;
            }
#endif
            if (pass)
            {
                bool isLeaf = (node.childCount & PE_CLUSTER_BVH_LEAF_BIT) != 0u;
                emitLeaf = isLeaf;
                emitInternal = !isLeaf;
            }
        }

        uint2 item = uint2(packedInstanceIdx, nodeIdx);
        PeWaveAppendClusterQueue(ClusterWorkQueue, PE_CLUSTER_QUEUE_A_CTRL, PE_CLUSTER_PAYLOAD_OFFSET,
                                 clusterNodeQueueCapacity, 64u, 1u, emitInternal, item);
        PeWaveAppendClusterQueue(ClusterWorkQueue, PE_CLUSTER_LEAF_CTRL, leafBase,
                                 clusterLeafQueueCapacity, 1u, 2u, emitLeaf, item);
    }
}

[numthreads(64, 1, 1)] void mainCS(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    uint tid = (group.x + group.y * 65535u) * 64u + thread.x;
    uint idx = tid;
    if ((pc.cullFlags & 4u) != 0u)
    {
        uint visibleCount = VisibleDispatchArgs.Load(0u);
        if (tid >= visibleCount)
            return;

        idx = VisibleInstances[tid];
    }

    if (idx >= pc.maxDrawCount)
        return;

#if defined(PHASE1)
    if (Visibility[idx] == 0u)
    {
        // Subjects contribute before occluders, including the first frame after a reveal.
        if ((MeshConstants[idx].editorFlags & PE_EDITOR_FLAG_CUTAWAY_SUBJECT) == 0u)
            return;
    }
#endif

    DrawIndexedIndirectCommand cmd = IndirectCommandsIn[idx];

    if (cmd.indexCount == 0 || cmd.instanceCount == 0)
        return;

    Mesh_Constants constants = MeshConstants[idx];

    bool isVoxel = (constants.editorFlags & 4u) != 0u;
    // bit3 = transparent (water) voxel: still a voxel (skips the standard-pbr two-phase buckets) but kept
    // OUT of the opaque voxel bucket below — the transparent GBuffer pass draws it unculled by slot list.
    bool isVoxelTransparent = (constants.editorFlags & 8u) != 0u;
    // bit4 = terrain: like voxels, drawn by a dedicated pipeline from its own bucket (frustum-only,
    // not the standard-pbr two-phase Hi-Z buckets).
    bool isTerrain = (constants.editorFlags & 16u) != 0u;
    const bool clusterRenderType = constants.renderType == 1u || constants.renderType == 2u;
    const bool subject = (constants.editorFlags & PE_EDITOR_FLAG_CUTAWAY_SUBJECT) != 0u;
    bool isClustered = !subject && (pc.cullFlags & 2u) != 0u && clustersEnabled != 0u &&
                       constants.clusterBvhRootCount != 0u && clusterRenderType &&
                       !isVoxel && !isTerrain;

    // Per-instance render-visible flag (NodeGpuData byte offset 128, after the two matrices).
    // Cleared by node:set_visible(false) to cull this draw cheaply — no instance/TLAS rebuild.
    uint2 nodeVisibility = NodeData.Load2(constants.meshDataOffset + 128u);
    if (nodeVisibility.x == 0u)
        return;

    float3 localMin = float3(constants.aabbMinX, constants.aabbMinY, constants.aabbMinZ);
    float3 localMax = float3(constants.aabbMaxX, constants.aabbMaxY, constants.aabbMaxZ);

    float4x4 worldMatrix = PeLoadMatrix(NodeData, constants.meshDataOffset);
    float3 aabbMin, aabbMax;
    TransformAABB(localMin, localMax, worldMatrix, aabbMin, aabbMax);
    // Skinned instances publish their current world bounds in the same per-frame buffer as the pose.
    uint skinBoundsOffset = nodeVisibility.y;
    if (skinBoundsOffset != 0u)
    {
        aabbMin = asfloat(NodeData.Load3(skinBoundsOffset));
        aabbMax = asfloat(NodeData.Load3(skinBoundsOffset + 16u));
    }

    float boundsPad = PeClusterDisplacementPad(constants, NodeData);
    if ((constants.editorFlags & PE_EDITOR_FLAG_WPO) != 0u)
        boundsPad += abs(constants.wpoAmplitude);

    aabbMin -= boundsPad;
    aabbMax += boundsPad;

#if defined(PHASE1)
    if (isVoxel || isTerrain)
        return; // voxels/terrain use their frustum-only buckets, not the standard-pbr Hi-Z buckets.
    // Two-phase Hi-Z, phase 1: draw last-frame-visible opaque objects only (set A).
    if (pc.enableFrustumCulling != 0u && !PeAABBInFrustum(aabbMin, aabbMax, pc.frustumPlanes))
        return;

    cmd.firstInstance = idx;
    if (!isClustered)
        SelectLod(cmd, constants, aabbMin, aabbMax);
    EmitOpaque(cmd, constants.renderType, (constants.editorFlags & 2u) != 0u, skinBoundsOffset != 0u, !isClustered);
    EnqueueClusterBvhRoots(isClustered, idx, constants, worldMatrix, boundsPad);
#elif defined(PHASE2)
    if (isVoxel || isTerrain)
        return; // voxels/terrain use their frustum-only buckets, not the standard-pbr Hi-Z buckets.
    // Two-phase Hi-Z, phase 2: test every frustum-visible object against THIS frame's Hi-Z,
    // rewrite its visibility flag, and emit only the newly-disoccluded opaque objects (set B).
    if (pc.enableFrustumCulling != 0u && !PeAABBInFrustum(aabbMin, aabbMax, pc.frustumPlanes))
        return;

    if (subject)
    {
        Visibility[idx] = 1u; // already drawn in phase 1
        return;
    }

    uint wasVisible = Visibility[idx];
    bool visibleNow = !PeAABBOccluded(aabbMin, aabbMax, HiZPyramid,
                                      occViewProj, occPyrWidth, occPyrHeight, occMipCount, occBias);
    Visibility[idx] = visibleNow ? 1u : 0u;
    bool newlyVisible = visibleNow && wasVisible == 0u;

    // Set A already owns visible posed clusters (no per-cluster Hi-Z for bind-pose bounds).
    const bool posed = (constants.editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u;
    isClustered = isClustered && (!posed || wasVisible == 0u);
    if (!WaveActiveAnyTrue(newlyVisible || (visibleNow && isClustered)))
        return;

    cmd.firstInstance = idx;
    if (newlyVisible && !isClustered)
        SelectLod(cmd, constants, aabbMin, aabbMax);
    EmitOpaque(cmd, constants.renderType, (constants.editorFlags & 2u) != 0u,
               skinBoundsOffset != 0u, newlyVisible && !isClustered);
    uint packedInstanceIdx = idx | (wasVisible != 0u ? 0x80000000u : 0u);
    EnqueueClusterBvhRoots(visibleNow && isClustered, packedInstanceIdx, constants, worldMatrix, boundsPad);
#else
    if (pc.enableFrustumCulling != 0u && !PeAABBInFrustum(aabbMin, aabbMax, pc.frustumPlanes))
        return;

#ifdef HIZ_OCCLUSION
    if (PeAABBOccluded(aabbMin, aabbMax, HiZPyramid,
                       occViewProj, occPyrWidth, occPyrHeight, occMipCount, occBias))
        return;
#endif

    cmd.firstInstance = idx;
    if (!isClustered)
        SelectLod(cmd, constants, aabbMin, aabbMax);

    uint type = constants.renderType;
    bool doubleSided = (constants.editorFlags & 2) != 0;

    // Per-bucket emit predicates. Render types are mutually exclusive; "selected" is independent and
    // can fire alongside any type. Evaluated for every active lane (no early branch) so the
    // wave-coalesced appends below see the full ballot for each bucket.
    bool emitVoxel = isVoxel && !isVoxelTransparent;
#ifdef VOXEL_HIZ
    // Temporal Hi-Z: cull voxel chunks occluded in last frame's voxel-inclusive depth pyramid.
    // Only voxels are tested here (regular opaque occlusion is owned by the two-phase passes).
    [branch]
    if (emitVoxel && (pc.cullFlags & 1u) != 0u)
    {
        emitVoxel = !PeAABBOccluded(aabbMin, aabbMax, HiZPyramid,
                                     occViewProj, occPyrWidth, occPyrHeight, occMipCount, occBias);
    }
#endif
    bool emitOpaqueSS = !isClustered && !isVoxel && !isTerrain && (type == 1) && !doubleSided;
    bool emitOpaqueDS = !isClustered && !isVoxel && !isTerrain && (type == 1) && doubleSided;
    bool emitAlphaCutSS = !isClustered && !isVoxel && !isTerrain && (type == 2) && !doubleSided;
    bool emitAlphaCutDS = !isClustered && !isVoxel && !isTerrain && (type == 2) && doubleSided;
    bool mergeTransparent = (pc.cullFlags & 8u) != 0u;
    bool glass = !isVoxel && !isTerrain && type == 4u;
    bool emitAlphaBlend = (!isVoxel && !isTerrain && type == 3u) || (mergeTransparent && glass);
    bool emitTransmission = !mergeTransparent && glass;
    bool emitSelected = !isVoxel && ((constants.editorFlags & 1) != 0);

    DrawIndexedIndirectCommand selectedCmd = cmd;
    uint bucket = (type == 2u ? 1u : 0u) + (doubleSided ? 5u : 0u);
    bool emit = BatchInstances(cmd, idx, bucket,
                               skinnedInstancing != 0u && skinBoundsOffset != 0u &&
                               (emitOpaqueSS || emitOpaqueDS || emitAlphaCutSS || emitAlphaCutDS),
                               drawCapacity, 9u);
    emitOpaqueSS = emitOpaqueSS && emit;
    emitOpaqueDS = emitOpaqueDS && emit;
    emitAlphaCutSS = emitAlphaCutSS && emit;
    emitAlphaCutDS = emitAlphaCutDS && emit;

    // One atomic per wave per non-empty bucket instead of one per visible lane (see WaveAppend).
    uint slot;

    slot = WaveAppend(0, emitOpaqueSS);
    if (emitOpaqueSS)
        IndirectOpaqueSS[slot] = cmd;

    slot = WaveAppend(5, emitOpaqueDS);
    if (emitOpaqueDS)
        IndirectOpaqueDS[slot] = cmd;

    slot = WaveAppend(1, emitAlphaCutSS);
    if (emitAlphaCutSS)
        IndirectAlphaCutSS[slot] = cmd;

    slot = WaveAppend(6, emitAlphaCutDS);
    if (emitAlphaCutDS)
        IndirectAlphaCutDS[slot] = cmd;

    slot = WaveAppend(2, emitAlphaBlend);
    if (emitAlphaBlend)
    {
        IndirectAlphaBlendOut[slot] = cmd;
        SortKeysAlphaBlend[slot] = TransparentSortKey(aabbMin, aabbMax);
    }

    slot = WaveAppend(3, emitTransmission);
    if (emitTransmission)
    {
        IndirectTransmissionOut[slot] = cmd;
        SortKeysTransmission[slot] = TransparentSortKey(aabbMin, aabbMax);
    }

    slot = WaveAppend(4, emitSelected);
    if (emitSelected)
        IndirectSelectedOut[slot] = selectedCmd;

    slot = WaveAppend(7, emitVoxel);
    if (emitVoxel)
        IndirectVoxelsOut[slot] = cmd;

    bool emitTerrain = isTerrain;
    slot = WaveAppend(8, emitTerrain);
    if (emitTerrain)
        IndirectTerrainOut[slot] = cmd;

    EnqueueClusterBvhRoots(isClustered, idx, constants, worldMatrix, boundsPad);
#endif
}
#endif
