#include "../Common/Structures.hlsl"
#include "../Common/MaterialFlags.hlsl"
#include "../Common/DeformedGeometry.hlsl"
#include "../Common/Wpo.hlsl"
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

bool IsTopLeftEdge(int2 a, int2 b)
{
    return (b.y > a.y) || (b.y == a.y && b.x < a.x);
}

// The hardware's viewport transform and vertex snapping, so both rasterizers agree on a shared edge.
int2 SnapToRasterGrid(float2 screen)
{
    return int2(round(screen * float(PE_RASTER_SUBPIXELS)));
}

// Twice the signed area of (a, b, p). Exact: ClusterEmitCS bounds a routed cluster's screen box, which keeps both
// products in 32 bits.
int EdgeFunction(int2 a, int2 b, int2 p)
{
    const int2 edge = b - a;
    const int2 offset = p - a;
    return edge.x * offset.y - edge.y * offset.x;
}

bool IsInsideEdge(int edgeValue, bool topLeft)
{
    return edgeValue < 0 || (edgeValue == 0 && topLeft);
}

groupshared uint gs_instanceIdx;
groupshared uint gs_firstIndex;
groupshared uint gs_indexCount;
groupshared int gs_vertexOffset;
groupshared uint gs_editorFlags;
groupshared int gs_clusterVertexDelta;
groupshared float3 gs_meshAabbMin;
groupshared float3 gs_meshAabbMax;
groupshared float4x4 gs_world;
groupshared float4x4 gs_vp;
groupshared float4x4 gs_finalMat;
groupshared float4 gs_wpoTime;
groupshared float4 gs_wpoParams;
groupshared uint gs_hasWpo;
groupshared float gs_dispScale;
groupshared uint gs_heightTexIdx;
groupshared uint gs_useLuminance;
groupshared uint gs_doubleSided;
groupshared uint gs_isAlphaCut;
groupshared float gs_alphaCut;
groupshared float gs_baseColorAlpha;
groupshared uint gs_baseColorTexIdx;

[numthreads(128, 1, 1)]
void mainCS(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    uint swDrawIdx = group.x + group.y * 65535u;
    uint maxSwCount = min(pc.swQueueCapacity, PE_CLUSTER_SW_MAX_DRAW_ID);
    uint swCount = min(ClusterSwQueue.Load(0u), maxSwCount);
    if (swDrawIdx >= swCount)
        return;

    if (thread.x == 0u)
    {
        uint4 raw = ClusterSwQueue.Load4(PE_CLUSTER_SW_PAYLOAD_OFFSET + swDrawIdx * 16u);
        uint instanceIdx = raw.x;
        Mesh_Constants constants = MeshConstants[instanceIdx];
        float dispScale = PeLoadDisplacementScale(constants, MaterialTable, MaterialBytes);
        bool useLum = false;
        uint heightTex = (abs(dispScale) > 1e-6f)
                             ? PeSelectHeightTextureIndex(constants, useLum)
                             : 0xFFFFFFFFu;
        bool isDeformed = (constants.editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u;
        bool hasWpo = !isDeformed &&
                      ((constants.editorFlags & PE_EDITOR_FLAG_WPO) != 0u) &&
                      (constants.wpoMode != 0u) &&
                      (abs(constants.wpoAmplitude) > 1e-6f);

        gs_instanceIdx = instanceIdx;
        gs_firstIndex = raw.y;
        gs_indexCount = raw.z;
        gs_vertexOffset = asint(raw.w);
        gs_editorFlags = constants.editorFlags;
        gs_clusterVertexDelta = constants.clusterVertexDelta;
        gs_meshAabbMin = float3(constants.aabbMinX, constants.aabbMinY, constants.aabbMinZ);
        gs_meshAabbMax = float3(constants.aabbMaxX, constants.aabbMaxY, constants.aabbMaxZ);
        gs_hasWpo = hasWpo ? 1u : 0u;
        if (hasWpo)
        {
            gs_wpoTime = PeLoadWpoTime(NodeData);
            gs_wpoParams = float4(constants.wpoAmplitude,
                                  constants.wpoFrequency,
                                  constants.wpoSpeed,
                                  asfloat(constants.wpoMode));
        }

        if (!isDeformed)
        {
            float4x4 world = PeLoadMatrix(NodeData, constants.meshDataOffset);
            float4x4 vp = PeLoadMatrix(NodeData, 0u);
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
        else if (heightTex != 0xFFFFFFFFu)
        {
            gs_vp = PeLoadMatrix(NodeData, 0u);
        }

        gs_dispScale = dispScale;
        gs_heightTexIdx = heightTex;
        gs_useLuminance = useLum ? 1u : 0u;
        gs_doubleSided = (constants.editorFlags & 2u) != 0u ? 1u : 0u;

        bool needAlphaTest = constants.renderType == 2u ||
                             constants.alphaCut > 0.0f ||
                             (constants.editorFlags & PE_EDITOR_FLAG_BASE_COLOR_HAS_ZERO_ALPHA) != 0u;
        bool hasBaseColorTex = HasTexture(constants.textureMask, TEX_BASE_COLOR_BIT) &&
                               uint(constants.meshImageIndex[0]) != 0xFFFFFFFFu;
        gs_isAlphaCut = (needAlphaTest && hasBaseColorTex) ? 1u : 0u;
        gs_alphaCut = constants.alphaCut;
        gs_baseColorAlpha = constants.baseColorAlpha;
        gs_baseColorTexIdx = uint(constants.meshImageIndex[0]);
    }

    GroupMemoryBarrierWithGroupSync();

    uint triIdx = thread.x;
    uint indexCount = gs_indexCount;
    if (triIdx * 3u + 2u >= indexCount)
        return;

    bool isAlphaCut = gs_isAlphaCut != 0u;
    float alphaCut = gs_alphaCut;
    float baseColorAlpha = gs_baseColorAlpha;
    uint baseColorTexIdx = gs_baseColorTexIdx;
    if (!isAlphaCut && (baseColorAlpha <= 0.0f || baseColorAlpha < alphaCut))
        return;

    uint instanceIdx = gs_instanceIdx;
    uint firstIndex = gs_firstIndex;
    int vertexOffset = gs_vertexOffset;
    uint editorFlags = gs_editorFlags;
    int clusterVertexDelta = gs_clusterVertexDelta;
    float dispScale = gs_dispScale;
    uint heightTexIdx = gs_heightTexIdx;
    bool useLuminance = gs_useLuminance != 0u;
    bool doubleSided = gs_doubleSided != 0u;
    bool hasWpo = gs_hasWpo != 0u;

    uint3 idx3 = GeometryBuffer.Load3((firstIndex + triIdx * 3u) * 4u);
    uint v0 = uint(int(idx3.x) + vertexOffset);
    uint v1 = uint(int(idx3.y) + vertexOffset);
    uint v2 = uint(int(idx3.z) + vertexOffset);

    precise float4 c0;
    precise float4 c1;
    precise float4 c2;
    float2 uv0 = float2(0.0f, 0.0f);
    float2 uv1 = float2(0.0f, 0.0f);
    float2 uv2 = float2(0.0f, 0.0f);
    if ((editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u)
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
            uv0 = asfloat(GeometryBuffer.Load2(pc.verticesOffset + v0 * 96u + 12u));
            uv1 = asfloat(GeometryBuffer.Load2(pc.verticesOffset + v1 * 96u + 12u));
            uv2 = asfloat(GeometryBuffer.Load2(pc.verticesOffset + v2 * 96u + 12u));
            float4 h0 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv0, 0.0f);
            float4 h1 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv1, 0.0f);
            float4 h2 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv2, 0.0f);
            dv0.position += PeSafeNormalize(dv0.normal) * PeComputeHeightOffset(h0, useLuminance, dispScale);
            dv1.position += PeSafeNormalize(dv1.normal) * PeComputeHeightOffset(h1, useLuminance, dispScale);
            dv2.position += PeSafeNormalize(dv2.normal) * PeComputeHeightOffset(h2, useLuminance, dispScale);
            c0 = mul(float4(dv0.position, 1.0f), gs_vp);
            c1 = mul(float4(dv1.position, 1.0f), gs_vp);
            c2 = mul(float4(dv2.position, 1.0f), gs_vp);
        }
        else
        {
            if (isAlphaCut)
            {
                uv0 = asfloat(GeometryBuffer.Load2(pc.positionsOffset + v0 * 52u + 12u));
                uv1 = asfloat(GeometryBuffer.Load2(pc.positionsOffset + v1 * 52u + 12u));
                uv2 = asfloat(GeometryBuffer.Load2(pc.positionsOffset + v2 * 52u + 12u));
            }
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
        if ((editorFlags & PE_EDITOR_FLAG_CLUSTER_PACKED_VERTICES) != 0u)
        {
            uint cv0 = uint(int(v0) + clusterVertexDelta);
            uint cv1 = uint(int(v1) + clusterVertexDelta);
            uint cv2 = uint(int(v2) + clusterVertexDelta);
            float3 meshAabbMin = gs_meshAabbMin;
            float3 meshAabbMax = gs_meshAabbMax;
            float dummySign = 1.0f;

            p0 = PeUnpackClusterPosition(ClusterPositions.Load2(cv0 * 8u), meshAabbMin, meshAabbMax, dummySign);
            p1 = PeUnpackClusterPosition(ClusterPositions.Load2(cv1 * 8u), meshAabbMin, meshAabbMax, dummySign);
            p2 = PeUnpackClusterPosition(ClusterPositions.Load2(cv2 * 8u), meshAabbMin, meshAabbMax, dummySign);

            if (heightTexIdx != 0xFFFFFFFFu || isAlphaCut)
            {
                uint4 a0 = ClusterAttributes.Load4(cv0 * 20u);
                uint4 a1 = ClusterAttributes.Load4(cv1 * 20u);
                uint4 a2 = ClusterAttributes.Load4(cv2 * 20u);
                uv0 = float2(asfloat(a0.z), asfloat(a0.w));
                uv1 = float2(asfloat(a1.z), asfloat(a1.w));
                uv2 = float2(asfloat(a2.z), asfloat(a2.w));

                if (heightTexIdx != 0xFFFFFFFFu)
                {
                    float4 h0 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv0, 0.0f);
                    float4 h1 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv1, 0.0f);
                    float4 h2 = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(material_sampler, uv2, 0.0f);
                    p0 += PeSafeNormalize(PeDecodeOctSnorm16(a0.x)) * PeComputeHeightOffset(h0, useLuminance, dispScale);
                    p1 += PeSafeNormalize(PeDecodeOctSnorm16(a1.x)) * PeComputeHeightOffset(h1, useLuminance, dispScale);
                    p2 += PeSafeNormalize(PeDecodeOctSnorm16(a2.x)) * PeComputeHeightOffset(h2, useLuminance, dispScale);
                }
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
            uv0 = asfloat(GeometryBuffer.Load2(o0 + 12u));
            uv1 = asfloat(GeometryBuffer.Load2(o1 + 12u));
            uv2 = asfloat(GeometryBuffer.Load2(o2 + 12u));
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
            if (isAlphaCut)
            {
                uv0 = asfloat(GeometryBuffer.Load2(pc.positionsOffset + v0 * 52u + 12u));
                uv1 = asfloat(GeometryBuffer.Load2(pc.positionsOffset + v1 * 52u + 12u));
                uv2 = asfloat(GeometryBuffer.Load2(pc.positionsOffset + v2 * 52u + 12u));
            }
        }

        if (hasWpo)
        {
            float4 wpoTime = gs_wpoTime;
            float4 wpoParams = gs_wpoParams;
            float4x4 world = gs_world;
            float4x4 vp = gs_vp;
            Mesh_Constants wpoMc = (Mesh_Constants)0;
            wpoMc.editorFlags = editorFlags;
            wpoMc.aabbMinY = gs_meshAabbMin.y;
            wpoMc.aabbMaxY = gs_meshAabbMax.y;
            wpoMc.wpoAmplitude = wpoParams.x;
            wpoMc.wpoFrequency = wpoParams.y;
            wpoMc.wpoSpeed = wpoParams.z;
            wpoMc.wpoMode = asuint(wpoParams.w);

            float3 wp0 = mul(float4(p0, 1.0f), world).xyz;
            float3 wp1 = mul(float4(p1, 1.0f), world).xyz;
            float3 wp2 = mul(float4(p2, 1.0f), world).xyz;
            wp0 += PeEvaluateWpoOffset(wp0, p0, wpoMc, wpoTime.x, wpoTime.zw);
            wp1 += PeEvaluateWpoOffset(wp1, p1, wpoMc, wpoTime.x, wpoTime.zw);
            wp2 += PeEvaluateWpoOffset(wp2, p2, wpoMc, wpoTime.x, wpoTime.zw);
            c0 = mul(float4(wp0, 1.0f), vp);
            c1 = mul(float4(wp1, 1.0f), vp);
            c2 = mul(float4(wp2, 1.0f), vp);
        }
        else
        {
            float4x4 finalMat = gs_finalMat;
            c0 = mul(float4(p0, 1.0), finalMat);
            c1 = mul(float4(p1, 1.0), finalMat);
            c2 = mul(float4(p2, 1.0), finalMat);
        }
    }
    if (c0.w <= 0.0 || c1.w <= 0.0 || c2.w <= 0.0)
        return;

    if ((c0.z <= 0.0f && c1.z <= 0.0f && c2.z <= 0.0f) ||
        (c0.z > c0.w && c1.z > c1.w && c2.z > c2.w))
        return;

    float2 viewportSize = float2(pc.viewportWidth, pc.viewportHeight);
    float2 halfViewport = viewportSize * 0.5;
    float2 screen0 = c0.xy / c0.w * halfViewport + halfViewport;
    float2 screen1 = c1.xy / c1.w * halfViewport + halfViewport;
    float2 screen2 = c2.xy / c2.w * halfViewport + halfViewport;

    // Off-screen positions may not fit the integer grid.
    if (any(max(screen0, max(screen1, screen2)) < 0.0) ||
        any(min(screen0, min(screen1, screen2)) > viewportSize))
        return;

    int2 s0 = SnapToRasterGrid(screen0);
    int2 s1 = SnapToRasterGrid(screen1);
    int2 s2 = SnapToRasterGrid(screen2);

    int area = EdgeFunction(s0, s1, s2);
    bool backFacing = area > 0;
    if (area == 0 || (backFacing && !doubleSided))
        return;

    const int halfPixel = PE_RASTER_SUBPIXELS / 2;
    int2 minSnapped = min(s0, min(s1, s2));
    int2 maxSnapped = max(s0, max(s1, s2));
    int2 firstPixel = int2(ceil(float2(minSnapped - halfPixel) / float(PE_RASTER_SUBPIXELS)));
    int2 lastPixel = int2(floor(float2(maxSnapped - halfPixel) / float(PE_RASTER_SUBPIXELS)));

    int minX = max(0, firstPixel.x);
    int maxX = min(int(pc.viewportWidth) - 1, lastPixel.x);
    int minY = max(0, firstPixel.y);
    int maxY = min(int(pc.viewportHeight) - 1, lastPixel.y);
    if (minX > maxX || minY > maxY)
        return;

    if (uint((maxX - minX + 1) * (maxY - minY + 1)) > PE_CLUSTER_SW_TRI_GUARD_AREA)
        return;

    float z0 = c0.z / c0.w;
    float z1 = c1.z / c1.w;
    float z2 = c2.z / c2.w;
    float cw0 = c0.w;
    float cw1 = c1.w;
    float cw2 = c2.w;
    if (backFacing)
    {
        int2 tmpS = s1;
        s1 = s2;
        s2 = tmpS;

        float tmpZ = z1;
        z1 = z2;
        z2 = tmpZ;

        float tmpW = cw1;
        cw1 = cw2;
        cw2 = tmpW;

        float2 tmpUv = uv1;
        uv1 = uv2;
        uv2 = tmpUv;

        area = -area;
    }

    float invArea = 1.0 / float(area);
    bool tl12 = IsTopLeftEdge(s1, s2);
    bool tl20 = IsTopLeftEdge(s2, s0);
    bool tl01 = IsTopLeftEdge(s0, s1);

    int stepX12 = (s1.y - s2.y) * PE_RASTER_SUBPIXELS;
    int stepX20 = (s2.y - s0.y) * PE_RASTER_SUBPIXELS;
    int stepX01 = (s0.y - s1.y) * PE_RASTER_SUBPIXELS;

    int stepY12 = (s2.x - s1.x) * PE_RASTER_SUBPIXELS;
    int stepY20 = (s0.x - s2.x) * PE_RASTER_SUBPIXELS;
    int stepY01 = (s1.x - s0.x) * PE_RASTER_SUBPIXELS;

    int2 firstCentre = int2(minX, minY) * PE_RASTER_SUBPIXELS + halfPixel;
    int rowE12 = EdgeFunction(s1, s2, firstCentre);
    int rowE20 = EdgeFunction(s2, s0, firstCentre);
    int rowE01 = EdgeFunction(s0, s1, firstCentre);

    float dz0 = (z0 - z2) * invArea;
    float dz1 = (z1 - z2) * invArea;

    float b0Factor = 0.0f;
    float b1Factor = 0.0f;
    float b2Factor = 0.0f;
    float dSumDx = 0.0f;
    float dSumDy = 0.0f;
    float2 dUvNumDx = float2(0.0f, 0.0f);
    float2 dUvNumDy = float2(0.0f, 0.0f);
    if (isAlphaCut)
    {
        float invW0 = 1.0f / cw0;
        float invW1 = 1.0f / cw1;
        float invW2 = 1.0f / cw2;
        b0Factor = invArea * invW0;
        b1Factor = invArea * invW1;
        b2Factor = invArea * invW2;
        float dw0Dx = stepX12 * b0Factor;
        float dw1Dx = stepX20 * b1Factor;
        float dw2Dx = stepX01 * b2Factor;
        float dw0Dy = stepY12 * b0Factor;
        float dw1Dy = stepY20 * b1Factor;
        float dw2Dy = stepY01 * b2Factor;
        dSumDx = dw0Dx + dw1Dx + dw2Dx;
        dSumDy = dw0Dy + dw1Dy + dw2Dy;
        dUvNumDx = dw0Dx * uv0 + dw1Dx * uv1 + dw2Dx * uv2;
        dUvNumDy = dw0Dy * uv0 + dw1Dy * uv1 + dw2Dy * uv2;
    }

    uint64_t basePayload = (uint64_t(pc.phaseBit | (swDrawIdx + 1u)) << 7) | uint64_t(triIdx);

    for (int y = minY; y <= maxY; ++y)
    {
        int e12 = rowE12;
        int e20 = rowE20;
        int e01 = rowE01;
        uint rowOffset = uint(y) * pc.viewportWidth;

        for (int x = minX; x <= maxX; ++x)
        {
            if (IsInsideEdge(e12, tl12) && IsInsideEdge(e20, tl20) && IsInsideEdge(e01, tl01))
            {
                float z = z2 + float(e12) * dz0 + float(e20) * dz1;
                if (z > 0.0 && z <= 1.0)
                {
                    bool alphaPass = true;
                    if (isAlphaCut)
                    {
                        float w0 = float(e12) * b0Factor;
                        float w1 = float(e20) * b1Factor;
                        float w2 = float(e01) * b2Factor;
                        float invSum = 1.0f / max(w0 + w1 + w2, 1e-12f);
                        float2 uv = (w0 * uv0 + w1 * uv1 + w2 * uv2) * invSum;
                        float2 ddxUv = (dUvNumDx - uv * dSumDx) * invSum;
                        float2 ddyUv = (dUvNumDy - uv * dSumDy) * invSum;
                        float alpha = pe_textures[NonUniformResourceIndex(baseColorTexIdx)]
                                          .SampleGrad(material_sampler, uv, ddxUv, ddyUv)
                                          .a *
                                      baseColorAlpha;
                        alphaPass = (alpha > 0.0f) && (alpha >= alphaCut);
                    }

                    if (alphaPass)
                    {
                        uint64_t packed = (uint64_t(asuint(z)) << 32) | basePayload;
                        InterlockedMax(SwVisBuffer[rowOffset + uint(x)], packed);
                    }
                }
            }

            e12 += stepX12;
            e20 += stepX20;
            e01 += stepX01;
        }

        rowE12 += stepY12;
        rowE20 += stepY20;
        rowE01 += stepY01;
    }
}
