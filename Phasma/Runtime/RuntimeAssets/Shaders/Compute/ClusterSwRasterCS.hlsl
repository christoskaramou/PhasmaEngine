#include "../Common/Structures.hlsl"
#include "../Common/MaterialFlags.hlsl"
#include "../Common/DeformedGeometry.hlsl"
#include "ClusterCommon.hlsl"

[[vk::binding(0, 0)]] ByteAddressBuffer GeometryBuffer;
[[vk::binding(1, 0)]] ByteAddressBuffer NodeData;
[[vk::binding(2, 0)]] StructuredBuffer<Mesh_Constants> MeshConstants;
[[vk::binding(3, 0)]] ByteAddressBuffer ClusterSwQueue;
[[vk::binding(4, 0)]] RWStructuredBuffer<uint64_t> SwVisBuffer;
[[vk::binding(5, 0)]] ByteAddressBuffer ClusterPositions;
[[vk::binding(6, 0)]] ByteAddressBuffer pe_deformed;
[[vk::binding(7, 0)]] ByteAddressBuffer ClusterAttributes;
[[vk::binding(8, 0)]] StructuredBuffer<MaterialGpuData> MaterialTable;
[[vk::binding(9, 0)]] ByteAddressBuffer MaterialBytes;
[[vk::binding(10, 0)]] SamplerState material_sampler;

[[vk::binding(0, 1)]] Texture2D pe_textures[] : register(t0, space100);

struct PushConstants_ClusterSwRaster
{
    uint positionsOffset;
    uint viewportWidth;
    uint viewportHeight;
    uint swQueueCapacity;
    uint phaseBit;
    uint verticesOffset;
};
[[vk::push_constant]] PushConstants_ClusterSwRaster pc;

bool IsTopLeftEdge(float2 a, float2 b)
{
    return (b.y > a.y) || (b.y == a.y && b.x < a.x);
}

[numthreads(128, 1, 1)]
void mainCS(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    uint swDrawIdx = group.x + group.y * 65535u;
    uint maxSwCount = min(pc.swQueueCapacity, PE_CLUSTER_SW_MAX_DRAW_ID);
    uint swCount = min(ClusterSwQueue.Load(0u), maxSwCount);
    if (swDrawIdx >= swCount)
        return;

    uint4 raw = ClusterSwQueue.Load4(PE_CLUSTER_SW_PAYLOAD_OFFSET + swDrawIdx * 16u);
    uint instanceIdx = raw.x;
    uint firstIndex = raw.y;
    uint indexCount = raw.z;
    int vertexOffset = asint(raw.w);

    uint triIdx = thread.x;
    if (triIdx * 3u + 2u >= indexCount)
        return;

    uint3 idx3 = GeometryBuffer.Load3((firstIndex + triIdx * 3u) * 4u);
    uint v0 = uint(int(idx3.x) + vertexOffset);
    uint v1 = uint(int(idx3.y) + vertexOffset);
    uint v2 = uint(int(idx3.z) + vertexOffset);

    Mesh_Constants constants = MeshConstants[instanceIdx];
    float4x4 world = PeLoadMatrix(NodeData, constants.meshDataOffset);
    float4x4 vp = PeLoadMatrix(NodeData, 0u);

    float dispScale = PeLoadDisplacementScale(constants, MaterialTable, MaterialBytes);
    bool useLuminance = false;
    uint heightTexIdx = (abs(dispScale) > 1e-6f) ? PeSelectHeightTextureIndex(constants, useLuminance) : 0xFFFFFFFFu;

    precise float4 c0;
    precise float4 c1;
    precise float4 c2;
    if ((constants.editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u)
    {
        PeDeformedVertex dv0;
        PeDeformedVertex dv1;
        PeDeformedVertex dv2;
        bool ok0 = PeLoadDeformedVertex(pe_deformed, instanceIdx, v0, dv0);
        bool ok1 = PeLoadDeformedVertex(pe_deformed, instanceIdx, v1, dv1);
        bool ok2 = PeLoadDeformedVertex(pe_deformed, instanceIdx, v2, dv2);
        if (!ok0 || !ok1 || !ok2)
            return;

        if (heightTexIdx != 0xFFFFFFFFu)
        {
            float2 uv0 = asfloat(GeometryBuffer.Load2(pc.verticesOffset + v0 * 96u + 12u));
            float2 uv1 = asfloat(GeometryBuffer.Load2(pc.verticesOffset + v1 * 96u + 12u));
            float2 uv2 = asfloat(GeometryBuffer.Load2(pc.verticesOffset + v2 * 96u + 12u));
            float4 h0 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv0, 0.0f);
            float4 h1 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv1, 0.0f);
            float4 h2 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv2, 0.0f);
            dv0.position += PeSafeNormalize(dv0.normal) * PeComputeHeightOffset(h0, useLuminance, dispScale);
            dv1.position += PeSafeNormalize(dv1.normal) * PeComputeHeightOffset(h1, useLuminance, dispScale);
            dv2.position += PeSafeNormalize(dv2.normal) * PeComputeHeightOffset(h2, useLuminance, dispScale);
            c0 = mul(float4(dv0.position, 1.0f), vp);
            c1 = mul(float4(dv1.position, 1.0f), vp);
            c2 = mul(float4(dv2.position, 1.0f), vp);
        }
        else
        {
            c0 = dv0.clip;
            c1 = dv1.clip;
            c2 = dv2.clip;
        }
    }
    else
    {
        float3 p0;
        float3 p1;
        float3 p2;
        if ((constants.editorFlags & PE_EDITOR_FLAG_CLUSTER_PACKED_VERTICES) != 0u)
        {
            float3 meshAabbMin = float3(constants.aabbMinX, constants.aabbMinY, constants.aabbMinZ);
            float3 meshAabbMax = float3(constants.aabbMaxX, constants.aabbMaxY, constants.aabbMaxZ);
            uint cv0 = uint(int(v0) + constants.clusterVertexDelta);
            uint cv1 = uint(int(v1) + constants.clusterVertexDelta);
            uint cv2 = uint(int(v2) + constants.clusterVertexDelta);
            float dummySign = 1.0f;

            p0 = PeUnpackClusterPosition(ClusterPositions.Load2(cv0 * 8u), meshAabbMin, meshAabbMax, dummySign);
            p1 = PeUnpackClusterPosition(ClusterPositions.Load2(cv1 * 8u), meshAabbMin, meshAabbMax, dummySign);
            p2 = PeUnpackClusterPosition(ClusterPositions.Load2(cv2 * 8u), meshAabbMin, meshAabbMax, dummySign);

            if (heightTexIdx != 0xFFFFFFFFu)
            {
                uint4 a0 = ClusterAttributes.Load4(cv0 * 20u);
                uint4 a1 = ClusterAttributes.Load4(cv1 * 20u);
                uint4 a2 = ClusterAttributes.Load4(cv2 * 20u);
                float2 uv0 = float2(asfloat(a0.z), asfloat(a0.w));
                float2 uv1 = float2(asfloat(a1.z), asfloat(a1.w));
                float2 uv2 = float2(asfloat(a2.z), asfloat(a2.w));
                float4 h0 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv0, 0.0f);
                float4 h1 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv1, 0.0f);
                float4 h2 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv2, 0.0f);
                p0 += PeSafeNormalize(PeDecodeOctSnorm16(a0.x)) * PeComputeHeightOffset(h0, useLuminance, dispScale);
                p1 += PeSafeNormalize(PeDecodeOctSnorm16(a1.x)) * PeComputeHeightOffset(h1, useLuminance, dispScale);
                p2 += PeSafeNormalize(PeDecodeOctSnorm16(a2.x)) * PeComputeHeightOffset(h2, useLuminance, dispScale);
            }
        }
        else if (heightTexIdx != 0xFFFFFFFFu)
        {
            uint o0 = pc.verticesOffset + v0 * 96u;
            uint o1 = pc.verticesOffset + v1 * 96u;
            uint o2 = pc.verticesOffset + v2 * 96u;
            p0 = asfloat(GeometryBuffer.Load3(o0 + 0u));
            p1 = asfloat(GeometryBuffer.Load3(o1 + 0u));
            p2 = asfloat(GeometryBuffer.Load3(o2 + 0u));
            float2 uv0 = asfloat(GeometryBuffer.Load2(o0 + 12u));
            float2 uv1 = asfloat(GeometryBuffer.Load2(o1 + 12u));
            float2 uv2 = asfloat(GeometryBuffer.Load2(o2 + 12u));
            float3 n0 = asfloat(GeometryBuffer.Load3(o0 + 20u));
            float3 n1 = asfloat(GeometryBuffer.Load3(o1 + 20u));
            float3 n2 = asfloat(GeometryBuffer.Load3(o2 + 20u));
            float4 h0 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv0, 0.0f);
            float4 h1 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv1, 0.0f);
            float4 h2 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv2, 0.0f);
            p0 += PeSafeNormalize(n0) * PeComputeHeightOffset(h0, useLuminance, dispScale);
            p1 += PeSafeNormalize(n1) * PeComputeHeightOffset(h1, useLuminance, dispScale);
            p2 += PeSafeNormalize(n2) * PeComputeHeightOffset(h2, useLuminance, dispScale);
        }
        else
        {
            p0 = asfloat(GeometryBuffer.Load3(pc.positionsOffset + v0 * 52u));
            p1 = asfloat(GeometryBuffer.Load3(pc.positionsOffset + v1 * 52u));
            p2 = asfloat(GeometryBuffer.Load3(pc.positionsOffset + v2 * 52u));
        }

        float4x4 finalMat = mul(world, vp);
        c0 = mul(float4(p0, 1.0), finalMat);
        c1 = mul(float4(p1, 1.0), finalMat);
        c2 = mul(float4(p2, 1.0), finalMat);
    }
    if (c0.w <= 0.0 || c1.w <= 0.0 || c2.w <= 0.0)
        return;

    float2 viewportSize = float2(pc.viewportWidth, pc.viewportHeight);
    float2 s0 = (c0.xy / c0.w * 0.5 + 0.5) * viewportSize;
    float2 s1 = (c1.xy / c1.w * 0.5 + 0.5) * viewportSize;
    float2 s2 = (c2.xy / c2.w * 0.5 + 0.5) * viewportSize;
    float z0 = c0.z / c0.w;
    float z1 = c1.z / c1.w;
    float z2 = c2.z / c2.w;

    float area = (s1.x - s0.x) * (s2.y - s0.y) - (s1.y - s0.y) * (s2.x - s0.x);
    bool doubleSided = (constants.editorFlags & 2u) != 0u;
    if (!doubleSided)
    {
        if (area >= 0.0 || abs(area) < 1e-6)
            return;
    }
    else
    {
        if (abs(area) < 1e-6)
            return;

        if (area > 0.0)
        {
            float2 tmpS = s1;
            s1 = s2;
            s2 = tmpS;

            float tmpZ = z1;
            z1 = z2;
            z2 = tmpZ;

            area = -area;
        }
    }

    float minSx = min(s0.x, min(s1.x, s2.x));
    float maxSx = max(s0.x, max(s1.x, s2.x));
    float minSy = min(s0.y, min(s1.y, s2.y));
    float maxSy = max(s0.y, max(s1.y, s2.y));

    int minX = max(0, int(ceil(minSx - 0.5)));
    int maxX = min(int(pc.viewportWidth) - 1, int(floor(maxSx - 0.5)));
    int minY = max(0, int(ceil(minSy - 0.5)));
    int maxY = min(int(pc.viewportHeight) - 1, int(floor(maxSy - 0.5)));
    if (minX > maxX || minY > maxY)
        return;

    if ((maxX - minX + 1) * (maxY - minY + 1) > 4624)
        return;

    float invArea = 1.0 / area;
    bool tl12 = IsTopLeftEdge(s1, s2);
    bool tl20 = IsTopLeftEdge(s2, s0);
    bool tl01 = IsTopLeftEdge(s0, s1);

    for (int y = minY; y <= maxY; ++y)
    {
        for (int x = minX; x <= maxX; ++x)
        {
            float2 p = float2(float(x) + 0.5, float(y) + 0.5);

            float e12 = (s2.x - s1.x) * (p.y - s1.y) - (s2.y - s1.y) * (p.x - s1.x);
            if (!(e12 < 0.0 || (e12 == 0.0 && tl12)))
                continue;

            float e20 = (s0.x - s2.x) * (p.y - s2.y) - (s0.y - s2.y) * (p.x - s2.x);
            if (!(e20 < 0.0 || (e20 == 0.0 && tl20)))
                continue;

            float e01 = (s1.x - s0.x) * (p.y - s0.y) - (s1.y - s0.y) * (p.x - s0.x);
            if (!(e01 < 0.0 || (e01 == 0.0 && tl01)))
                continue;

            float w0 = e12 * invArea;
            float w1 = e20 * invArea;
            float w2 = 1.0 - w0 - w1;
            float z = w0 * z0 + w1 * z1 + w2 * z2;

            if (z > 0.0 && z <= 1.0)
            {
                uint drawPayload = pc.phaseBit | (swDrawIdx + 1u);
                uint64_t packed = (uint64_t(asuint(z)) << 32) | (uint64_t(drawPayload) << 7) | uint64_t(triIdx);
                InterlockedMax(SwVisBuffer[uint(y) * pc.viewportWidth + uint(x)], packed);
            }
        }
    }
}
