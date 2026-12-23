#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"
#include "../Common/MaterialFlags.hlsl"
#include "../Common/DeformedGeometry.hlsl"
#include "../Common/Wpo.hlsl"
#include "../Compute/ClusterCommon.hlsl"

static const uint MAX_CLUSTER_VERTS = 128u;
static const uint MAX_CLUSTER_PRIMS = 128u;
static const uint STREAM_HASH_SIZE = 256u;
static const uint STREAM_HASH_MASK = STREAM_HASH_SIZE - 1u;

[[vk::push_constant]] PushConstants_DepthPass pc;
[[vk::binding(0, 0)]] ByteAddressBuffer data;
[[vk::binding(1, 0)]] StructuredBuffer<Mesh_Constants> constants;
[[vk::binding(2, 0)]] ByteAddressBuffer GeometryBuffer;
[[vk::binding(3, 0)]] ByteAddressBuffer ClusterPositions;
[[vk::binding(4, 0)]] ByteAddressBuffer ClusterAttributes;
[[vk::binding(5, 0)]] ByteAddressBuffer ClusterDraws;
[[vk::binding(6, 0)]] StructuredBuffer<uint> Counters;
[[vk::binding(7, 0)]] ByteAddressBuffer pe_deformed;
[[vk::binding(8, 0)]] StructuredBuffer<MaterialGpuData> MaterialTable;
[[vk::binding(9, 0)]] ByteAddressBuffer MaterialBytes;
[[vk::binding(10, 0)]] StructuredBuffer<ClusterMeshletDesc> ClusterMeshlets;
[[vk::binding(11, 0)]] StructuredBuffer<uint> ClusterMeshletVertices;
[[vk::binding(12, 0)]] StructuredBuffer<uint> ClusterMeshletTriangles;

[[vk::binding(1, 1)]] SamplerState material_sampler : register(s1, space1);
[[vk::binding(0, 2)]] Texture2D pe_textures[] : register(t0, space100);

groupshared uint gs_triCount;
groupshared uint gs_vertCount;
groupshared float4 gs_clipPos[MAX_CLUSTER_VERTS];
groupshared uint gs_triPacked[MAX_CLUSTER_PRIMS];
groupshared uint gs_uniqueVerts[MAX_CLUSTER_VERTS];
groupshared uint gs_hashKey[STREAM_HASH_SIZE];
groupshared uint gs_hashVal[STREAM_HASH_SIZE];
groupshared uint gs_editorFlags;
groupshared int gs_clusterVertexDelta;
groupshared float3 gs_aabbMin;
groupshared float3 gs_aabbMax;
groupshared float gs_alphaFactor;
groupshared float4x4 gs_world;
groupshared float4x4 gs_vp;
groupshared float4x4 gs_finalMat;
groupshared float gs_dispScale;
groupshared uint gs_heightTexIdx;
groupshared uint gs_useLuminance;
groupshared float4 gs_wpoTime;
groupshared float4 gs_wpoParams;
groupshared uint gs_hasWpo;
groupshared uint gs_needUv;

void StreamInsertHash(uint key)
{
    uint slot = (key * 0x9E3779B1u) & STREAM_HASH_MASK;
    for (uint probe = 0u; probe < STREAM_HASH_SIZE; ++probe)
    {
        uint prev = 0xFFFFFFFFu;
        InterlockedCompareExchange(gs_hashKey[slot], 0xFFFFFFFFu, key, prev);
        if (prev == 0xFFFFFFFFu || prev == key)
            return;
        slot = (slot + 1u) & STREAM_HASH_MASK;
    }
}

uint StreamLookupHash(uint key)
{
    uint slot = (key * 0x9E3779B1u) & STREAM_HASH_MASK;
    for (uint probe = 0u; probe < STREAM_HASH_SIZE; ++probe)
    {
        uint k = gs_hashKey[slot];
        if (k == key)
            return gs_hashVal[slot];
        if (k == 0xFFFFFFFFu)
            return 0xFFFFFFFFu;
        slot = (slot + 1u) & STREAM_HASH_MASK;
    }
    return 0xFFFFFFFFu;
}

float4x4 LoadMatrix(uint offset)
{
    float4x4 result;
    result[0] = asfloat(data.Load4(offset + 0u));
    result[1] = asfloat(data.Load4(offset + 16u));
    result[2] = asfloat(data.Load4(offset + 32u));
    result[3] = asfloat(data.Load4(offset + 48u));
    return result;
}

float2 SnapToRasterGrid(float2 screen)
{
    return round(screen * float(PE_RASTER_SUBPIXELS)) / float(PE_RASTER_SUBPIXELS);
}

[outputtopology("triangle")]
[numthreads(128, 1, 1)]
void mainMS(uint3 gid : SV_GroupID,
            uint gtid : SV_GroupThreadID,
            out vertices VS_OUTPUT_Position_Uv_ID verts[MAX_CLUSTER_VERTS],
            out indices uint3 tris[MAX_CLUSTER_PRIMS])
{
    const uint packedViewportSize = pc.jointsCount;
    uint counterIdx = asuint(pc.padding0);
    uint rawClusterCap = asuint(pc.padding1);
    bool streamingMode = (rawClusterCap & 0x80000000u) != 0u;
    uint clusterCap = rawClusterCap & 0x7FFFFFFFu;
    uint positionsOffset = asuint(pc.padding2);
    uint clusterSlot = gid.y * 65535u + gid.x;
    uint activeCount = min(Counters[counterIdx], clusterCap);

    uint outVertCount = 0u;
    uint outTriCount = 0u;
    uint instanceIdx = 0u;
    uint globalVertId = 0u;
    float2 vertUv = float2(0.0f, 0.0f);
    float4 vertClipPos = float4(0.0f, 0.0f, 0.0f, 1.0f);

    if (clusterSlot < activeCount)
    {
        uint4 d0 = ClusterDraws.Load4(clusterSlot * 20u);
        uint firstInstance = ClusterDraws.Load(clusterSlot * 20u + 16u);
        uint instanceCount = d0.y;
        int vertexOffset = asint(d0.w);

        uint vertCount = 0u;
        uint triCount = 0u;
        uint vertOffset = 0u;
        uint triOffset = 0u;
        uint firstIndex = d0.z;
        uint3 streamTriVerts = uint3(0u, 0u, 0u);
        bool validCluster = false;

        if (streamingMode)
        {
            uint indexCount = d0.x;
            triCount = min(indexCount / 3u, MAX_CLUSTER_PRIMS);
            validCluster = (instanceCount > 0u) && (triCount > 0u);
        }
        else
        {
            uint clusterIdx = ClusterDraws.Load(clusterCap * 20u + clusterSlot * 4u);
            ClusterMeshletDesc meshlet = ClusterMeshlets[clusterIdx];
            vertCount = meshlet.vertCount;
            triCount = meshlet.triCount;
            vertOffset = meshlet.vertOffset;
            triOffset = meshlet.triOffset;
            validCluster = (instanceCount > 0u) &&
                           (vertCount > 0u) &&
                           (vertCount <= MAX_CLUSTER_VERTS) &&
                           (triCount > 0u) &&
                           (triCount <= MAX_CLUSTER_PRIMS);
        }

        if (validCluster)
        {
            if (gtid == 0u)
            {
                gs_triCount = 0u;
                gs_vertCount = 0u;

                Mesh_Constants mc = constants[firstInstance];
                float dispScale = PeLoadDisplacementScale(mc, MaterialTable, MaterialBytes);
                bool useLuminance = false;
                uint heightTexIdx = (abs(dispScale) > 1e-6f)
                                        ? PeSelectHeightTextureIndex(mc, useLuminance)
                                        : 0xFFFFFFFFu;
                bool isDeformed = (mc.editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u;
                bool hasWpo = !isDeformed &&
                              ((mc.editorFlags & PE_EDITOR_FLAG_WPO) != 0u) &&
                              (mc.wpoMode != 0u) &&
                              (abs(mc.wpoAmplitude) > 1e-6f);
                bool needUv = (mc.alphaCut > 0.0f) ||
                              (mc.renderType == 2u) ||
                              ((mc.editorFlags & PE_EDITOR_FLAG_BASE_COLOR_HAS_ZERO_ALPHA) != 0u) ||
                              (heightTexIdx != 0xFFFFFFFFu) ||
                              isDeformed;
#ifdef OPENPBR_ACTIVE
                needUv = needUv || PeUsesGeneratedMask(mc);
#endif

                gs_editorFlags = mc.editorFlags;
                gs_clusterVertexDelta = mc.clusterVertexDelta;
                gs_aabbMin = float3(mc.aabbMinX, mc.aabbMinY, mc.aabbMinZ);
                gs_aabbMax = float3(mc.aabbMaxX, mc.aabbMaxY, mc.aabbMaxZ);
                gs_alphaFactor = mc.baseColorAlpha;
                gs_dispScale = dispScale;
                gs_heightTexIdx = heightTexIdx;
                gs_useLuminance = useLuminance ? 1u : 0u;
                gs_hasWpo = hasWpo ? 1u : 0u;
                gs_needUv = needUv ? 1u : 0u;

                if (hasWpo)
                {
                    gs_wpoTime = PeLoadWpoTime(data);
                    gs_wpoParams = float4(mc.wpoAmplitude,
                                          mc.wpoFrequency,
                                          mc.wpoSpeed,
                                          asfloat(mc.wpoMode));
                }

                if (!isDeformed)
                {
                    float4x4 world = LoadMatrix(mc.meshDataOffset);
                    float4x4 vp = LoadMatrix(0u);
                    if (hasWpo)
                    {
                        gs_world = world;
                        gs_vp = vp;
                    }
                    else
                    {
                        gs_finalMat = mul(world, vp);
                    }
                }
                else if (heightTexIdx != 0xFFFFFFFFu)
                {
                    gs_vp = LoadMatrix(0u);
                }
            }

            if (streamingMode)
            {
                gs_hashKey[gtid] = 0xFFFFFFFFu;
                gs_hashKey[gtid + 128u] = 0xFFFFFFFFu;

                GroupMemoryBarrierWithGroupSync();

                if (gtid < triCount)
                {
                    streamTriVerts = GeometryBuffer.Load3((firstIndex + gtid * 3u) * 4u);
                    StreamInsertHash(streamTriVerts.x);
                    StreamInsertHash(streamTriVerts.y);
                    StreamInsertHash(streamTriVerts.z);
                }

                GroupMemoryBarrierWithGroupSync();

                [unroll]
                for (uint k = 0u; k < 2u; ++k)
                {
                    uint s = gtid + k * 128u;
                    uint key = gs_hashKey[s];
                    if (key != 0xFFFFFFFFu)
                    {
                        uint localId = 0u;
                        InterlockedAdd(gs_vertCount, 1u, localId);
                        gs_hashVal[s] = (localId < MAX_CLUSTER_VERTS) ? localId : 0xFFFFFFFFu;
                        if (localId < MAX_CLUSTER_VERTS)
                            gs_uniqueVerts[localId] = key;
                    }
                }

                GroupMemoryBarrierWithGroupSync();

                vertCount = min(gs_vertCount, MAX_CLUSTER_VERTS);
            }
            else
            {
                GroupMemoryBarrierWithGroupSync();
            }

            instanceIdx = firstInstance;

            if (gtid < vertCount)
            {
                uint editorFlags = gs_editorFlags;
                uint heightTexIdx = gs_heightTexIdx;
                bool useLuminance = gs_useLuminance != 0u;
                float dispScale = gs_dispScale;
                bool needUv = gs_needUv != 0u;
                uint localVert = streamingMode ? gs_uniqueVerts[gtid] : ClusterMeshletVertices[vertOffset + gtid];
                globalVertId = uint(int(localVert) + vertexOffset);
                precise float4 clipPos = float4(0.0f, 0.0f, 0.0f, 0.0f);

                if ((editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u)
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
                            clipPos = mul(float4(dv.position, 1.0f), gs_vp);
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
                    if ((editorFlags & PE_EDITOR_FLAG_CLUSTER_PACKED_VERTICES) != 0u)
                    {
                        uint cv = uint(int(globalVertId) + gs_clusterVertexDelta);
                        float dummySign = 1.0f;
                        localPos = PeUnpackClusterPosition(ClusterPositions.Load2(cv * 8u),
                                                           gs_aabbMin,
                                                           gs_aabbMax,
                                                           dummySign);
                        if (needUv)
                        {
                            uint4 attr0 = ClusterAttributes.Load4(cv * 20u);
                            vertUv = float2(asfloat(attr0.z), asfloat(attr0.w));
                            if (heightTexIdx != 0xFFFFFFFFu)
                                localNormal = PeDecodeOctSnorm16(attr0.x);
                        }
                    }
                    else if (heightTexIdx != 0xFFFFFFFFu)
                    {
                        uint vo = asuint(pc.cutawayParams.w) + globalVertId * 96u;
                        localPos = asfloat(GeometryBuffer.Load3(vo + 0u));
                        vertUv = asfloat(GeometryBuffer.Load2(vo + 12u));
                        localNormal = asfloat(GeometryBuffer.Load3(vo + 20u));
                    }
                    else
                    {
                        localPos = asfloat(GeometryBuffer.Load3(positionsOffset + globalVertId * 52u));
                        if (needUv)
                            vertUv = asfloat(GeometryBuffer.Load2(positionsOffset + globalVertId * 52u + 12u));
                    }

                    if (heightTexIdx != 0xFFFFFFFFu)
                    {
                        float4 hSample = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(
                            material_sampler, vertUv, 0.0f);
                        localPos += PeSafeNormalize(localNormal) *
                                    PeComputeHeightOffset(hSample, useLuminance, dispScale);
                    }

                    if (gs_hasWpo != 0u)
                    {
                        float4 wpoTime = gs_wpoTime;
                        float4 wpoParams = gs_wpoParams;
                        Mesh_Constants wpoMc = (Mesh_Constants)0;
                        wpoMc.editorFlags = editorFlags;
                        wpoMc.aabbMinY = gs_aabbMin.y;
                        wpoMc.aabbMaxY = gs_aabbMax.y;
                        wpoMc.wpoAmplitude = wpoParams.x;
                        wpoMc.wpoFrequency = wpoParams.y;
                        wpoMc.wpoSpeed = wpoParams.z;
                        wpoMc.wpoMode = asuint(wpoParams.w);

                        float3 wp = mul(float4(localPos, 1.0f), gs_world).xyz;
                        wp += PeEvaluateWpoOffset(wp, localPos, wpoMc, wpoTime.x, wpoTime.zw);
                        clipPos = mul(float4(wp, 1.0f), gs_vp);
                    }
                    else
                    {
                        clipPos = mul(float4(localPos, 1.0f), gs_finalMat);
                    }
                }

                vertClipPos = clipPos;
                gs_clipPos[gtid] = clipPos;
            }

            GroupMemoryBarrierWithGroupSync();

            uint packedTri = 0u;
            bool keep = gtid < triCount;
            if (keep)
            {
                uint i0 = 0u;
                uint i1 = 0u;
                uint i2 = 0u;

                if (streamingMode)
                {
                    i0 = StreamLookupHash(streamTriVerts.x);
                    i1 = StreamLookupHash(streamTriVerts.y);
                    i2 = StreamLookupHash(streamTriVerts.z);
                    packedTri = i0 | (i1 << 8u) | (i2 << 16u);
                }
                else
                {
                    packedTri = ClusterMeshletTriangles[triOffset + gtid];
                    i0 = packedTri & 0xFFu;
                    i1 = (packedTri >> 8u) & 0xFFu;
                    i2 = (packedTri >> 16u) & 0xFFu;
                }

                if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount ||
                    i0 == i1 || i1 == i2 || i0 == i2)
                {
                    keep = false;
                }
                else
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
                        // Cull what the rasterizer sees: a sliver's winding and pixels are decided after vertex snapping.
                        const float2 halfViewport = 0.5f * float2(packedViewportSize & 0xFFFFu, packedViewportSize >> 16u);
                        const float2 s0 = SnapToRasterGrid(c0.xy / c0.w * halfViewport + halfViewport);
                        const float2 s1 = SnapToRasterGrid(c1.xy / c1.w * halfViewport + halfViewport);
                        const float2 s2 = SnapToRasterGrid(c2.xy / c2.w * halfViewport + halfViewport);

                        const bool doubleSided = (counterIdx == 11u);
                        const float area = (s1.x - s0.x) * (s2.y - s0.y) - (s1.y - s0.y) * (s2.x - s0.x);
                        if (area == 0.0f || (area > 0.0f && !doubleSided))
                            keep = false;

                        // One grid step of slack: the hardware may round a tie the other way.
                        const float snapSlack = 1.0f / float(PE_RASTER_SUBPIXELS);
                        const float2 firstCentre = ceil(min(s0, min(s1, s2)) - 0.5f - snapSlack);
                        const float2 lastCentre = floor(max(s0, max(s1, s2)) - 0.5f + snapSlack);
                        if (any(firstCentre > lastCentre))
                            keep = false;
                    }
                }
            }

            uint waveCount = WaveActiveCountBits(keep);
            uint laneSlot = WavePrefixCountBits(keep);
            uint waveBase = 0u;

            if (waveCount > 0u && WaveIsFirstLane())
                InterlockedAdd(gs_triCount, waveCount, waveBase);

            waveBase = WaveReadLaneFirst(waveBase);
            if (keep)
                gs_triPacked[waveBase + laneSlot] = packedTri;

            GroupMemoryBarrierWithGroupSync();

            outTriCount = min(gs_triCount, MAX_CLUSTER_PRIMS);
            outVertCount = (outTriCount > 0u) ? vertCount : 0u;
        }
    }

    SetMeshOutputCounts(outVertCount, outTriCount);

    if (gtid < outVertCount)
    {
        VS_OUTPUT_Position_Uv_ID vOut;
        vOut.uv = vertUv;
        vOut.alphaFactor = gs_alphaFactor;
        vOut.id = instanceIdx;
        vOut.nextUv = vertUv;
        vOut.spriteBlend = 0.0f;
        vOut.vertexId = globalVertId;
        vOut.visEligible = 1u;
        vOut.position = ApplyViewportYConvention(vertClipPos);
        verts[gtid] = vOut;
    }

    if (gtid < outTriCount)
    {
        uint outPacked = gs_triPacked[gtid];
        tris[gtid] = uint3(outPacked & 0xFFu,
                           (outPacked >> 8u) & 0xFFu,
                           (outPacked >> 16u) & 0xFFu);
    }
}
