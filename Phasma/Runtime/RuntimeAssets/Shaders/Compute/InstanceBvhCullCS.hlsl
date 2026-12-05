#include "ClusterCommon.hlsl"

static const uint PE_INSTANCE_BVH_LEAF_BIT = 0x80000000u;
static const uint PE_INSTANCE_BVH_STACK_CAP = 1024u;
static const uint PE_INSTANCE_BVH_LOCAL_CAP = 64u;
static const uint PE_INSTANCE_BVH_GROUP_THREADS = 64u;
static const uint PE_INSTANCE_BVH_MAX_GROUPS = 64u;

struct InstanceBvhNode
{
    float3 aabbMin;
    uint childOffset;
    float3 aabbMax;
    uint childCount;
};

[[vk::binding(0, 0)]] StructuredBuffer<InstanceBvhNode> InstanceBvhNodes;
[[vk::binding(1, 0)]] StructuredBuffer<uint> InstanceBvhOrder;
[[vk::binding(2, 0)]] RWStructuredBuffer<uint> VisibleInstances;
[[vk::binding(3, 0)]] RWByteAddressBuffer VisibleDispatchArgs;
#ifdef HIZ_OCCLUSION
[[vk::binding(4, 0)]] Texture2D<float> HiZPyramid;
[[vk::binding(5, 0)]] cbuffer OcclusionUBO
{
    float4x4 occViewProj;
    uint occPyrWidth;
    uint occPyrHeight;
    uint occMipCount;
    float occBias;
};
#endif

struct PushConstants_InstanceBvhCull
{
    uint nodeCount;
    uint maxVisibleInstances;
    uint enableFrustumCulling;
    uint enableHiZ;
    float4 frustumPlanes[6];
};
[[vk::push_constant]] PushConstants_InstanceBvhCull pc;

groupshared uint s_stack[PE_INSTANCE_BVH_STACK_CAP];
groupshared uint s_stackTop;

bool IsNodeVisible(InstanceBvhNode node)
{
    if (pc.enableFrustumCulling != 0u &&
        !PeAABBInFrustum(node.aabbMin, node.aabbMax, pc.frustumPlanes))
    {
        return false;
    }

#ifdef HIZ_OCCLUSION
    if (pc.enableHiZ != 0u &&
        PeAABBOccluded(node.aabbMin,
                       node.aabbMax,
                       HiZPyramid,
                       occViewProj,
                       occPyrWidth,
                       occPyrHeight,
                       occMipCount,
                       occBias))
    {
        return false;
    }
#endif

    return true;
}

void UpdateVisibleDispatchArgs(uint rawEnd)
{
    uint clampedEnd = min(rawEnd, pc.maxVisibleInstances);

    if (rawEnd > pc.maxVisibleInstances)
    {
        uint dummyMin;
        VisibleDispatchArgs.InterlockedMin(0u, pc.maxVisibleInstances, dummyMin);
    }

    uint groups = (clampedEnd + 63u) / 64u;

    if (groups > 0u)
    {
        uint gx = min(groups, 65535u);
        uint gy = (groups + 65534u) / 65535u;
        uint dummyMax;
        VisibleDispatchArgs.InterlockedMax(4u, gx, dummyMax);
        VisibleDispatchArgs.InterlockedMax(8u, gy, dummyMax);
        VisibleDispatchArgs.InterlockedMax(12u, 1u, dummyMax);
    }
}

void EmitVisibleInstancesWave(uint firstOrderIdx, uint emitCount)
{
    uint waveTotal = WaveActiveSum(emitCount);
    uint laneOffset = WavePrefixSum(emitCount);
    uint waveBase = 0u;

    if (waveTotal > 0u && WaveIsFirstLane())
    {
        VisibleDispatchArgs.InterlockedAdd(0u, waveTotal, waveBase);
        UpdateVisibleDispatchArgs(waveBase + waveTotal);
    }

    waveBase = WaveReadLaneFirst(waveBase);
    uint dstBase = waveBase + laneOffset;

    for (uint i = 0u; i < emitCount; ++i)
    {
        uint dstSlot = dstBase + i;

        if (dstSlot < pc.maxVisibleInstances)
            VisibleInstances[dstSlot] = InstanceBvhOrder[firstOrderIdx + i];
    }
}

void EmitVisibleInstancesScalar(uint firstOrderIdx, uint count)
{
    if (count == 0u)
        return;

    uint baseSlot = 0u;
    VisibleDispatchArgs.InterlockedAdd(0u, count, baseSlot);
    UpdateVisibleDispatchArgs(baseSlot + count);

    for (uint i = 0u; i < count; ++i)
    {
        uint dstSlot = baseSlot + i;

        if (dstSlot < pc.maxVisibleInstances)
            VisibleInstances[dstSlot] = InstanceBvhOrder[firstOrderIdx + i];
    }
}

void DrainLocalStack(inout uint localStack[PE_INSTANCE_BVH_LOCAL_CAP], uint localTop)
{
    while (localTop > 0u)
    {
        localTop -= 1u;
        uint nodeIdx = localStack[localTop];

        if (nodeIdx >= pc.nodeCount)
            continue;

        InstanceBvhNode node = InstanceBvhNodes[nodeIdx];

        if (!IsNodeVisible(node))
            continue;

        bool isLeaf = (node.childCount & PE_INSTANCE_BVH_LEAF_BIT) != 0u;

        if (isLeaf)
        {
            uint count = node.childCount & ~PE_INSTANCE_BVH_LEAF_BIT;
            EmitVisibleInstancesScalar(node.childOffset, count);
            continue;
        }

        for (uint c = 0u; c < node.childCount; ++c)
        {
            if (localTop < PE_INSTANCE_BVH_LOCAL_CAP)
            {
                localStack[localTop] = node.childOffset + c;
                localTop += 1u;
            }
        }
    }
}

bool ResolveGroupStartNode(uint groupIdx, out uint outNodeIdx)
{
    outNodeIdx = 0u;

    if (groupIdx >= PE_INSTANCE_BVH_MAX_GROUPS || pc.nodeCount == 0u)
        return false;

    InstanceBvhNode root = InstanceBvhNodes[0];

    if ((root.childCount & PE_INSTANCE_BVH_LEAF_BIT) != 0u)
        return groupIdx == 0u;

    if (!IsNodeVisible(root))
        return false;

    uint c0 = groupIdx / 8u;
    uint c1 = groupIdx % 8u;

    if (c0 >= root.childCount)
        return false;

    uint childIdx = root.childOffset + c0;
    InstanceBvhNode child = InstanceBvhNodes[childIdx];

    if (!IsNodeVisible(child))
        return false;

    if ((child.childCount & PE_INSTANCE_BVH_LEAF_BIT) != 0u)
    {
        outNodeIdx = childIdx;
        return c1 == 0u;
    }

    if (c1 >= child.childCount)
        return false;

    outNodeIdx = child.childOffset + c1;
    return true;
}

// Dispatch (64, 1, 1): expands root + depth-1 across up to 64 independent workgroups.
[numthreads(PE_INSTANCE_BVH_GROUP_THREADS, 1, 1)]
void mainCS(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    if (thread.x == 0u)
    {
        uint startNode = 0u;

        if (ResolveGroupStartNode(group.x, startNode))
        {
            s_stack[0] = startNode;
            s_stackTop = 1u;
        }
        else
        {
            s_stackTop = 0u;
        }
    }

    GroupMemoryBarrierWithGroupSync();

    uint localStack[PE_INSTANCE_BVH_LOCAL_CAP];

    while (true)
    {
        uint curTop = s_stackTop;

        if (curTop == 0u)
            break;

        uint popCount = min(curTop, PE_INSTANCE_BVH_GROUP_THREADS);
        uint popBase = curTop - popCount;
        bool hasNode = thread.x < popCount;
        uint nodeIdx = hasNode ? s_stack[popBase + thread.x] : 0u;

        GroupMemoryBarrierWithGroupSync();

        if (thread.x == 0u)
            s_stackTop = popBase;

        GroupMemoryBarrierWithGroupSync();

        uint emitOrderOffset = 0u;
        uint emitCount = 0u;
        uint pushChildOffset = 0u;
        uint pushCount = 0u;

        if (hasNode && nodeIdx < pc.nodeCount)
        {
            InstanceBvhNode node = InstanceBvhNodes[nodeIdx];

            if (IsNodeVisible(node))
            {
                bool isLeaf = (node.childCount & PE_INSTANCE_BVH_LEAF_BIT) != 0u;

                if (isLeaf)
                {
                    emitOrderOffset = node.childOffset;
                    emitCount = node.childCount & ~PE_INSTANCE_BVH_LEAF_BIT;
                }
                else
                {
                    pushChildOffset = node.childOffset;
                    pushCount = node.childCount;
                }
            }
        }

        EmitVisibleInstancesWave(emitOrderOffset, emitCount);

        uint wavePushTotal = WaveActiveSum(pushCount);
        uint lanePushOffset = WavePrefixSum(pushCount);
        uint wavePushBase = 0u;

        if (wavePushTotal > 0u && WaveIsFirstLane())
            InterlockedAdd(s_stackTop, wavePushTotal, wavePushBase);

        wavePushBase = WaveReadLaneFirst(wavePushBase);

        uint localTop = 0u;

        for (uint c = 0u; c < pushCount; ++c)
        {
            uint dst = wavePushBase + lanePushOffset + c;
            uint childNodeIdx = pushChildOffset + c;

            if (dst < PE_INSTANCE_BVH_STACK_CAP)
            {
                s_stack[dst] = childNodeIdx;
            }
            else if (localTop < PE_INSTANCE_BVH_LOCAL_CAP)
            {
                localStack[localTop] = childNodeIdx;
                localTop += 1u;
            }
        }

        if (localTop > 0u)
            DrainLocalStack(localStack, localTop);

        GroupMemoryBarrierWithGroupSync();

        if (thread.x == 0u && s_stackTop > PE_INSTANCE_BVH_STACK_CAP)
            s_stackTop = PE_INSTANCE_BVH_STACK_CAP;

        GroupMemoryBarrierWithGroupSync();
    }
}
