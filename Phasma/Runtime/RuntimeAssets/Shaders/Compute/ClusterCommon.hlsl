#ifndef PE_CLUSTER_COMMON_HLSL
#define PE_CLUSTER_COMMON_HLSL

#ifndef PE_DRAW_INDEXED_INDIRECT_COMMAND
#define PE_DRAW_INDEXED_INDIRECT_COMMAND
struct DrawIndexedIndirectCommand
{
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};
#endif

struct ClusterMeshletDesc
{
    uint vertOffset;
    uint triOffset;
    uint vertCount;
    uint triCount;
};

struct ClusterBvhNode
{
    float4 bounds;
    float maxCoarserError;
    float minFinerError;
    uint childOffset;
    uint childCount;
};

static const uint PE_CLUSTER_BVH_LEAF_BIT = 0x80000000u;
static const uint PE_CLUSTER_PAGE_INDICES = 16384u; // 64 KiB of uint32 indices per page
static const uint PE_CLUSTER_PAGE_INVALID = 0xFFFFFFFFu;

struct GeometryCluster
{
    float4 bounds;
    float4 coarserBounds;
    float4 finerBounds;
    float coarserError;
    float finerError;
    uint firstIndex;
    uint indexCount;
};

struct PushConstants_ClusterCull
{
    uint enableFrustumCulling;
    uint pingPong;
    float clusterErrorPixels;
    float clusterProjectionScale;
    float cameraPositionX;
    float cameraPositionY;
    float cameraPositionZ;
    uint clusterOrthographic;
    float4 frustumPlanes[6];
};

static const uint PE_CLUSTER_QUEUE_A_CTRL = 0u;
static const uint PE_CLUSTER_QUEUE_B_CTRL = 16u;
static const uint PE_CLUSTER_LEAF_CTRL = 32u;
static const uint PE_CLUSTER_OVERFLOW_OFFSET = 48u;
static const uint PE_CLUSTER_PAYLOAD_OFFSET = 64u;

static const float PE_CLUSTER_SW_MAX_PIXELS = 96.0;
static const float PE_CLUSTER_SW_MAX_AVG_TRI_PIXELS = 10.0;
static const float PE_CLUSTER_SW_MAX_BBOX_AREA = 9216.0;
static const uint PE_CLUSTER_SW_TRI_GUARD_AREA = 9604u;
static const float PE_CLUSTER_SW_TINY_PIXELS = 16.0;
// ponytail: 8 fractional bits on the tested desktop rasterizers; read the device limit if a backend differs.
static const int PE_RASTER_SUBPIXELS = 256;
static const uint PE_CLUSTER_SW_PAYLOAD_OFFSET = 16u;
static const uint PE_EDITOR_FLAG_VOXEL = 4u;                           // Mesh_Constants.editorFlags bit 2
static const uint PE_EDITOR_FLAG_TERRAIN = 16u;                        // Mesh_Constants.editorFlags bit 4
static const uint PE_EDITOR_FLAG_MATERIALX = 32u;                      // Mesh_Constants.editorFlags bit 5
static const uint PE_EDITOR_FLAG_BASE_COLOR_HAS_ZERO_ALPHA = 1024u; // Mesh_Constants.editorFlags bit 10
static const uint PE_EDITOR_FLAG_CLUSTER_PACKED_VERTICES = 2048u;     // Mesh_Constants.editorFlags bit 11
static const uint PE_EDITOR_FLAG_DISPLACED = 4096u;                   // Mesh_Constants.editorFlags bit 12
static const uint PE_EDITOR_FLAG_CLUSTER_STREAMED_VERTICES = 8192u;   // Mesh_Constants.editorFlags bit 13
#ifndef PE_EDITOR_FLAG_WPO_DEFINED
#define PE_EDITOR_FLAG_WPO_DEFINED
static const uint PE_EDITOR_FLAG_WPO = 16384u;                        // Mesh_Constants.editorFlags bit 14
#endif

float3 PeSafeNormalize(float3 v)
{
    float len2 = dot(v, v);
    return len2 > 1e-12f ? v * rsqrt(len2) : float3(0.0f, 0.0f, 0.0f);
}

#ifdef STRUCTURES_H_
// ClusterVisResolve writes this mesh's surface from the visibility payload; the raster G-buffer writes the rest.
bool PeIsClusterResolved(Mesh_Constants mesh)
{
    const bool opaque = mesh.renderType == 1u || mesh.renderType == 2u;
    const bool ownPipeline = (mesh.editorFlags & (PE_EDITOR_FLAG_VOXEL | PE_EDITOR_FLAG_TERRAIN)) != 0u;
    return mesh.clusterBvhRootCount != 0u && opaque && !ownPipeline;
}

// The direct cluster lighting pass shades this mesh; MaterialShade shades the MaterialX ones.
bool PeIsClusterDirectShaded(Mesh_Constants mesh, bool openpbrActive)
{
    const bool materialX = openpbrActive && (mesh.editorFlags & PE_EDITOR_FLAG_MATERIALX) != 0u;
    return PeIsClusterResolved(mesh) && !materialX;
}

float PeClusterDisplacementPad(Mesh_Constants mesh, ByteAddressBuffer frameData)
{
    // Indexed visibility can still displace a rooted mesh without a traversal dispatch.
    const bool opaque = mesh.renderType == 1u || mesh.renderType == 2u;
    [branch]
    if (opaque && mesh.clusterBvhRootCount != 0u && (mesh.editorFlags & PE_EDITOR_FLAG_DISPLACED) != 0u)
        return asfloat(frameData.Load(mesh.meshDataOffset + 140u)); // NodeGpuData world radius, excluding WPO

    return 0.0f;
}

float PeLoadDisplacementScale(Mesh_Constants mc,
                              StructuredBuffer<MaterialGpuData> matTable,
                              ByteAddressBuffer matBytes)
{
    if ((mc.editorFlags & PE_EDITOR_FLAG_DISPLACED) == 0u)
        return 0.0f;

    return (mc.materialByteOffset != 0xFFFFFFFFu)
               ? asfloat(matBytes.Load(mc.materialByteOffset + 92u))
               : matTable[mc.materialId].shadowTransmittance.w;
}

#ifdef MATERIAL_FLAGS_H_
uint PeSelectHeightTextureIndex(Mesh_Constants mc, out bool useLuminance)
{
    useLuminance = false;
    if (HasTexture(mc.textureMask, TEX_OCCLUSION_BIT) && uint(mc.meshImageIndex[3]) != 0xFFFFFFFFu)
        return uint(mc.meshImageIndex[3]);

    if (HasTexture(mc.textureMask, TEX_METAL_ROUGH_BIT) && uint(mc.meshImageIndex[1]) != 0xFFFFFFFFu)
        return uint(mc.meshImageIndex[1]);

    if (HasTexture(mc.textureMask, TEX_BASE_COLOR_BIT) && uint(mc.meshImageIndex[0]) != 0xFFFFFFFFu)
    {
        useLuminance = true;
        return uint(mc.meshImageIndex[0]);
    }

    return 0xFFFFFFFFu;
}

float PeComputeHeightOffset(float4 texSample, bool useLuminance, float displacementScale)
{
    float h = useLuminance
                  ? dot(texSample.rgb, float3(0.2126f, 0.7152f, 0.0722f))
                  : texSample.r;
    return (h - 0.5f) * displacementScale;
}
#endif
#endif

float3 PeUnpackClusterPosition(uint2 packedPos, float3 aabbMin, float3 aabbMax, out float tangentSign)
{
    uint qx = packedPos.x & 0x1FFFFFu;
    uint qy = (packedPos.x >> 21u) | ((packedPos.y & 0x3FFu) << 11u);
    uint qz = (packedPos.y >> 10u) & 0x1FFFFFu;
    tangentSign = ((packedPos.y >> 31u) != 0u) ? -1.0f : 1.0f;

    float3 t = float3(qx, qy, qz) * (1.0f / 2097151.0f);
    return lerp(aabbMin, aabbMax, t);
}

float3 PeDecodeOctSnorm16(uint packed)
{
    int ix = int(packed << 16u) >> 16;
    int iy = int(packed) >> 16;
    float2 f = clamp(float2(ix, iy) * (1.0f / 32767.0f), -1.0f, 1.0f);

    float3 n = float3(f.x, f.y, 1.0f - abs(f.x) - abs(f.y));
    float t = saturate(-n.z);
    n.x += (n.x >= 0.0f) ? -t : t;
    n.y += (n.y >= 0.0f) ? -t : t;

    float len2 = dot(n, n);
    return len2 > 1e-12f ? n * rsqrt(len2) : float3(0.0f, 0.0f, 1.0f);
}

float4 PeUnpackRgba8(uint packed)
{
    return float4(float(packed & 0xFFu),
                  float((packed >> 8u) & 0xFFu),
                  float((packed >> 16u) & 0xFFu),
                  float((packed >> 24u) & 0xFFu)) *
           (1.0f / 255.0f);
}

struct ClusterSwDraw
{
    uint instanceIdx;
    uint firstIndex;
    uint indexCount;
    int vertexOffset;
};

float4x4 PeLoadMatrix(ByteAddressBuffer nodeData, uint byteOffset)
{
    float4x4 result;
    result[0] = asfloat(nodeData.Load4(byteOffset + 0u));
    result[1] = asfloat(nodeData.Load4(byteOffset + 16u));
    result[2] = asfloat(nodeData.Load4(byteOffset + 32u));
    result[3] = asfloat(nodeData.Load4(byteOffset + 48u));
    return result;
}

float PeMatrixMaxScale(float4x4 world)
{
    // Gershgorin bounds on A*A^T cover shear and stay exact for orthogonal basis vectors.
    float3 a = world[0].xyz;
    float3 b = world[1].xyz;
    float3 c = world[2].xyz;
    float ab = abs(dot(a, b));
    float ac = abs(dot(a, c));
    float bc = abs(dot(b, c));
    return sqrt(max(dot(a, a) + ab + ac, max(dot(b, b) + ab + bc, dot(c, c) + ac + bc)));
}

bool PeAABBInFrustum(float3 aabbMin, float3 aabbMax, float4 planes[6])
{
    for (int i = 0; i < 6; ++i)
    {
        float3 normal = planes[i].xyz;
        // A rounded midpoint can move a distant tile's touching edge outside the plane.
        float3 support = float3(normal.x >= 0.0 ? aabbMax.x : aabbMin.x,
                                normal.y >= 0.0 ? aabbMax.y : aabbMin.y,
                                normal.z >= 0.0 ? aabbMax.z : aabbMin.z);
        if (dot(normal, support) + planes[i].w < 0.0)
            return false;
    }

    return true;
}

bool PeAABBOccluded(float3 aabbMin, float3 aabbMax, Texture2D<float> hiZPyramid,
                    float4x4 occViewProj, uint occPyrWidth, uint occPyrHeight, uint occMipCount, float occBias)
{
    if (occPyrWidth == 0u || occPyrHeight == 0u || occMipCount == 0u)
        return false;

    float3 ext = aabbMax - aabbMin;
    if (!all(isfinite(ext)))
        return false;

    float4 c000 = mul(float4(aabbMin, 1.0), occViewProj);
    float4 dx = occViewProj[0] * ext.x;
    float4 dy = occViewProj[1] * ext.y;
    float4 dz = occViewProj[2] * ext.z;

    float4 c100 = c000 + dx;
    float4 c010 = c000 + dy;
    float4 c110 = c100 + dy;
    float4 c001 = c000 + dz;
    float4 c101 = c100 + dz;
    float4 c011 = c010 + dz;
    float4 c111 = c110 + dz;

    float minW = min(min(min(c000.w, c100.w), min(c010.w, c110.w)),
                     min(min(c001.w, c101.w), min(c011.w, c111.w)));
    if (minW <= 0.0)
        return false; // crosses/behind the near plane -> conservatively keep visible

    float3 n000 = c000.xyz / c000.w;
    float3 n100 = c100.xyz / c100.w;
    float3 n010 = c010.xyz / c010.w;
    float3 n110 = c110.xyz / c110.w;
    float3 n001 = c001.xyz / c001.w;
    float3 n101 = c101.xyz / c101.w;
    float3 n011 = c011.xyz / c011.w;
    float3 n111 = c111.xyz / c111.w;

    float2 ndcMin = min(min(min(n000.xy, n100.xy), min(n010.xy, n110.xy)),
                        min(min(n001.xy, n101.xy), min(n011.xy, n111.xy)));
    float2 ndcMax = max(max(max(n000.xy, n100.xy), max(n010.xy, n110.xy)),
                        max(max(n001.xy, n101.xy), max(n011.xy, n111.xy)));
    float nearestZ = max(max(max(n000.z, n100.z), max(n010.z, n110.z)),
                         max(max(n001.z, n101.z), max(n011.z, n111.z)));

    if (ndcMin.x < -1.0 || ndcMin.y < -1.0 || ndcMax.x > 1.0 || ndcMax.y > 1.0)
        return false;

    float2 uvMin = saturate(ndcMin * 0.5 + 0.5);
    float2 uvMax = saturate(ndcMax * 0.5 + 0.5);
    float2 pxMin = uvMin * float2(occPyrWidth, occPyrHeight);
    float2 pxMax = uvMax * float2(occPyrWidth, occPyrHeight);

    float rectW = max(1.0, pxMax.x - pxMin.x);
    float rectH = max(1.0, pxMax.y - pxMin.y);
    int mip = (int)clamp(ceil(log2(max(rectW, rectH))), 0.0, (float)(occMipCount - 1u));

    uint mipW = max(1u, occPyrWidth >> mip);
    uint mipH = max(1u, occPyrHeight >> mip);
    int2 c0 = int2(clamp(int(pxMin.x) >> mip, 0, int(mipW) - 1), clamp(int(pxMin.y) >> mip, 0, int(mipH) - 1));
    int2 c1 = int2(clamp(int(pxMax.x) >> mip, 0, int(mipW) - 1), clamp(int(pxMax.y) >> mip, 0, int(mipH) - 1));

    float tileDepth = hiZPyramid.Load(int3(c0.x, c0.y, mip));
    tileDepth = min(tileDepth, hiZPyramid.Load(int3(c1.x, c0.y, mip)));
    tileDepth = min(tileDepth, hiZPyramid.Load(int3(c0.x, c1.y, mip)));
    tileDepth = min(tileDepth, hiZPyramid.Load(int3(c1.x, c1.y, mip)));

    // Reverse-Z raster accepts equal depth. A negative scene bias must not reject closer surfaces.
    bool occluded = nearestZ < tileDepth * (1.0 - max(occBias, 0.0));

#ifdef VOXEL_HIZ
    // A changed blocker behind the minimum sampled depth cannot have supplied the occlusion.
    if (occluded && nearestDamage >= tileDepth)
    {
        uint2 first = min(uint2(uvMin * 32.0), 31u);
        uint2 last = min(uint2(uvMax * 32.0), 31u);
        uint columns = (0xffffffffu << first.x) & (0xffffffffu >> (31u - last.x));
        [loop]
        for (uint y = first.y; y <= last.y; ++y)
        {
            if ((damageRows[y >> 2u][y & 3u] & columns) != 0u)
                return false;
        }
    }
#endif

    return occluded;
}

float PeClusterScaledError(float error, float scale, float projScale)
{
    // Reassociation can put BVH pruning and exact emission on opposite sides of the same cut.
    precise float scaledError = error * scale * projScale;
    return scaledError;
}

float PeClusterProjectedError(float4 bounds, float error, float4x4 world, float scale,
                              float3 camPos, float projScale, uint orthographic, float boundsPad)
{
    float3 center = mul(float4(bounds.xyz, 1.0), world).xyz;
    float radius = bounds.w * scale + boundsPad;
    float dist = orthographic != 0u ? 1.0 : max(distance(center, camPos) - radius, 0.01);
    return PeClusterScaledError(error, scale, projScale) / dist;
}

float PeClusterMinProjectedError(float4 bounds, float minFinerError, float4x4 world, float scale,
                                 float3 camPos, float projScale, uint orthographic)
{
    if (minFinerError <= 0.0)
        return 0.0;

    float3 center = mul(float4(bounds.xyz, 1.0), world).xyz;
    float radius = bounds.w * scale;
    float maxDist = orthographic != 0u ? 1.0 : max(distance(center, camPos) + radius, 0.01);
    return PeClusterScaledError(minFinerError, scale, projScale) / maxDist;
}

bool PeClusterNodePassesLodAndFrustumPadded(ClusterBvhNode node, float4x4 world, float scale,
                                            float3 camPos, float projScale, uint orthographic,
                                            float errorPixels, uint enableFrustum, float4 planes[6],
                                            bool allowFinerPrune, float boundsPad,
                                            out float3 aabbMin, out float3 aabbMax)
{
    aabbMin = float3(0.0, 0.0, 0.0);
    aabbMax = float3(0.0, 0.0, 0.0);

    float3 center = mul(float4(node.bounds.xyz, 1.0), world).xyz;
    float radius = node.bounds.w * scale + boundsPad;
    float camDist = orthographic != 0u ? 1.0 : distance(center, camPos);

    float coarserDist = orthographic != 0u ? 1.0 : max(camDist - radius, 0.01);
    if (PeClusterScaledError(node.maxCoarserError, scale, projScale) / coarserDist <= errorPixels)
        return false;

    if (allowFinerPrune && node.minFinerError > 0.0)
    {
        float finerDist = orthographic != 0u ? 1.0 : max(camDist + radius, 0.01);
        if (PeClusterScaledError(node.minFinerError, scale, projScale) / finerDist > errorPixels)
            return false;
    }

    aabbMin = center - radius;
    aabbMax = center + radius;

    if (enableFrustum != 0u && !PeAABBInFrustum(aabbMin, aabbMax, planes))
        return false;

    return true;
}

bool PeClusterNodePassesLodAndFrustum(ClusterBvhNode node, float4x4 world, float scale,
                                      float3 camPos, float projScale, uint orthographic,
                                      float errorPixels, uint enableFrustum, float4 planes[6],
                                      bool allowFinerPrune, out float3 aabbMin, out float3 aabbMax)
{
    return PeClusterNodePassesLodAndFrustumPadded(node,
                                                 world,
                                                 scale,
                                                 camPos,
                                                 projScale,
                                                 orthographic,
                                                 errorPixels,
                                                 enableFrustum,
                                                 planes,
                                                 allowFinerPrune,
                                                 0.0f,
                                                 aabbMin,
                                                 aabbMax);
}

#ifndef PE_WEB_PROFILE
void PeWaveAppendClusterQueue(RWByteAddressBuffer workQueue, uint ctrlOffset, uint payloadBase, uint capacity,
                              uint threadsPerGroup, uint overflowBit, bool emit, uint2 item)
{
    uint laneSlot = WavePrefixCountBits(emit);
    uint waveCount = WaveActiveCountBits(emit);
    uint base = 0u;

    if (waveCount > 0u && WaveIsFirstLane())
    {
        workQueue.InterlockedAdd(ctrlOffset, waveCount, base);
        bool overflowed = (base >= capacity) || (waveCount > capacity - base);
        uint newCount = overflowed ? capacity : (base + waveCount);
        if (overflowed)
        {
            uint dummyMin;
            workQueue.InterlockedMin(ctrlOffset, capacity, dummyMin);

            uint dummyOverflow;
            workQueue.InterlockedOr(PE_CLUSTER_OVERFLOW_OFFSET, overflowBit, dummyOverflow);
        }

        if (newCount > 0u)
        {
            uint groups = (newCount - 1u) / threadsPerGroup + 1u;
            uint gx = min(groups, 65535u);
            uint gy = (groups - 1u) / 65535u + 1u;
            uint dummyMax;
            workQueue.InterlockedMax(ctrlOffset + 4u, gx, dummyMax);
            if (base == 0u || gy > 1u)
                workQueue.InterlockedMax(ctrlOffset + 8u, gy, dummyMax);
            if (base == 0u)
                workQueue.InterlockedMax(ctrlOffset + 12u, 1u, dummyMax);
        }
    }

    base = WaveReadLaneFirst(base);
    if (emit && base < capacity && laneSlot < capacity - base)
    {
        uint slot = base + laneSlot;
        workQueue.Store2(payloadBase + slot * 8u, item);
    }
}

static const uint PE_CLUSTER_SW_PHASE_BIT = 0x01000000u;   // bit 24 of 25-bit swDrawPayload (0 = single/Phase1, 1 = Phase2)
static const uint PE_CLUSTER_SW_MAX_DRAW_ID = 0x00FFFFFFu; // 24-bit swDrawIdx+1 payload

bool PeWaveAppendSwQueue(RWByteAddressBuffer swQueue, uint capacity, bool emit, ClusterSwDraw draw)
{
    uint cappedCapacity = min(capacity, PE_CLUSTER_SW_MAX_DRAW_ID);
    uint laneSlot = WavePrefixCountBits(emit);
    uint waveCount = WaveActiveCountBits(emit);
    uint base = 0u;

    if (waveCount > 0u && WaveIsFirstLane())
    {
        swQueue.InterlockedAdd(0u, waveCount, base);
        bool overflowed = (base >= cappedCapacity) || (waveCount > cappedCapacity - base);
        uint newCount = overflowed ? cappedCapacity : (base + waveCount);
        if (overflowed)
        {
            uint dummyMin;
            swQueue.InterlockedMin(0u, cappedCapacity, dummyMin);
        }

        if (newCount > 0u)
        {
            uint gx = min(newCount, 65535u);
            uint gy = (newCount - 1u) / 65535u + 1u;
            uint dummyMax;
            swQueue.InterlockedMax(4u, gx, dummyMax);
            if (base == 0u || gy > 1u)
                swQueue.InterlockedMax(8u, gy, dummyMax);
            if (base == 0u)
                swQueue.InterlockedMax(12u, 1u, dummyMax);
        }
    }

    base = WaveReadLaneFirst(base);
    bool appended = emit && (base < cappedCapacity) && (laneSlot < cappedCapacity - base);
    if (appended)
    {
        uint slot = base + laneSlot;
        swQueue.Store4(PE_CLUSTER_SW_PAYLOAD_OFFSET + slot * 16u,
                       uint4(draw.instanceIdx, draw.firstIndex, draw.indexCount, asuint(draw.vertexOffset)));
    }

    return appended;
}
#endif

#endif // PE_CLUSTER_COMMON_HLSL
