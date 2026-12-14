#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"
#include "../Common/MaterialFlags.hlsl"
#include "../Common/DeformedGeometry.hlsl"
#include "../Common/Wpo.hlsl"
#include "../Compute/ClusterCommon.hlsl"

#ifdef CLUSTER_DEBUG_VIEW
struct ClusterPageRefGPU
{
    uint myPageId;
    uint refinedPageId;
};
#endif

[[vk::binding(0, 0)]] Texture2D<uint4> pe_visibility;
[[vk::binding(1, 0)]] ByteAddressBuffer pe_geometry;
[[vk::binding(2, 0)]] ByteAddressBuffer pe_frameData;
[[vk::binding(3, 0)]] StructuredBuffer<Mesh_Constants> pe_constants;
[[vk::binding(4, 0)]] StructuredBuffer<MaterialGpuData> pe_materialTable;
[[vk::binding(5, 0)]] ByteAddressBuffer pe_materialBytes;
#ifdef CLUSTER_DEBUG_VIEW
[[vk::binding(6, 0)]] ByteAddressBuffer pe_swVisBuffer;
[[vk::binding(7, 0)]] ByteAddressBuffer pe_swQueue;
[[vk::binding(8, 0)]] StructuredBuffer<ClusterBvhNode> pe_bvhNodes;
[[vk::binding(9, 0)]] StructuredBuffer<GeometryCluster> pe_clusters;
[[vk::binding(10, 0)]] StructuredBuffer<ClusterPageRefGPU> pe_pageRefs;
[[vk::binding(11, 0)]] StructuredBuffer<uint> pe_pageTable;
#endif
[[vk::binding(12, 0)]] ByteAddressBuffer pe_clusterPositions;
[[vk::binding(13, 0)]] ByteAddressBuffer pe_clusterAttributes;
#ifdef CLUSTER_DEBUG_VIEW
[[vk::binding(14, 0)]] ByteAddressBuffer pe_swQueueB;
#endif
[[vk::binding(15, 0)]] ByteAddressBuffer pe_deformed;

[[vk::binding(0, 1)]] SamplerState material_sampler;

[[vk::binding(0, 2)]] Texture2D pe_textures[] : register(t0, space100);

struct PushConstants_ClusterVisResolve
{
    float2 projJitter;
    float2 prevProjJitter;
    uint verticesOffset;
    uint flags; // bit 0 = linearColor, bit 1 = openpbrActive, bits 2..4 = debugMode (0..5), bit 5 = streamingEnabled
    uint width;
    uint height;
    uint swQueueCapacity;
    uint pagePoolIndexBase;
    uint pageCount;
    float errorThresholdPx;
};
[[vk::push_constant]] PushConstants_ClusterVisResolve pc;

struct VisVertex
{
    float3 position;
    float2 uv;
    float2 nextUv;
    float spriteBlend;
    float3 normal;
    float4 tangent;
    float4 color;
    uint colorPacked;
};

float4x4 LoadFrameMatrix(uint offset)
{
    float4x4 m;
    m[0] = asfloat(pe_frameData.Load4(offset + 0u));
    m[1] = asfloat(pe_frameData.Load4(offset + 16u));
    m[2] = asfloat(pe_frameData.Load4(offset + 32u));
    m[3] = asfloat(pe_frameData.Load4(offset + 48u));
    return m;
}

float4x4 LoadFrameMatrixUniform(uint offset)
{
    uint uOffset = WaveReadLaneFirst(offset);
    float4x4 m;
    m[0] = WaveReadLaneFirst(asfloat(pe_frameData.Load4(uOffset + 0u)));
    m[1] = WaveReadLaneFirst(asfloat(pe_frameData.Load4(uOffset + 16u)));
    m[2] = WaveReadLaneFirst(asfloat(pe_frameData.Load4(uOffset + 32u)));
    m[3] = WaveReadLaneFirst(asfloat(pe_frameData.Load4(uOffset + 48u)));
    return m;
}

Mesh_Constants LoadMeshConstants(uint id, bool isUniform)
{
    if (isUniform)
        return pe_constants[WaveReadLaneFirst(id)];

    return pe_constants[id];
}

float3x3 RemoveScale3x3Uniform(float3x3 m)
{
    float3 r0 = WaveReadLaneFirst(normalize(m[0]));
    float3 r1 = WaveReadLaneFirst(normalize(m[1]));
    float3 r2 = WaveReadLaneFirst(normalize(m[2]));
    return float3x3(r0, r1, r2);
}

VisVertex LoadVisVertex(uint vertexIndex, Mesh_Constants mc, bool needTangent)
{
    if ((mc.editorFlags & PE_EDITOR_FLAG_CLUSTER_PACKED_VERTICES) != 0u)
    {
        uint cv = uint(int(vertexIndex) + mc.clusterVertexDelta);
        float3 aabbMin = float3(mc.aabbMinX, mc.aabbMinY, mc.aabbMinZ);
        float3 aabbMax = float3(mc.aabbMaxX, mc.aabbMaxY, mc.aabbMaxZ);
        float tangentSign = 1.0f;

        VisVertex v = (VisVertex)0;
        v.position = PeUnpackClusterPosition(pe_clusterPositions.Load2(cv * 8u), aabbMin, aabbMax, tangentSign);

        uint ao = cv * 20u;
        uint4 attr0 = pe_clusterAttributes.Load4(ao);
        v.normal = PeDecodeOctSnorm16(attr0.x);
        v.tangent = needTangent
                        ? float4(PeDecodeOctSnorm16(attr0.y), tangentSign)
                        : float4(0.0f, 0.0f, 0.0f, 1.0f);
        v.uv = float2(asfloat(attr0.z), asfloat(attr0.w));
        v.nextUv = v.uv;
        v.colorPacked = pe_clusterAttributes.Load(ao + 16u);
        return v;
    }

    uint o = pc.verticesOffset + vertexIndex * 96u;
    VisVertex v = (VisVertex)0;
    v.position = asfloat(pe_geometry.Load3(o + 0u));
    v.uv = asfloat(pe_geometry.Load2(o + 12u));
    v.normal = asfloat(pe_geometry.Load3(o + 20u));
    v.tangent = needTangent ? asfloat(pe_geometry.Load4(o + 32u)) : float4(0.0f, 0.0f, 0.0f, 1.0f);
    v.color = asfloat(pe_geometry.Load4(o + 48u));

    uint4 joints = pe_geometry.Load4(o + 64u);
    bool sprite = joints.w == SPRITE_FRAME_BLEND_MARKER;
    v.nextUv = sprite ? asfloat(joints.xy) : v.uv;
    v.spriteBlend = sprite ? saturate(asfloat(joints.z)) : 0.0f;
    return v;
}

MaterialGpuData LoadMaterialFromBytes(uint byteOffset)
{
    MaterialGpuData m;
    m.baseColorFactor = asfloat(pe_materialBytes.Load4(byteOffset));
    m.emissiveTransmission = asfloat(pe_materialBytes.Load4(byteOffset + 16u));
    m.pbrParams = asfloat(pe_materialBytes.Load4(byteOffset + 32u));
    m.transmissionVolume = asfloat(pe_materialBytes.Load4(byteOffset + 48u));
    m.attenuationColor = asfloat(pe_materialBytes.Load4(byteOffset + 64u));
    m.shadowTransmittance = asfloat(pe_materialBytes.Load4(byteOffset + 80u));
    return m;
}

MaterialGpuData LoadMaterial(Mesh_Constants mc, bool isUniform)
{
    if (isUniform)
    {
        MaterialGpuData uMat;
        if (mc.materialByteOffset != 0xFFFFFFFFu)
            uMat = LoadMaterialFromBytes(WaveReadLaneFirst(mc.materialByteOffset));
        else
            uMat = pe_materialTable[WaveReadLaneFirst(mc.materialId)];

        uMat.baseColorFactor = WaveReadLaneFirst(uMat.baseColorFactor);
        uMat.emissiveTransmission = WaveReadLaneFirst(uMat.emissiveTransmission);
        uMat.pbrParams = WaveReadLaneFirst(uMat.pbrParams);
        uMat.transmissionVolume = WaveReadLaneFirst(uMat.transmissionVolume);
        uMat.attenuationColor = WaveReadLaneFirst(uMat.attenuationColor);
        uMat.shadowTransmittance = WaveReadLaneFirst(uMat.shadowTransmittance);
        return uMat;
    }

    if (mc.materialByteOffset != 0xFFFFFFFFu)
        return LoadMaterialFromBytes(mc.materialByteOffset);

    return pe_materialTable[mc.materialId];
}

void ProjectClusterVertices(Mesh_Constants mc,
                            bool isUniform,
                            float3 p0,
                            float3 p1,
                            float3 p2,
                            out precise float4 c0,
                            out precise float4 c1,
                            out precise float4 c2,
                            out float3x3 worldRotation)
{
    if (isUniform)
    {
        float4x4 world = LoadFrameMatrixUniform(mc.meshDataOffset);
        float4x4 vp = LoadFrameMatrixUniform(0u);
        worldRotation = RemoveScale3x3Uniform((float3x3)world);

        if ((mc.editorFlags & PE_EDITOR_FLAG_WPO) != 0u)
        {
            float4 wpoTime = PeLoadWpoTime(pe_frameData);
            float3 wp0 = mul(float4(p0, 1.0f), world).xyz;
            float3 wp1 = mul(float4(p1, 1.0f), world).xyz;
            float3 wp2 = mul(float4(p2, 1.0f), world).xyz;
            wp0 += PeEvaluateWpoOffset(wp0, p0, mc, wpoTime.x, wpoTime.zw);
            wp1 += PeEvaluateWpoOffset(wp1, p1, mc, wpoTime.x, wpoTime.zw);
            wp2 += PeEvaluateWpoOffset(wp2, p2, mc, wpoTime.x, wpoTime.zw);
            c0 = mul(float4(wp0, 1.0f), vp);
            c1 = mul(float4(wp1, 1.0f), vp);
            c2 = mul(float4(wp2, 1.0f), vp);
            return;
        }

        float4x4 mvp = mul(world, vp);
        mvp[0] = WaveReadLaneFirst(mvp[0]);
        mvp[1] = WaveReadLaneFirst(mvp[1]);
        mvp[2] = WaveReadLaneFirst(mvp[2]);
        mvp[3] = WaveReadLaneFirst(mvp[3]);
        c0 = mul(float4(p0, 1.0f), mvp);
        c1 = mul(float4(p1, 1.0f), mvp);
        c2 = mul(float4(p2, 1.0f), mvp);
        return;
    }

    float4x4 world = LoadFrameMatrix(mc.meshDataOffset);
    float4x4 vp = LoadFrameMatrix(0u);
    worldRotation = remove_scale3x3((float3x3)world);

    if ((mc.editorFlags & PE_EDITOR_FLAG_WPO) != 0u)
    {
        float4 wpoTime = PeLoadWpoTime(pe_frameData);
        float3 wp0 = mul(float4(p0, 1.0f), world).xyz;
        float3 wp1 = mul(float4(p1, 1.0f), world).xyz;
        float3 wp2 = mul(float4(p2, 1.0f), world).xyz;
        wp0 += PeEvaluateWpoOffset(wp0, p0, mc, wpoTime.x, wpoTime.zw);
        wp1 += PeEvaluateWpoOffset(wp1, p1, mc, wpoTime.x, wpoTime.zw);
        wp2 += PeEvaluateWpoOffset(wp2, p2, mc, wpoTime.x, wpoTime.zw);
        c0 = mul(float4(wp0, 1.0f), vp);
        c1 = mul(float4(wp1, 1.0f), vp);
        c2 = mul(float4(wp2, 1.0f), vp);
        return;
    }

    float4x4 mvp = mul(world, vp);
    c0 = mul(float4(p0, 1.0f), mvp);
    c1 = mul(float4(p1, 1.0f), mvp);
    c2 = mul(float4(p2, 1.0f), mvp);
}

float4 ComputeAuthoredColor(Mesh_Constants mc,
                            MaterialGpuData mat,
                            VisVertex v0,
                            VisVertex v1,
                            VisVertex v2,
                            float3 b,
                            bool linearColor)
{
    float4 authored = mat.baseColorFactor;
    if (linearColor)
        authored.rgb = SrgbToLinear(mat.baseColorFactor.rgb);

    bool packedVerts = (mc.editorFlags & PE_EDITOR_FLAG_CLUSTER_PACKED_VERTICES) != 0u;
    if (packedVerts && (v0.colorPacked & v1.colorPacked & v2.colorPacked) == 0xFFFFFFFFu)
        return authored;

    float4 c0 = packedVerts ? PeUnpackRgba8(v0.colorPacked) : v0.color;
    float4 c1 = packedVerts ? PeUnpackRgba8(v1.colorPacked) : v1.color;
    float4 c2 = packedVerts ? PeUnpackRgba8(v2.colorPacked) : v2.color;
    float4 color = c0 * b.x + c1 * b.y + c2 * b.z;
    if (linearColor)
        color.rgb = SrgbToLinear(color.rgb);

    return authored * color;
}

float3 SafeNormalize(float3 v)
{
    float len2 = dot(v, v);
    return len2 > 1e-12 ? v * rsqrt(len2) : float3(0.0, 0.0, 0.0);
}

float3 PeClipBarycentrics(float4 c0, float4 c1, float4 c2, float2 ndc)
{
    float3 cw = float3(c0.w, c1.w, c2.w);
    float3 u = float3(c0.x, c1.x, c2.x) - ndc.x * cw;
    float3 v = float3(c0.y, c1.y, c2.y) - ndc.y * cw;
    float3 n = cross(u, v);
    float sum = n.x + n.y + n.z;
    return abs(sum) > 1e-20f ? (n / sum) : float3(1.0f, 0.0f, 0.0f);
}

void PeClipBarycentricsAndDerivs(float4 c0,
                                 float4 c1,
                                 float4 c2,
                                 float2 ndc,
                                 float2 invSize,
                                 out float3 b,
                                 out float3 dbDx,
                                 out float3 dbDy)
{
    float3 cw = float3(c0.w, c1.w, c2.w);
    float3 u = float3(c0.x, c1.x, c2.x) - ndc.x * cw;
    float3 v = float3(c0.y, c1.y, c2.y) - ndc.y * cw;
    float3 n = cross(u, v);
    float sum = n.x + n.y + n.z;
    float invSum = abs(sum) > 1e-20f ? (1.0f / sum) : 0.0f;
    b = abs(sum) > 1e-20f ? (n * invSum) : float3(1.0f, 0.0f, 0.0f);

    float3 dnDx = cross(v, cw);
    float3 dnDy = cross(cw, u);
    float2 dNdc = 2.0f * invSize;
    dbDx = (dnDx - b * (dnDx.x + dnDx.y + dnDx.z)) * (invSum * dNdc.x);
    dbDy = (dnDy - b * (dnDy.x + dnDy.y + dnDy.z)) * (invSum * dNdc.y);
}

float4 SampleArrayGrad(float2 uv, float2 ddxUv, float2 ddyUv, uint index)
{
    if (index == 0xFFFFFFFFu)
        return float4(1.0, 1.0, 1.0, 1.0);

    if (WaveActiveAllEqual(index))
        return pe_textures[WaveReadLaneFirst(index)].SampleGrad(material_sampler, uv, ddxUv, ddyUv);

    return pe_textures[NonUniformResourceIndex(index)].SampleGrad(material_sampler, uv, ddxUv, ddyUv);
}

float4 SampleArrayLevel(float2 uv, uint index)
{
    if (index == 0xFFFFFFFFu)
        return float4(1.0, 1.0, 1.0, 1.0);

    if (WaveActiveAllEqual(index))
        return pe_textures[WaveReadLaneFirst(index)].SampleLevel(material_sampler, uv, 0.0f);

    return pe_textures[NonUniformResourceIndex(index)].SampleLevel(material_sampler, uv, 0.0f);
}

float4 SampleSpriteGrad(VisVertex v0,
                        VisVertex v1,
                        VisVertex v2,
                        float3 b,
                        float3 dbDx,
                        float3 dbDy,
                        uint index)
{
    float2 nextUv = v0.nextUv * b.x + v1.nextUv * b.y + v2.nextUv * b.z;
    float2 ddxNextUv = v0.nextUv * dbDx.x + v1.nextUv * dbDx.y + v2.nextUv * dbDx.z;
    float2 ddyNextUv = v0.nextUv * dbDy.x + v1.nextUv * dbDy.y + v2.nextUv * dbDy.z;
    return SampleArrayGrad(nextUv, ddxNextUv, ddyNextUv, index);
}

#ifdef CLUSTER_DEBUG_VIEW
uint WangHash(uint x)
{
    x = (x ^ 61u) ^ (x >> 16u);
    x *= 9u;
    x = x ^ (x >> 4u);
    x *= 0x27d4eb2du;
    x = x ^ (x >> 15u);
    return x;
}

float3 HashColor(uint h)
{
    uint k = WangHash(h);
    float hue = float(k & 0xFFFFu) / 65536.0f;
    float sat = 0.78f + 0.17f * (float((k >> 16u) & 0xFFu) / 255.0f);
    float val = 0.86f + 0.14f * (float((k >> 24u) & 0xFFu) / 255.0f);
    float3 p = abs(frac(hue + float3(1.0f, 2.0f / 3.0f, 1.0f / 3.0f)) * 6.0f - 3.0f);
    float3 rgb = saturate(p - 1.0f);
    return val * lerp(float3(1.0f, 1.0f, 1.0f), rgb, sat);
}

bool IsSwPixel(uint2 px, uint4 vis, out uint outSwFirstIndex)
{
    outSwFirstIndex = 0u;
    if (pc.swQueueCapacity == 0u)
        return false;

    uint2 loHi = pe_swVisBuffer.Load2((px.y * pc.width + px.x) * 8u);
    uint drawPayload = loHi.x >> 7u;
    if ((loHi.x == 0u && loHi.y == 0u) || (drawPayload & ~PE_CLUSTER_SW_PHASE_BIT) == 0u)
        return false;

    bool isPhase2 = (drawPayload & PE_CLUSTER_SW_PHASE_BIT) != 0u;
    uint swDrawIdx = (drawPayload & ~PE_CLUSTER_SW_PHASE_BIT) - 1u;
    uint triIdx = loHi.x & 0x7Fu;
    if (swDrawIdx >= pc.swQueueCapacity)
        return false;

    uint4 raw = isPhase2
                    ? pe_swQueueB.Load4(PE_CLUSTER_SW_PAYLOAD_OFFSET + swDrawIdx * 16u)
                    : pe_swQueue.Load4(PE_CLUSTER_SW_PAYLOAD_OFFSET + swDrawIdx * 16u);
    uint3 idx3 = pe_geometry.Load3((raw.y + triIdx * 3u) * 4u);
    int vo = asint(raw.w);
    if (raw.x + 1u == vis.x &&
        uint(int(idx3.x) + vo) == vis.y &&
        uint(int(idx3.y) + vo) == vis.z &&
        uint(int(idx3.z) + vo) == vis.w)
    {
        outSwFirstIndex = raw.y;
        return true;
    }

    return false;
}

uint FindHwClusterIndex(Mesh_Constants mc, float3 triCenterLocal, bool streamingEnabled)
{
    uint stack[32];
    uint sp = 0u;
    // Push coarsest roots first so the LIFO stack explores finest LOD levels (root 0) first.
    uint rootCount = min(mc.clusterBvhRootCount, 16u);
    for (uint r = rootCount; r-- > 0u;)
        stack[sp++] = mc.clusterBvhRootOffset + r;

    uint bestCluster = 0u;
    float bestScore = 1e30f;
    bool foundContaining = false;

    for (uint iter = 0u; iter < 64u && sp > 0u; ++iter)
    {
        uint nodeIdx = stack[--sp];
        ClusterBvhNode node = pe_bvhNodes[nodeIdx];
        float dist = length(triCenterLocal - node.bounds.xyz);
        if (foundContaining && dist > node.bounds.w * 1.05f)
            continue;

        if ((node.childCount & PE_CLUSTER_BVH_LEAF_BIT) != 0u)
        {
            uint cCount = min(node.childCount & ~PE_CLUSTER_BVH_LEAF_BIT, 32u);
            for (uint c = 0u; c < cCount; ++c)
            {
                uint cIdx = node.childOffset + c;
                GeometryCluster cl = pe_clusters[cIdx];
                if (streamingEnabled && pc.pageCount > 0u)
                {
                    ClusterPageRefGPU pref = pe_pageRefs[cIdx];
                    if (pref.myPageId < pc.pageCount && pe_pageTable[pref.myPageId] == PE_CLUSTER_PAGE_INVALID)
                        continue;
                }

                float cDist = length(triCenterLocal - cl.bounds.xyz);
                bool inside = cDist <= cl.bounds.w * 1.02f;
                float score = inside ? (cl.bounds.w * 1000.0f + cDist) : cDist;
                if ((inside && !foundContaining) || (inside == foundContaining && score < bestScore))
                {
                    foundContaining = inside;
                    bestScore = score;
                    bestCluster = cIdx;
                }
            }
        }
        else
        {
            uint childCount = min(node.childCount, 8u);
            uint bestFallback = 0u;
            float bestFallbackDist = 1e30f;
            bool pushedAny = false;

            for (uint ch = 0u; ch < childCount; ++ch)
            {
                uint childIdx = node.childOffset + ch;
                ClusterBvhNode child = pe_bvhNodes[childIdx];
                float chDist = length(triCenterLocal - child.bounds.xyz);
                float surfDist = max(0.0f, chDist - child.bounds.w);
                if (chDist <= child.bounds.w * 1.02f)
                {
                    if (sp < 32u)
                        stack[sp++] = childIdx;
                    pushedAny = true;
                }
                else if (surfDist < bestFallbackDist)
                {
                    bestFallbackDist = surfDist;
                    bestFallback = childIdx;
                }
            }

            if (!pushedAny && childCount > 0u && sp < 32u)
                stack[sp++] = bestFallback;
        }
    }

    return bestCluster;
}

float3 ComputeDebugColor(uint debugMode, bool streamingEnabled, uint2 px, uint4 vis, Mesh_Constants mc,
                         VisVertex v0, VisVertex v1, VisVertex v2, float4 c0, float4 c1, float4 c2,
                         float3 b, float3 worldNormal)
{
    float shade = 0.45f + 0.55f * saturate(abs(dot(worldNormal, normalize(float3(0.4f, 0.8f, 0.3f)))));
    float minBary = min(b.x, min(b.y, b.z));

    if (debugMode == 1u)
    {
        float3 col = HashColor(vis.x * 747796405u ^ vis.y * 2891336453u ^ vis.z * 1181783497u ^ vis.w * 2654435761u);
        float wire = minBary < 0.04f ? 0.25f : 1.0f;
        return col * (shade * wire);
    }

    uint swFirstIndex = 0u;
    bool isSw = IsSwPixel(px, vis, swFirstIndex);

    if (debugMode == 3u)
        return (isSw ? float3(0.10f, 0.92f, 0.25f) : float3(0.12f, 0.48f, 1.00f)) * shade;

    if (debugMode == 4u)
    {
        float2 viewportSize = float2(pc.width, pc.height);
        float w0 = abs(c0.w) > 1e-6f ? c0.w : 1e-6f;
        float w1 = abs(c1.w) > 1e-6f ? c1.w : 1e-6f;
        float w2 = abs(c2.w) > 1e-6f ? c2.w : 1e-6f;
        float2 p0 = (c0.xy / w0 * 0.5f + 0.5f) * viewportSize;
        float2 p1 = (c1.xy / w1 * 0.5f + 0.5f) * viewportSize;
        float2 p2 = (c2.xy / w2 * 0.5f + 0.5f) * viewportSize;
        float areaPx = 0.5f * abs((p1.x - p0.x) * (p2.y - p0.y) - (p1.y - p0.y) * (p2.x - p0.x));

        float3 cMag = float3(1.0f, 0.1f, 0.3f);
        float3 cYel = float3(1.0f, 0.85f, 0.1f);
        float3 cGrn = float3(0.15f, 0.88f, 0.28f);
        float3 cCyn = float3(0.15f, 0.55f, 0.98f);

        float3 col = cCyn;
        if (areaPx < 1.0f)
            col = lerp(cMag, cYel, saturate(areaPx));
        else if (areaPx < 4.0f)
            col = lerp(cYel, cGrn, (areaPx - 1.0f) / 3.0f);
        else if (areaPx < 16.0f)
            col = lerp(cGrn, cCyn, (areaPx - 4.0f) / 12.0f);

        return col * shade;
    }

    float3 triCenterLocal = (v0.position + v1.position + v2.position) * (1.0f / 3.0f);

    if (debugMode == 2u)
    {
        uint clusterHash = isSw
                               ? (swFirstIndex * 2654435761u ^ vis.x * 747796405u)
                               : (FindHwClusterIndex(mc, triCenterLocal, streamingEnabled) * 2654435761u ^
                                  vis.x * 747796405u);
        float edge = minBary < 0.03f ? 0.82f : 1.0f;
        return HashColor(clusterHash) * (shade * edge);
    }

    // Mode 5: Streaming Pages
    if (!streamingEnabled || pc.pageCount == 0u)
        return float3(0.15f, 0.80f, 0.72f) * shade;

    if (isSw && swFirstIndex >= pc.pagePoolIndexBase)
    {
        uint physSlot = (swFirstIndex - pc.pagePoolIndexBase) / PE_CLUSTER_PAGE_INDICES;
        return HashColor(physSlot * 2654435761u + 17u) * shade;
    }

    uint cIdx = FindHwClusterIndex(mc, triCenterLocal, true);
    ClusterPageRefGPU pref = pe_pageRefs[cIdx];
    uint mySlot = (pref.myPageId < pc.pageCount) ? pe_pageTable[pref.myPageId] : PE_CLUSTER_PAGE_INVALID;
    bool coarseFallback = pref.refinedPageId != PE_CLUSTER_PAGE_INVALID &&
                          pref.refinedPageId < pc.pageCount &&
                          pe_pageTable[pref.refinedPageId] == PE_CLUSTER_PAGE_INVALID;
    if (coarseFallback)
        return float3(1.0f, 0.35f, 0.10f) * shade;

    uint key = (mySlot != PE_CLUSTER_PAGE_INVALID) ? mySlot : pref.myPageId;
    return HashColor(key * 2654435761u + 17u) * shade;
}
#endif

#ifndef GBUFFER_NO_VELOCITY
float4x4 PreviousClusterJoint(uint palette, uint index, uint count)
{
    if (index >= count)
        return identity_mat;

    return LoadFrameMatrix(palette + index * 64u);
}

// OpenPBRSkinningCS stores the undisplaced previous clip but only the current normal.
// Match its skin transform and DepthVS's world-space height before projecting the previous pose.
float4 PreviousDisplacedClip(uint vertexIndex, uint node, float height)
{
    uint o = pc.verticesOffset + vertexIndex * 96u;
    uint4 joints = pe_geometry.Load4(o + 64u);
    float4 weights = asfloat(pe_geometry.Load4(o + 80u));
    precise float4x4 joint = identity_mat;
    if (joints.w != SPRITE_FRAME_BLEND_MARKER && weights.x + weights.y + weights.z + weights.w > 0.0f)
    {
        uint count = pe_frameData.Load(node + 136u);
        uint palette = node + 144u + count * 64u;
        joint = mul(PreviousClusterJoint(palette, joints.x, count), weights.x) +
                mul(PreviousClusterJoint(palette, joints.y, count), weights.y) +
                mul(PreviousClusterJoint(palette, joints.z, count), weights.z) +
                mul(PreviousClusterJoint(palette, joints.w, count), weights.w);
    }

    float4x4 world = mul(joint, LoadFrameMatrix(node + 64u));
    float3 position = mul(float4(asfloat(pe_geometry.Load3(o)), 1.0f), world).xyz;
    float3 normal = mul(asfloat(pe_geometry.Load3(o + 20u)), remove_scale3x3((float3x3)world));
    position += SafeNormalize(normalize(normal)) * height;

    return mul(float4(position, 1.0f), LoadFrameMatrix(64u));
}

GBUFFER_VELOCITY_TYPE ComputeClusterVelocity(Mesh_Constants mc,
                                             bool isUniform,
                                             bool isDeformed,
                                             VisVertex v0,
                                             VisVertex v1,
                                             VisVertex v2,
                                             float4 prevClip0,
                                             float4 prevClip1,
                                             float4 prevClip2,
                                             float4 c0,
                                             float4 c1,
                                             float4 c2,
                                             float3 b,
                                             float alpha)
{
    float4 prevClip;
    if (isDeformed)
    {
        prevClip = prevClip0 * b.x + prevClip1 * b.y + prevClip2 * b.z;
    }
    else
    {
        if ((mc.editorFlags & PE_EDITOR_FLAG_WPO) != 0u)
        {
            float4x4 prevWorld = isUniform
                                     ? LoadFrameMatrixUniform(mc.meshDataOffset + 64u)
                                     : LoadFrameMatrix(mc.meshDataOffset + 64u);
            float4x4 prevVp = isUniform ? LoadFrameMatrixUniform(64u) : LoadFrameMatrix(64u);
            float4 wpoTime = PeLoadWpoTime(pe_frameData);
            float3 prevWp0 = mul(float4(v0.position, 1.0f), prevWorld).xyz;
            float3 prevWp1 = mul(float4(v1.position, 1.0f), prevWorld).xyz;
            float3 prevWp2 = mul(float4(v2.position, 1.0f), prevWorld).xyz;

            prevWp0 += PeEvaluateWpoOffset(prevWp0, v0.position, mc, wpoTime.y, wpoTime.zw);
            prevWp1 += PeEvaluateWpoOffset(prevWp1, v1.position, mc, wpoTime.y, wpoTime.zw);
            prevWp2 += PeEvaluateWpoOffset(prevWp2, v2.position, mc, wpoTime.y, wpoTime.zw);

            float4 prevC0 = mul(float4(prevWp0, 1.0f), prevVp);
            float4 prevC1 = mul(float4(prevWp1, 1.0f), prevVp);
            float4 prevC2 = mul(float4(prevWp2, 1.0f), prevVp);

            prevClip = prevC0 * b.x + prevC1 * b.y + prevC2 * b.z;
        }
        else if (isUniform)
        {
            float3 localPos = v0.position * b.x + v1.position * b.y + v2.position * b.z;
            float4x4 prevWorld = LoadFrameMatrixUniform(mc.meshDataOffset + 64u);
            float4x4 prevVp = LoadFrameMatrixUniform(64u);
            float4x4 prevMvp = mul(prevWorld, prevVp);
            prevMvp[0] = WaveReadLaneFirst(prevMvp[0]);
            prevMvp[1] = WaveReadLaneFirst(prevMvp[1]);
            prevMvp[2] = WaveReadLaneFirst(prevMvp[2]);
            prevMvp[3] = WaveReadLaneFirst(prevMvp[3]);
            precise float4 computedPrev = mul(float4(localPos, 1.0f), prevMvp);
            prevClip = computedPrev;
        }
        else
        {
            float3 localPos = v0.position * b.x + v1.position * b.y + v2.position * b.z;
            float4x4 prevWorld = LoadFrameMatrix(mc.meshDataOffset + 64u);
            float4x4 prevVp = LoadFrameMatrix(64u);
            float4x4 prevMvp = mul(prevWorld, prevVp);
            precise float4 computedPrev = mul(float4(localPos, 1.0f), prevMvp);
            prevClip = computedPrev;
        }
    }

    float4 currClip = c0 * b.x + c1 * b.y + c2 * b.z;
    float2 currentNDC = currClip.xy / currClip.w - pc.projJitter;
    float2 previousNDC = prevClip.xy / prevClip.w - pc.prevProjJitter;
    float2 velocityNDC = previousNDC - currentNDC;
    return GBufferVelocity(velocityNDC, alpha >= 0.5f ? 1.0f : 0.0f);
}
#endif

float3 ComputePerturbedWorldNormal(Mesh_Constants mc,
                                   bool isDeformed,
                                   VisVertex v0,
                                   VisVertex v1,
                                   VisVertex v2,
                                   float3x3 worldRotation,
                                   float3 N,
                                   float3 b,
                                   float2 uv,
                                   float2 ddxUv,
                                   float2 ddyUv)
{
    float3 tangentNormal = SampleArrayGrad(uv, ddxUv, ddyUv, (uint)mc.meshImageIndex[2]).xyz;
    float3 rawT = v0.tangent.xyz * b.x + v1.tangent.xyz * b.y + v2.tangent.xyz * b.z;
    float3 T = isDeformed ? rawT : mul(rawT, worldRotation);
    float sign = v0.tangent.w * b.x + v1.tangent.w * b.y + v2.tangent.w * b.z;

    if (dot(T, T) < 1e-8)
    {
        float3x3 world3 = isDeformed ? (float3x3)0 : (float3x3)LoadFrameMatrix(mc.meshDataOffset);
        float3 e1 = isDeformed ? (v1.position - v0.position) : mul(v1.position - v0.position, world3);
        float3 e2 = isDeformed ? (v2.position - v0.position) : mul(v2.position - v0.position, world3);
        float2 d1 = v1.uv - v0.uv;
        float2 d2 = v2.uv - v0.uv;
        float det = d1.x * d2.y - d2.x * d1.y;
        T = (e1 * d2.y - e2 * d1.y) * (det < 0.0 ? -1.0 : 1.0);
        sign = det < 0.0 ? -1.0 : 1.0;
    }

    T -= N * dot(N, T);
    if (dot(T, T) < 1e-12f)
        T = abs(N.x) < 0.9f ? cross(N, float3(1.0f, 0.0f, 0.0f)) : cross(N, float3(0.0f, 1.0f, 0.0f));

    T = SafeNormalize(T);
    float3 B = cross(N, T) * (sign < 0.0f ? -1.0f : 1.0f);
    float3x3 TBN = float3x3(T, B, N);
    float3 normalWS = SafeNormalize(mul(tangentNormal * 2.0f - 1.0f, TBN));
    return dot(normalWS, normalWS) < 1e-12f ? N : normalWS;
}

#ifdef CLUSTER_THIN_RESOLVE
struct PS_OUTPUT_ClusterThin
{
    float4 normal : SV_TARGET0;
#ifdef GBUFFER_NO_VELOCITY
#ifdef CLUSTER_THIN_SRM
    float4 metRough : SV_TARGET1;
#ifdef CLUSTER_THIN_ALBEDO
    float4 albedo : SV_TARGET2;
#endif
#elif defined(CLUSTER_THIN_ALBEDO)
    float4 albedo : SV_TARGET1;
#endif
#else
    GBUFFER_VELOCITY_TYPE velocity : SV_TARGET1;
#ifdef CLUSTER_THIN_SRM
    float4 metRough : SV_TARGET2;
#ifdef CLUSTER_THIN_ALBEDO
    float4 albedo : SV_TARGET3;
#endif
#elif defined(CLUSTER_THIN_ALBEDO)
    float4 albedo : SV_TARGET2;
#endif
#endif
};
#endif

float4 mainVS(uint vid : SV_VertexID) : SV_Position
{
    float2 pos = float2((vid == 2u) ? 3.0 : -1.0, (vid == 1u) ? 3.0 : -1.0);
    return float4(pos, 0.0, 1.0);
}

#ifdef CLUSTER_THIN_RESOLVE
VisVertex LoadThinVisVertex(uint vertexIndex,
                            Mesh_Constants mc,
                            bool needPosition,
                            bool needNormal,
                            bool needTangent,
                            bool needUv,
                            bool needColor,
                            bool loadSprite)
{
    VisVertex v = (VisVertex)0;

    if ((mc.editorFlags & PE_EDITOR_FLAG_CLUSTER_PACKED_VERTICES) != 0u)
    {
        uint cv = uint(int(vertexIndex) + mc.clusterVertexDelta);
        float tangentSign = 1.0f;
        if (needPosition)
        {
            float3 aabbMin = float3(mc.aabbMinX, mc.aabbMinY, mc.aabbMinZ);
            float3 aabbMax = float3(mc.aabbMaxX, mc.aabbMaxY, mc.aabbMaxZ);
            v.position = PeUnpackClusterPosition(pe_clusterPositions.Load2(cv * 8u), aabbMin, aabbMax, tangentSign);
        }

        uint ao = cv * 20u;
        if (needNormal && (needTangent || needUv))
        {
            uint4 attr0 = pe_clusterAttributes.Load4(ao);
            v.normal = PeDecodeOctSnorm16(attr0.x);
            v.tangent = needTangent
                            ? float4(PeDecodeOctSnorm16(attr0.y), tangentSign)
                            : float4(0.0f, 0.0f, 0.0f, 1.0f);
            v.uv = needUv ? float2(asfloat(attr0.z), asfloat(attr0.w)) : float2(0.0f, 0.0f);
        }
        else
        {
            v.normal = needNormal ? PeDecodeOctSnorm16(pe_clusterAttributes.Load(ao)) : float3(0.0f, 0.0f, 1.0f);
            v.tangent = float4(0.0f, 0.0f, 0.0f, 1.0f);
            v.uv = needUv ? asfloat(pe_clusterAttributes.Load2(ao + 8u)) : float2(0.0f, 0.0f);
        }

        if (needColor)
            v.colorPacked = pe_clusterAttributes.Load(ao + 16u);

        return v;
    }

    uint o = pc.verticesOffset + vertexIndex * 96u;
    v.position = needPosition ? asfloat(pe_geometry.Load3(o + 0u)) : float3(0.0f, 0.0f, 0.0f);
    v.uv = needUv ? asfloat(pe_geometry.Load2(o + 12u)) : float2(0.0f, 0.0f);
    v.normal = needNormal ? asfloat(pe_geometry.Load3(o + 20u)) : float3(0.0f, 0.0f, 1.0f);
    v.tangent = needTangent ? asfloat(pe_geometry.Load4(o + 32u)) : float4(0.0f, 0.0f, 0.0f, 1.0f);
    if (needColor)
        v.color = asfloat(pe_geometry.Load4(o + 48u));

    if (loadSprite)
    {
        uint4 joints = pe_geometry.Load4(o + 64u);
        bool sprite = joints.w == SPRITE_FRAME_BLEND_MARKER;
        v.nextUv = sprite ? asfloat(joints.xy) : v.uv;
        v.spriteBlend = sprite ? saturate(asfloat(joints.z)) : 0.0f;
    }

    return v;
}

PS_OUTPUT_ClusterThin mainPS(float4 pos : SV_Position)
{
    uint4 vis = pe_visibility.Load(int3(pos.xy, 0));
    if (vis.x == 0u)
    {
        discard;
        return (PS_OUTPUT_ClusterThin)0;
    }

    uint id = vis.x - 1u;
    bool uniformMesh = WaveActiveAllEqual(id);
    Mesh_Constants mc = LoadMeshConstants(id, uniformMesh);
    bool openpbrActive = (pc.flags & 2u) != 0u;

    if ((openpbrActive && (mc.editorFlags & 32u) != 0u) ||
        mc.clusterBvhRootCount == 0u ||
        (mc.renderType != 1u && mc.renderType != 2u) ||
        (mc.editorFlags & 20u) != 0u)
    {
        discard;
        return (PS_OUTPUT_ClusterThin)0;
    }

    uint textureMask = mc.textureMask;
    bool needTangent = HasTexture(textureMask, TEX_NORMAL_BIT);
    bool needDerivs = needTangent;
    bool needColor = false;
    bool checkSprite = false;
#ifdef CLUSTER_THIN_SRM
    bool hasMetalRough = HasTexture(textureMask, TEX_METAL_ROUGH_BIT);
    bool hasOcclusion = HasTexture(textureMask, TEX_OCCLUSION_BIT);
    needDerivs = needDerivs || hasMetalRough || hasOcclusion;
#endif
#ifdef CLUSTER_THIN_ALBEDO
    bool hasBaseColor = HasTexture(textureMask, TEX_BASE_COLOR_BIT);
    needDerivs = needDerivs || hasBaseColor;
    needColor = true;
    checkSprite = hasBaseColor;
#endif
    float dispScale = PeLoadDisplacementScale(mc, pe_materialTable, pe_materialBytes);
    bool useLuminance = false;
    uint heightTexIdx = (abs(dispScale) > 1e-6f) ? PeSelectHeightTextureIndex(mc, useLuminance) : 0xFFFFFFFFu;
    bool displaced = heightTexIdx != 0xFFFFFFFFu;
    bool needUv = needDerivs || displaced;

    bool isDeformed = (mc.editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u;
    VisVertex v0 = (VisVertex)0;
    VisVertex v1 = (VisVertex)0;
    VisVertex v2 = (VisVertex)0;
    float3x3 worldRotation = (float3x3)0;
    precise float4 c0 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    precise float4 c1 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    precise float4 c2 = float4(0.0f, 0.0f, 0.0f, 1.0f);
#ifndef GBUFFER_NO_VELOCITY
    float4 prevClip0 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    float4 prevClip1 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    float4 prevClip2 = float4(0.0f, 0.0f, 0.0f, 1.0f);
#endif

    if (isDeformed)
    {
        PeDeformedVertex dv0;
        PeDeformedVertex dv1;
        PeDeformedVertex dv2;
        if (PeLoadDeformedVertex(pe_deformed, id, vis.y, dv0) &&
            PeLoadDeformedVertex(pe_deformed, id, vis.z, dv1) &&
            PeLoadDeformedVertex(pe_deformed, id, vis.w, dv2))
        {
            v0.position = dv0.position;
            v1.position = dv1.position;
            v2.position = dv2.position;
            v0.normal = dv0.normal;
            v1.normal = dv1.normal;
            v2.normal = dv2.normal;
            v0.tangent = dv0.tangent;
            v1.tangent = dv1.tangent;
            v2.tangent = dv2.tangent;
            c0 = dv0.clip;
            c1 = dv1.clip;
            c2 = dv2.clip;
#ifndef GBUFFER_NO_VELOCITY
            prevClip0 = dv0.previousClip;
            prevClip1 = dv1.previousClip;
            prevClip2 = dv2.previousClip;
#endif

            if (needUv || needColor)
            {
                VisVertex attr0 = LoadThinVisVertex(vis.y, mc, false, false, false, needUv, needColor, checkSprite);
                VisVertex attr1 = LoadThinVisVertex(vis.z, mc, false, false, false, needUv, needColor, checkSprite && attr0.spriteBlend > 0.0f);
                VisVertex attr2 = LoadThinVisVertex(vis.w, mc, false, false, false, needUv, needColor, checkSprite && attr0.spriteBlend > 0.0f);
                v0.uv = attr0.uv;
                v1.uv = attr1.uv;
                v2.uv = attr2.uv;
                v0.nextUv = attr0.nextUv;
                v1.nextUv = attr1.nextUv;
                v2.nextUv = attr2.nextUv;
                v0.spriteBlend = attr0.spriteBlend;
                v1.spriteBlend = attr1.spriteBlend;
                v2.spriteBlend = attr2.spriteBlend;
                v0.color = attr0.color;
                v1.color = attr1.color;
                v2.color = attr2.color;
                v0.colorPacked = attr0.colorPacked;
                v1.colorPacked = attr1.colorPacked;
                v2.colorPacked = attr2.colorPacked;
            }
        }
        else
        {
            isDeformed = false;
        }
    }

    if (!isDeformed)
    {
        v0 = LoadThinVisVertex(vis.y, mc, true, true, needTangent, needUv, needColor, checkSprite);
        v1 = LoadThinVisVertex(vis.z, mc, true, true, needTangent, needUv, needColor, checkSprite && v0.spriteBlend > 0.0f);
        v2 = LoadThinVisVertex(vis.w, mc, true, true, needTangent, needUv, needColor, checkSprite && v0.spriteBlend > 0.0f);
    }

    if (displaced)
    {
        float4 h0 = SampleArrayLevel(v0.uv, heightTexIdx);
        float4 h1 = SampleArrayLevel(v1.uv, heightTexIdx);
        float4 h2 = SampleArrayLevel(v2.uv, heightTexIdx);
        float height0 = PeComputeHeightOffset(h0, useLuminance, dispScale);
        float height1 = PeComputeHeightOffset(h1, useLuminance, dispScale);
        float height2 = PeComputeHeightOffset(h2, useLuminance, dispScale);
        v0.position += SafeNormalize(v0.normal) * height0;
        v1.position += SafeNormalize(v1.normal) * height1;
        v2.position += SafeNormalize(v2.normal) * height2;

#ifndef GBUFFER_NO_VELOCITY
        [branch]
        if (isDeformed)
        {
            prevClip0 = PreviousDisplacedClip(vis.y, mc.meshDataOffset, height0);
            prevClip1 = PreviousDisplacedClip(vis.z, mc.meshDataOffset, height1);
            prevClip2 = PreviousDisplacedClip(vis.w, mc.meshDataOffset, height2);
        }
#endif
    }

    if (!isDeformed)
    {
        if (uniformMesh)
            ProjectClusterVertices(mc, true, v0.position, v1.position, v2.position, c0, c1, c2, worldRotation);
        else
            ProjectClusterVertices(mc, false, v0.position, v1.position, v2.position, c0, c1, c2, worldRotation);
    }
    else if (displaced)
    {
        float4x4 vp = uniformMesh ? LoadFrameMatrixUniform(0u) : LoadFrameMatrix(0u);
        c0 = mul(float4(v0.position, 1.0f), vp);
        c1 = mul(float4(v1.position, 1.0f), vp);
        c2 = mul(float4(v2.position, 1.0f), vp);
    }

    float2 invSize = 1.0f / float2(pc.width, pc.height);
    float2 ndc = pos.xy * invSize * 2.0f - 1.0f;
    float3 b;
    float3 dbDx = float3(0.0f, 0.0f, 0.0f);
    float3 dbDy = float3(0.0f, 0.0f, 0.0f);
    if (needDerivs)
        PeClipBarycentricsAndDerivs(c0, c1, c2, ndc, invSize, b, dbDx, dbDy);
    else
        b = PeClipBarycentrics(c0, c1, c2, ndc);

    float3 rawN = v0.normal * b.x + v1.normal * b.y + v2.normal * b.z;
    float3 N = SafeNormalize(isDeformed ? rawN : mul(rawN, worldRotation));
    if (dot(N, N) < 1e-12f)
        N = float3(0.0f, 0.0f, 1.0f);

    float2 uv = float2(0.0f, 0.0f);
    float2 ddxUv = float2(0.0f, 0.0f);
    float2 ddyUv = float2(0.0f, 0.0f);
    if (needDerivs)
    {
        uv = v0.uv * b.x + v1.uv * b.y + v2.uv * b.z;
        ddxUv = v0.uv * dbDx.x + v1.uv * dbDx.y + v2.uv * dbDx.z;
        ddyUv = v0.uv * dbDy.x + v1.uv * dbDy.y + v2.uv * dbDy.z;
    }

    float3 normalWS = N;
    if (needTangent)
        normalWS = ComputePerturbedWorldNormal(mc, isDeformed, v0, v1, v2, worldRotation, N, b, uv, ddxUv, ddyUv);

    PS_OUTPUT_ClusterThin thinOut;
    // LightingPS skips direct-shaded pixels. Only the normal is present in every thin layout.
    thinOut.normal = float4(normalWS * 0.5f + 0.5f, 0.0f);

#if defined(CLUSTER_THIN_SRM) || defined(CLUSTER_THIN_ALBEDO)
    MaterialGpuData mat = LoadMaterial(mc, uniformMesh);
#endif

#ifdef CLUSTER_THIN_SRM
    float metallic = mat.pbrParams.x;
    float roughness = mat.pbrParams.y;
    if (hasMetalRough)
    {
        float3 mrSample = SampleArrayGrad(uv, ddxUv, ddyUv, (uint)mc.meshImageIndex[1]).xyz;
        metallic *= mrSample.z;
        roughness *= mrSample.y;
    }

    metallic = saturate(metallic);
    roughness = saturate(roughness);

    float occlusion = 1.0f;
    if (hasOcclusion)
    {
        float occlusionSample = SampleArrayGrad(uv, ddxUv, ddyUv, (uint)mc.meshImageIndex[3]).r;
        occlusion = lerp(1.0f, occlusionSample, mat.pbrParams.w);
    }

    thinOut.metRough = float4(occlusion, roughness, metallic, 0.0f);
#endif

    float thinAlpha = 1.0f;
#ifdef CLUSTER_THIN_ALBEDO
    bool linearColor = (pc.flags & 1u) != 0u;
    float4 sampledBaseColor = hasBaseColor
                                  ? SampleArrayGrad(uv, ddxUv, ddyUv, (uint)mc.meshImageIndex[0])
                                  : float4(1.0f, 1.0f, 1.0f, 1.0f);
    if (v0.spriteBlend > 0.0f && hasBaseColor)
    {
        float4 nextBase = SampleSpriteGrad(v0, v1, v2, b, dbDx, dbDy, (uint)mc.meshImageIndex[0]);
        sampledBaseColor = lerp(sampledBaseColor, nextBase, v0.spriteBlend);
    }

    float4 authored = ComputeAuthoredColor(mc, mat, v0, v1, v2, b, linearColor);
    float4 combinedColor = sampledBaseColor * authored;
    thinAlpha = combinedColor.a;
    thinOut.albedo = float4(linearColor ? LinearToSrgb(combinedColor.xyz) : combinedColor.xyz, combinedColor.a);
#endif

#ifndef GBUFFER_NO_VELOCITY
    thinOut.velocity = ComputeClusterVelocity(mc, uniformMesh, isDeformed, v0, v1, v2, prevClip0, prevClip1, prevClip2, c0, c1, c2, b, thinAlpha);
#endif
    return thinOut;
}
#else
PS_OUTPUT_Gbuffer mainPS(float4 pos : SV_Position)
{
    uint4 vis = pe_visibility.Load(int3(pos.xy, 0));
    if (vis.x == 0u)
    {
        discard;
        return (PS_OUTPUT_Gbuffer)0;
    }

    uint id = vis.x - 1u;
    bool uniformMesh = WaveActiveAllEqual(id);
    Mesh_Constants mc = LoadMeshConstants(id, uniformMesh);
    bool linearColor = (pc.flags & 1u) != 0u;
    bool openpbrActive = (pc.flags & 2u) != 0u;
#ifdef CLUSTER_DEBUG_VIEW
    uint debugMode = (pc.flags >> 2u) & 7u;
    bool streamingEnabled = (pc.flags & 32u) != 0u;

    if ((openpbrActive && debugMode == 0u && (mc.editorFlags & 32u) != 0u) ||
        mc.clusterBvhRootCount == 0u ||
        (mc.renderType != 1u && mc.renderType != 2u) ||
        (mc.editorFlags & 20u) != 0u)
    {
        discard;
        return (PS_OUTPUT_Gbuffer)0;
    }
#else
    if ((openpbrActive && (mc.editorFlags & 32u) != 0u) ||
        mc.clusterBvhRootCount == 0u ||
        (mc.renderType != 1u && mc.renderType != 2u) ||
        (mc.editorFlags & 20u) != 0u)
    {
        discard;
        return (PS_OUTPUT_Gbuffer)0;
    }
#endif

    uint textureMask = mc.textureMask;
    bool needTangent = HasTexture(textureMask, TEX_NORMAL_BIT);
    VisVertex v0 = LoadVisVertex(vis.y, mc, needTangent);
    VisVertex v1 = LoadVisVertex(vis.z, mc, needTangent);
    VisVertex v2 = LoadVisVertex(vis.w, mc, needTangent);
#ifdef CLUSTER_DEBUG_VIEW
    float3 localTriCenter = (v0.position + v1.position + v2.position) * (1.0f / 3.0f);
#endif

    bool isDeformed = (mc.editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u;
    float3x3 worldRotation = (float3x3)0;
    precise float4 c0 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    precise float4 c1 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    precise float4 c2 = float4(0.0f, 0.0f, 0.0f, 1.0f);
#ifndef GBUFFER_NO_VELOCITY
    float4 prevClip0 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    float4 prevClip1 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    float4 prevClip2 = float4(0.0f, 0.0f, 0.0f, 1.0f);
#endif

    if (isDeformed)
    {
        PeDeformedVertex dv0;
        PeDeformedVertex dv1;
        PeDeformedVertex dv2;
        if (PeLoadDeformedVertex(pe_deformed, id, vis.y, dv0) &&
            PeLoadDeformedVertex(pe_deformed, id, vis.z, dv1) &&
            PeLoadDeformedVertex(pe_deformed, id, vis.w, dv2))
        {
            v0.position = dv0.position;
            v1.position = dv1.position;
            v2.position = dv2.position;
            v0.normal = dv0.normal;
            v1.normal = dv1.normal;
            v2.normal = dv2.normal;
            v0.tangent = dv0.tangent;
            v1.tangent = dv1.tangent;
            v2.tangent = dv2.tangent;
            c0 = dv0.clip;
            c1 = dv1.clip;
            c2 = dv2.clip;
#ifndef GBUFFER_NO_VELOCITY
            prevClip0 = dv0.previousClip;
            prevClip1 = dv1.previousClip;
            prevClip2 = dv2.previousClip;
#endif
        }
        else
        {
            isDeformed = false;
        }
    }

    float dispScale = PeLoadDisplacementScale(mc, pe_materialTable, pe_materialBytes);
    bool useLuminance = false;
    uint heightTexIdx = (abs(dispScale) > 1e-6f) ? PeSelectHeightTextureIndex(mc, useLuminance) : 0xFFFFFFFFu;
    if (heightTexIdx != 0xFFFFFFFFu)
    {
        float4 h0 = SampleArrayLevel(v0.uv, heightTexIdx);
        float4 h1 = SampleArrayLevel(v1.uv, heightTexIdx);
        float4 h2 = SampleArrayLevel(v2.uv, heightTexIdx);
        float height0 = PeComputeHeightOffset(h0, useLuminance, dispScale);
        float height1 = PeComputeHeightOffset(h1, useLuminance, dispScale);
        float height2 = PeComputeHeightOffset(h2, useLuminance, dispScale);
        v0.position += SafeNormalize(v0.normal) * height0;
        v1.position += SafeNormalize(v1.normal) * height1;
        v2.position += SafeNormalize(v2.normal) * height2;

#ifndef GBUFFER_NO_VELOCITY
        [branch]
        if (isDeformed)
        {
            prevClip0 = PreviousDisplacedClip(vis.y, mc.meshDataOffset, height0);
            prevClip1 = PreviousDisplacedClip(vis.z, mc.meshDataOffset, height1);
            prevClip2 = PreviousDisplacedClip(vis.w, mc.meshDataOffset, height2);
        }
#endif
    }

    if (!isDeformed)
    {
        if (uniformMesh)
            ProjectClusterVertices(mc, true, v0.position, v1.position, v2.position, c0, c1, c2, worldRotation);
        else
            ProjectClusterVertices(mc, false, v0.position, v1.position, v2.position, c0, c1, c2, worldRotation);
    }
    else if (heightTexIdx != 0xFFFFFFFFu)
    {
        float4x4 vp = uniformMesh ? LoadFrameMatrixUniform(0u) : LoadFrameMatrix(0u);
        c0 = mul(float4(v0.position, 1.0f), vp);
        c1 = mul(float4(v1.position, 1.0f), vp);
        c2 = mul(float4(v2.position, 1.0f), vp);
    }

    float2 invSize = 1.0f / float2(pc.width, pc.height);
    float2 ndc = pos.xy * invSize * 2.0f - 1.0f;
    float3 b;
    float3 dbDx;
    float3 dbDy;
    PeClipBarycentricsAndDerivs(c0, c1, c2, ndc, invSize, b, dbDx, dbDy);

    float3 rawN = v0.normal * b.x + v1.normal * b.y + v2.normal * b.z;
    float3 N = SafeNormalize(isDeformed ? rawN : mul(rawN, worldRotation));
    if (dot(N, N) < 1e-12f)
        N = float3(0.0f, 0.0f, 1.0f);

#ifdef CLUSTER_DEBUG_VIEW
    if (debugMode != 0u)
    {
        float3 rawGeom = cross(v1.position - v0.position, v2.position - v0.position);
        float3 geomNormal = SafeNormalize(isDeformed ? rawGeom : mul(rawGeom, worldRotation));
        float3 debugNormal = dot(geomNormal, geomNormal) > 0.5f ? geomNormal : N;
        VisVertex dbgV0 = v0;
        VisVertex dbgV1 = v1;
        VisVertex dbgV2 = v2;
        if (isDeformed)
        {
            dbgV0.position = localTriCenter;
            dbgV1.position = localTriCenter;
            dbgV2.position = localTriCenter;
        }
        float3 debugColor = ComputeDebugColor(debugMode, streamingEnabled, uint2(pos.xy), vis, mc,
                                              dbgV0, dbgV1, dbgV2, c0, c1, c2, b, debugNormal);
        if (linearColor)
            debugColor = SrgbToLinear(debugColor);

        PS_OUTPUT_Gbuffer dbgOut;
        dbgOut.normal = float4(N * 0.5f + 0.5f, 1.0f);
        dbgOut.albedo = float4(0.0f, 0.0f, 0.0f, 1.0f);
        dbgOut.metRough = float4(0.0f, 1.0f, 0.0f, 0.0f);
        dbgOut.emissive = float4(debugColor, 1.0f);
        dbgOut.transparency = 0.0f;
#ifndef GBUFFER_NO_VELOCITY
        dbgOut.velocity = ComputeClusterVelocity(mc, uniformMesh, isDeformed, v0, v1, v2, prevClip0, prevClip1, prevClip2, c0, c1, c2, b, 1.0f);
#endif
        return dbgOut;
    }
#endif

    float2 uv = v0.uv * b.x + v1.uv * b.y + v2.uv * b.z;
    float2 ddxUv = v0.uv * dbDx.x + v1.uv * dbDx.y + v2.uv * dbDx.z;
    float2 ddyUv = v0.uv * dbDy.x + v1.uv * dbDy.y + v2.uv * dbDy.z;
    float spriteBlend = v0.spriteBlend;

    MaterialGpuData mat = LoadMaterial(mc, uniformMesh);

    float4 sampledBaseColor = HasTexture(textureMask, TEX_BASE_COLOR_BIT)
                                  ? SampleArrayGrad(uv, ddxUv, ddyUv, (uint)mc.meshImageIndex[0])
                                  : float4(1.0f, 1.0f, 1.0f, 1.0f);
    if (spriteBlend > 0.0f && HasTexture(textureMask, TEX_BASE_COLOR_BIT))
    {
        float4 nextBase = SampleSpriteGrad(v0, v1, v2, b, dbDx, dbDy, (uint)mc.meshImageIndex[0]);
        sampledBaseColor = lerp(sampledBaseColor, nextBase, spriteBlend);
    }

    float4 authored = ComputeAuthoredColor(mc, mat, v0, v1, v2, b, linearColor);
    float4 combinedColor = sampledBaseColor * authored;

    float3 normalWS = needTangent
                        ? ComputePerturbedWorldNormal(mc, isDeformed, v0, v1, v2, worldRotation, N, b, uv, ddxUv, ddyUv)
                        : N;

    float metallic = mat.pbrParams.x;
    float roughness = mat.pbrParams.y;
    if (HasTexture(textureMask, TEX_METAL_ROUGH_BIT))
    {
        float3 mrSample = SampleArrayGrad(uv, ddxUv, ddyUv, (uint)mc.meshImageIndex[1]).xyz;
        metallic *= mrSample.z;
        roughness *= mrSample.y;
    }

    metallic = saturate(metallic);
    roughness = saturate(roughness);

    float occlusion = 1.0f;
    if (HasTexture(textureMask, TEX_OCCLUSION_BIT))
    {
        float occlusionSample = SampleArrayGrad(uv, ddxUv, ddyUv, (uint)mc.meshImageIndex[3]).r;
        occlusion = lerp(1.0f, occlusionSample, mat.pbrParams.w);
    }

    float3 emissive = linearColor
                          ? SrgbToLinearHdr(mat.emissiveTransmission.xyz)
                          : mat.emissiveTransmission.xyz;
    if (HasTexture(textureMask, TEX_EMISSIVE_BIT))
    {
        float3 sampledEmissive = SampleArrayGrad(uv, ddxUv, ddyUv, (uint)mc.meshImageIndex[4]).xyz;
        if (spriteBlend > 0.0f)
        {
            float3 nextEmissive = SampleSpriteGrad(v0, v1, v2, b, dbDx, dbDy, (uint)mc.meshImageIndex[4]).xyz;
            sampledEmissive = lerp(sampledEmissive, nextEmissive, spriteBlend);
        }
        emissive *= sampledEmissive;
    }

    PS_OUTPUT_Gbuffer output;
    output.normal = float4(normalWS * 0.5f + 0.5f, 1.0f);
    output.albedo = float4(linearColor ? LinearToSrgb(combinedColor.xyz) : combinedColor.xyz, combinedColor.a);
    output.metRough = float4(occlusion, roughness, metallic, 0.0f);
    float nightEmissive = mat.attenuationColor.w;
    output.emissive = float4(emissive, nightEmissive > 0.5f ? 0.0f : 1.0f);
    output.transparency = 0.0f;

#ifndef GBUFFER_NO_VELOCITY
    output.velocity = ComputeClusterVelocity(mc, uniformMesh, isDeformed, v0, v1, v2, prevClip0, prevClip1, prevClip2, c0, c1, c2, b, combinedColor.a);
#endif

    return output;
}
#endif
