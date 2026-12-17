#define PE_OPENPBR_SHADE 1
#include "Lighting.hlsl"

#if !defined(CLUSTER_TILE_BUCKET) || CLUSTER_TILE_BUCKET != 0
#define PE_VIS_SHADE_GEOM 1
#else
#define PE_VIS_SHADE_GEOM 0
#endif

#if !defined(CLUSTER_TILE_BUCKET) || CLUSTER_TILE_BUCKET == 2
#define PE_VIS_SHADE_FULL 1
#else
#define PE_VIS_SHADE_FULL 0
#endif

#if PE_VIS_SHADE_GEOM
#include "../Common/MaterialFlags.hlsl"
#if PE_VIS_SHADE_FULL
#include "../Common/DeformedGeometry.hlsl"
#include "../Common/Wpo.hlsl"
#endif
#include "../Compute/ClusterCommon.hlsl"

[[vk::binding(14, 0)]] Texture2D<uint4> pe_visibility;
#if PE_VIS_SHADE_FULL
[[vk::binding(15, 0)]] ByteAddressBuffer pe_geometry;
#endif
[[vk::binding(16, 0)]] ByteAddressBuffer pe_frameData;
[[vk::binding(17, 0)]] StructuredBuffer<Mesh_Constants> pe_constants;
[[vk::binding(18, 0)]] StructuredBuffer<MaterialGpuData> pe_materialTable;
[[vk::binding(19, 0)]] ByteAddressBuffer pe_materialBytes;
[[vk::binding(20, 0)]] ByteAddressBuffer pe_clusterPositions;
[[vk::binding(21, 0)]] ByteAddressBuffer pe_clusterAttributes;
[[vk::binding(22, 0)]] SamplerState pe_materialSampler;
#if PE_VIS_SHADE_FULL
[[vk::binding(23, 0)]] ByteAddressBuffer pe_deformed;
#endif

[[vk::binding(0, 4)]] Texture2D pe_textures[] : register(t0, space100);
#endif

struct PS_INPUT_ClusterVisShade
{
    float2 uv : TEXCOORD0;
    float4 position : SV_POSITION;
};

#if PE_VIS_SHADE_GEOM
struct VisVertex
{
    float3 position;
    float2 uv;
#if PE_VIS_SHADE_FULL
    float2 nextUv;
    float spriteBlend;
    float3 normal;
    float4 color;
#endif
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

VisVertex LoadVisVertex(uint vertexIndex,
                        Mesh_Constants mc,
                        bool needPosition,
                        bool needNormal,
                        bool needUv,
                        bool loadSprite)
{
    VisVertex v = (VisVertex)0;

#if !PE_VIS_SHADE_FULL
    (void)needPosition;
    (void)needNormal;
    (void)loadSprite;

    uint cv = uint(int(vertexIndex) + mc.clusterVertexDelta);
    float3 aabbMin = float3(mc.aabbMinX, mc.aabbMinY, mc.aabbMinZ);
    float3 aabbMax = float3(mc.aabbMaxX, mc.aabbMaxY, mc.aabbMaxZ);
    float dummySign = 1.0f;
    v.position = PeUnpackClusterPosition(pe_clusterPositions.Load2(cv * 8u), aabbMin, aabbMax, dummySign);

    uint ao = cv * 20u;
    if (needUv)
    {
        uint3 attrTail = pe_clusterAttributes.Load3(ao + 8u);
        v.uv = float2(asfloat(attrTail.x), asfloat(attrTail.y));
        v.colorPacked = attrTail.z;
    }
    else
    {
        v.colorPacked = pe_clusterAttributes.Load(ao + 16u);
    }

    return v;
#else
    if ((mc.editorFlags & PE_EDITOR_FLAG_CLUSTER_PACKED_VERTICES) != 0u)
    {
        uint cv = uint(int(vertexIndex) + mc.clusterVertexDelta);
        if (needPosition)
        {
            float3 aabbMin = float3(mc.aabbMinX, mc.aabbMinY, mc.aabbMinZ);
            float3 aabbMax = float3(mc.aabbMaxX, mc.aabbMaxY, mc.aabbMaxZ);
            float dummySign = 1.0f;
            v.position = PeUnpackClusterPosition(pe_clusterPositions.Load2(cv * 8u), aabbMin, aabbMax, dummySign);
        }

        uint ao = cv * 20u;
        if (needNormal)
        {
            uint4 attr0 = pe_clusterAttributes.Load4(ao);
            uint colorPacked = pe_clusterAttributes.Load(ao + 16u);
            v.normal = PeDecodeOctSnorm16(attr0.x);
            v.uv = needUv ? float2(asfloat(attr0.z), asfloat(attr0.w)) : float2(0.0f, 0.0f);
            v.colorPacked = colorPacked;
        }
        else if (needUv)
        {
            uint3 attrTail = pe_clusterAttributes.Load3(ao + 8u);
            v.uv = float2(asfloat(attrTail.x), asfloat(attrTail.y));
            v.colorPacked = attrTail.z;
        }
        else
        {
            v.colorPacked = pe_clusterAttributes.Load(ao + 16u);
        }

        return v;
    }

    uint o = pc.vertices_offset + vertexIndex * 96u;
    v.position = needPosition ? asfloat(pe_geometry.Load3(o + 0u)) : float3(0.0f, 0.0f, 0.0f);
    v.uv = needUv ? asfloat(pe_geometry.Load2(o + 12u)) : float2(0.0f, 0.0f);
    v.normal = needNormal ? asfloat(pe_geometry.Load3(o + 20u)) : float3(0.0f, 0.0f, 1.0f);
    v.color = asfloat(pe_geometry.Load4(o + 48u));

    if (loadSprite)
    {
        uint4 joints = pe_geometry.Load4(o + 64u);
        bool sprite = joints.w == SPRITE_FRAME_BLEND_MARKER;
        v.nextUv = sprite ? asfloat(joints.xy) : v.uv;
        v.spriteBlend = sprite ? saturate(asfloat(joints.z)) : 0.0f;
    }
    else
    {
        v.nextUv = v.uv;
        v.spriteBlend = 0.0f;
    }

    return v;
#endif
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

void ProjectStaticVisVertices(uint meshDataOffset,
                              bool isUniform,
                              float3 p0,
                              float3 p1,
                              float3 p2,
                              out precise float4 c0,
                              out precise float4 c1,
                              out precise float4 c2)
{
    if (isUniform)
    {
        float4x4 world = LoadFrameMatrixUniform(meshDataOffset);
        float4x4 vp = LoadFrameMatrixUniform(0u);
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

    float4x4 world = LoadFrameMatrix(meshDataOffset);
    float4x4 vp = LoadFrameMatrix(0u);
    float4x4 mvp = mul(world, vp);
    c0 = mul(float4(p0, 1.0f), mvp);
    c1 = mul(float4(p1, 1.0f), mvp);
    c2 = mul(float4(p2, 1.0f), mvp);
}

#if PE_VIS_SHADE_FULL
void ProjectFullVisVertices(Mesh_Constants mc,
                            bool isUniform,
                            float3 p0,
                            float3 p1,
                            float3 p2,
                            out precise float4 c0,
                            out precise float4 c1,
                            out precise float4 c2)
{
    if ((mc.editorFlags & PE_EDITOR_FLAG_WPO) == 0u)
    {
        ProjectStaticVisVertices(mc.meshDataOffset, isUniform, p0, p1, p2, c0, c1, c2);
        return;
    }

    float4x4 world = isUniform ? LoadFrameMatrixUniform(mc.meshDataOffset) : LoadFrameMatrix(mc.meshDataOffset);
    float4x4 vp = isUniform ? LoadFrameMatrixUniform(0u) : LoadFrameMatrix(0u);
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
}
#endif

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

#if PE_VIS_SHADE_FULL
    bool packedVerts = (mc.editorFlags & PE_EDITOR_FLAG_CLUSTER_PACKED_VERTICES) != 0u;
    if (packedVerts && (v0.colorPacked & v1.colorPacked & v2.colorPacked) == 0xFFFFFFFFu)
        return authored;

    float4 c0 = packedVerts ? PeUnpackRgba8(v0.colorPacked) : v0.color;
    float4 c1 = packedVerts ? PeUnpackRgba8(v1.colorPacked) : v1.color;
    float4 c2 = packedVerts ? PeUnpackRgba8(v2.colorPacked) : v2.color;
#else
    (void)mc;
    if ((v0.colorPacked & v1.colorPacked & v2.colorPacked) == 0xFFFFFFFFu)
        return authored;

    float4 c0 = PeUnpackRgba8(v0.colorPacked);
    float4 c1 = PeUnpackRgba8(v1.colorPacked);
    float4 c2 = PeUnpackRgba8(v2.colorPacked);
#endif

    float4 color = c0 * b.x + c1 * b.y + c2 * b.z;
    if (linearColor)
        color.rgb = SrgbToLinear(color.rgb);

    return authored * color;
}

float3 SafeNormalize(float3 v)
{
    float len2 = dot(v, v);
    return len2 > 1e-12 ? v * rsqrt(len2) : float3(0.0f, 0.0f, 0.0f);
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
        return float4(1.0f, 1.0f, 1.0f, 1.0f);

    if (WaveActiveAllEqual(index))
        return pe_textures[WaveReadLaneFirst(index)].SampleGrad(pe_materialSampler, uv, ddxUv, ddyUv);

    return pe_textures[NonUniformResourceIndex(index)].SampleGrad(pe_materialSampler, uv, ddxUv, ddyUv);
}

#if PE_VIS_SHADE_FULL
float4 SampleArrayLevel(float2 uv, uint index)
{
    if (index == 0xFFFFFFFFu)
        return float4(1.0f, 1.0f, 1.0f, 1.0f);

    if (WaveActiveAllEqual(index))
        return pe_textures[WaveReadLaneFirst(index)].SampleLevel(pe_materialSampler, uv, 0.0f);

    return pe_textures[NonUniformResourceIndex(index)].SampleLevel(pe_materialSampler, uv, 0.0f);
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
#endif
#endif

PS_OUTPUT_Color mainPS(PS_INPUT_ClusterVisShade input)
{
#if !PE_VIS_SHADE_GEOM
    PS_OUTPUT_Color skyOut = (PS_OUTPUT_Color)0;
    if ((pc.shadow_debug_mode & 0x800u) != 0u)
    {
        float skyDepth = DepthAt(Depth, sampler_Depth, input.uv);
        if (skyDepth == cb_camForward.w)
        {
            float3 samplePos = cb_orthographicCamera != 0u
                                   ? OrthoSkyDirection(input.uv)
                                   : normalize(GetPosFromUV(input.uv, skyDepth, cb_invViewProj) - cb_camPos.xyz);
            skyOut.color = float4(Cube.Sample(sampler_Cube, samplePos).xyz, 1.0f);
            return skyOut;
        }
    }

    discard;
    return skyOut;
#else
    uint4 vis = pe_visibility.Load(int3(input.position.xy, 0));
    if (vis.x == 0u)
    {
        if ((pc.shadow_debug_mode & 0x800u) != 0u)
        {
            float skyDepth = DepthAt(Depth, sampler_Depth, input.uv);
            if (skyDepth == cb_camForward.w)
            {
                float3 samplePos = cb_orthographicCamera != 0u
                                       ? OrthoSkyDirection(input.uv)
                                       : normalize(GetPosFromUV(input.uv, skyDepth, cb_invViewProj) - cb_camPos.xyz);
                PS_OUTPUT_Color skyOut;
                skyOut.color = float4(Cube.Sample(sampler_Cube, samplePos).xyz, 1.0f);
                return skyOut;
            }
        }

        discard;
        return (PS_OUTPUT_Color)0;
    }

    uint id = vis.x - 1u;
    bool uniformMesh = WaveActiveAllEqual(id);
    Mesh_Constants mc = LoadMeshConstants(id, uniformMesh);
    bool linearColor = cb_linearColor != 0u;
    bool openpbrActive = (pc.shadow_debug_mode & 0x400u) != 0u;

    if ((openpbrActive && (mc.editorFlags & 32u) != 0u) ||
        mc.clusterBvhRootCount == 0u ||
        (mc.renderType != 1u && mc.renderType != 2u) ||
        (mc.editorFlags & 20u) != 0u)
    {
        discard;
        return (PS_OUTPUT_Color)0;
    }

    float depth = DepthAt(Depth, sampler_Depth, input.uv);
    float3 worldPos = GetPosFromUV(input.uv, depth, cb_invViewProj);
    float3 normal = normalize(Normal.Load(int3(input.position.xy, 0)).xyz * 2.0f - 1.0f);

    uint textureMask = mc.textureMask;
    bool hasBaseColor = HasTexture(textureMask, TEX_BASE_COLOR_BIT);
    bool hasMetalRough = HasTexture(textureMask, TEX_METAL_ROUGH_BIT);
    bool hasOcclusion = HasTexture(textureMask, TEX_OCCLUSION_BIT);
#if PE_VIS_SHADE_FULL
    bool hasEmissive = HasTexture(textureMask, TEX_EMISSIVE_BIT);
    bool anyMaterialTex = hasBaseColor || hasMetalRough || hasOcclusion || hasEmissive;

    float dispScale = PeLoadDisplacementScale(mc, pe_materialTable, pe_materialBytes);
    bool useLuminance = false;
    uint heightTexIdx = (abs(dispScale) > 1e-6f) ? PeSelectHeightTextureIndex(mc, useLuminance) : 0xFFFFFFFFu;
    bool displaced = heightTexIdx != 0xFFFFFFFFu;
    bool needUv = anyMaterialTex || displaced;
    bool checkSprite = hasBaseColor || hasEmissive;

    bool isDeformed = (mc.editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u;
    VisVertex v0 = (VisVertex)0;
    VisVertex v1 = (VisVertex)0;
    VisVertex v2 = (VisVertex)0;
    precise float4 c0 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    precise float4 c1 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    precise float4 c2 = float4(0.0f, 0.0f, 0.0f, 1.0f);

    if (isDeformed)
    {
        PeDeformedVertex dv0;
        PeDeformedVertex dv1;
        PeDeformedVertex dv2;
        if (PeLoadDeformedVertex(pe_deformed, id, vis.y, dv0) &&
            PeLoadDeformedVertex(pe_deformed, id, vis.z, dv1) &&
            PeLoadDeformedVertex(pe_deformed, id, vis.w, dv2))
        {
            v0 = LoadVisVertex(vis.y, mc, false, false, needUv, checkSprite);
            v1 = LoadVisVertex(vis.z, mc, false, false, needUv, checkSprite && v0.spriteBlend > 0.0f);
            v2 = LoadVisVertex(vis.w, mc, false, false, needUv, checkSprite && v0.spriteBlend > 0.0f);
            v0.position = dv0.position;
            v1.position = dv1.position;
            v2.position = dv2.position;
            v0.normal = dv0.normal;
            v1.normal = dv1.normal;
            v2.normal = dv2.normal;
            c0 = dv0.clip;
            c1 = dv1.clip;
            c2 = dv2.clip;
        }
        else
        {
            isDeformed = false;
        }
    }

    if (!isDeformed)
    {
        v0 = LoadVisVertex(vis.y, mc, true, displaced, needUv, checkSprite);
        v1 = LoadVisVertex(vis.z, mc, true, displaced, needUv, checkSprite && v0.spriteBlend > 0.0f);
        v2 = LoadVisVertex(vis.w, mc, true, displaced, needUv, checkSprite && v0.spriteBlend > 0.0f);
    }

    if (displaced)
    {
        float4 h0 = SampleArrayLevel(v0.uv, heightTexIdx);
        float4 h1 = SampleArrayLevel(v1.uv, heightTexIdx);
        float4 h2 = SampleArrayLevel(v2.uv, heightTexIdx);
        v0.position += SafeNormalize(v0.normal) * PeComputeHeightOffset(h0, useLuminance, dispScale);
        v1.position += SafeNormalize(v1.normal) * PeComputeHeightOffset(h1, useLuminance, dispScale);
        v2.position += SafeNormalize(v2.normal) * PeComputeHeightOffset(h2, useLuminance, dispScale);
    }

    if (!isDeformed)
    {
        if (uniformMesh)
            ProjectFullVisVertices(mc, true, v0.position, v1.position, v2.position, c0, c1, c2);
        else
            ProjectFullVisVertices(mc, false, v0.position, v1.position, v2.position, c0, c1, c2);
    }
    else if (displaced)
    {
        float4x4 vp = uniformMesh ? LoadFrameMatrixUniform(0u) : LoadFrameMatrix(0u);
        c0 = mul(float4(v0.position, 1.0f), vp);
        c1 = mul(float4(v1.position, 1.0f), vp);
        c2 = mul(float4(v2.position, 1.0f), vp);
    }
#else
    bool anyMaterialTex = hasBaseColor || hasMetalRough || hasOcclusion;
    bool needUv = anyMaterialTex;

    VisVertex v0 = LoadVisVertex(vis.y, mc, true, false, needUv, false);
    VisVertex v1 = LoadVisVertex(vis.z, mc, true, false, needUv, false);
    VisVertex v2 = LoadVisVertex(vis.w, mc, true, false, needUv, false);
    precise float4 c0 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    precise float4 c1 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    precise float4 c2 = float4(0.0f, 0.0f, 0.0f, 1.0f);
    if (uniformMesh)
        ProjectStaticVisVertices(mc.meshDataOffset, true, v0.position, v1.position, v2.position, c0, c1, c2);
    else
        ProjectStaticVisVertices(mc.meshDataOffset, false, v0.position, v1.position, v2.position, c0, c1, c2);
#endif

    float2 invSize = 1.0f / max(pc.framebufferSize, float2(1.0f, 1.0f));
    float2 ndc = input.position.xy * invSize * 2.0f - 1.0f;
    float3 b;
    float3 dbDx = float3(0.0f, 0.0f, 0.0f);
    float3 dbDy = float3(0.0f, 0.0f, 0.0f);
    if (anyMaterialTex)
        PeClipBarycentricsAndDerivs(c0, c1, c2, ndc, invSize, b, dbDx, dbDy);
    else
        b = PeClipBarycentrics(c0, c1, c2, ndc);

    float2 uv = v0.uv * b.x + v1.uv * b.y + v2.uv * b.z;
    float2 ddxUv = v0.uv * dbDx.x + v1.uv * dbDx.y + v2.uv * dbDx.z;
    float2 ddyUv = v0.uv * dbDy.x + v1.uv * dbDy.y + v2.uv * dbDy.z;
#if PE_VIS_SHADE_FULL
    float spriteBlend = v0.spriteBlend;
#endif

    MaterialGpuData mat = LoadMaterial(mc, uniformMesh);

    float4 sampledBaseColor = float4(1.0f, 1.0f, 1.0f, 1.0f);
    if (hasBaseColor)
    {
        sampledBaseColor = SampleArrayGrad(uv, ddxUv, ddyUv, (uint)mc.meshImageIndex[0]);
#if PE_VIS_SHADE_FULL
        if (spriteBlend > 0.0f)
        {
            float4 nextBase = SampleSpriteGrad(v0, v1, v2, b, dbDx, dbDy, (uint)mc.meshImageIndex[0]);
            sampledBaseColor = lerp(sampledBaseColor, nextBase, spriteBlend);
        }
#endif
    }

    float4 authored = ComputeAuthoredColor(mc, mat, v0, v1, v2, b, linearColor);
    float4 combinedColor = sampledBaseColor * authored;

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

    float materialAO = 1.0f;
    if (hasOcclusion)
    {
        float occlusionSample = SampleArrayGrad(uv, ddxUv, ddyUv, (uint)mc.meshImageIndex[3]).r;
        materialAO = lerp(1.0f, occlusionSample, mat.pbrParams.w);
    }

    float3 emissive = linearColor
                          ? SrgbToLinearHdr(mat.emissiveTransmission.xyz)
                          : mat.emissiveTransmission.xyz;
#if PE_VIS_SHADE_FULL
    if (hasEmissive)
    {
        float3 sampledEmissive = SampleArrayGrad(uv, ddxUv, ddyUv, (uint)mc.meshImageIndex[4]).xyz;
        if (spriteBlend > 0.0f)
        {
            float3 nextEmissive = SampleSpriteGrad(v0, v1, v2, b, dbDx, dbDy, (uint)mc.meshImageIndex[4]).xyz;
            sampledEmissive = lerp(sampledEmissive, nextEmissive, spriteBlend);
        }

        emissive *= sampledEmissive;
    }
#endif

    Material material;
    material.albedo = combinedColor.xyz;
    material.roughness = roughness;
    material.metallic = metallic;
    material.F0 = lerp(0.04f, material.albedo, material.metallic);
    material.transmission = 0.0f;

    float screenAO = 1.0f;
    float3 bentNormal = normal;
    bool hasBentNormal = false;

    if (cb_ssao != 0u)
    {
        if ((cb_ssao & 2u) != 0u)
        {
            float4 aoSample = SampleAO(Ssao, sampler_Ssao, input.uv);
            screenAO = aoSample.a;
            if ((cb_ssao & 8u) != 0u)
            {
                float3 rawBent = aoSample.rgb * 2.0f - 1.0f;
                if (dot(rawBent, rawBent) > 1e-6f)
                {
                    bentNormal = normalize(rawBent);
                    hasBentNormal = true;
                }
            }
        }
        else
        {
            screenAO = SampleAO(Ssao, sampler_Ssao, input.uv).r;
        }
    }

    float occlusion = screenAO * materialAO;
    float3 multiBounceAlbedo = linearColor ? material.albedo : SrgbToLinear(material.albedo);
    float3 diffuseOcclusion = ((cb_ssao & 4u) != 0u)
                                  ? (GTAOMultiBounce(screenAO, multiBounceAlbedo) * materialAO)
                                  : occlusion.xxx;
    const float3 directOcclusion = materialAO.xxx;

    float3 V = cb_orthographicCamera != 0u
                   ? normalize(-cb_camForward.xyz)
                   : normalize(cb_camPos.xyz - worldPos);
    float specOcclusion = (hasBentNormal
                               ? ComputeBentSpecularOcclusion(reflect(-V, normal), bentNormal, screenAO, material.roughness)
                               : screenAO) *
                          materialAO;
    float3 fragColor = 0.0f;

    float NdV = clamp(dot(normal, V), 0.001f, 1.0f);
    float2 envBRDF = LutIBL.SampleLevel(sampler_LutIBL, float2(NdV, material.roughness), 0.0f).xy;
    float E_spec = envBRDF.x + envBRDF.y;
    float3 energyCompensation = 1.0f + material.F0 * (1.0f / max(E_spec, 0.001f) - 1.0f);

    PS_OUTPUT_Color output;

    if (cb_shadows != 0u)
    {
        DirectionalLight sun = LoadDirectionalLight(0);
        float3 sunDir = RotateVectorByQuat(float3(0.0f, 0.0f, -1.0f), sun.rotation);
        float viewDepth = max(0.0f, dot(worldPos - cb_camPos.xyz, cb_camForward.xyz));
        float3 shadowTint;
        float shadow = CalculateShadows(worldPos, viewDepth, dot(normal, -sunDir), normal, shadowTint);

        uint shadowDebugMode = pc.shadow_debug_mode & 0xFFu;
        if (shadowDebugMode == 1u)
        {
#ifndef PE_WEB_PROFILE
            if (vsmEnabled == 1u)
            {
                output.color = float4(VsmDebugColor(worldPos, 1u), 1.0f);
                return output;
            }
#endif
            int cascade = SelectShadowCascade(viewDepth);
            output.color = float4(cascade < 0 ? float3(0.08f, 0.08f, 0.08f) : ShadowCascadeDebugColor(cascade), 1.0f);
            return output;
        }

        if (shadowDebugMode == 2u)
        {
            output.color = float4(shadow * shadowTint, 1.0f);
            return output;
        }

        if (shadowDebugMode == 3u)
        {
#ifndef PE_WEB_PROFILE
            if (vsmEnabled == 1u)
            {
                output.color = float4(VsmDebugColor(worldPos, 3u), 1.0f);
                return output;
            }
#endif
            int cascade = SelectShadowCascade(viewDepth);
            output.color = float4(cascade < 0 ? float3(0.08f, 0.08f, 0.08f) : ShadowCascadeDebugColor(cascade), 1.0f);
            return output;
        }

        for (uint i = 0u; i < cb_numDirectionalLights; ++i)
        {
            DirectionalLight light = LoadDirectionalLight(i);
            float s = (i == 0u) ? shadow : 1.0f;
            if (i == 0u)
                light.color.rgb *= shadowTint;

            fragColor += DirectLight(light, material, worldPos, V, normal, directOcclusion, s, energyCompensation);
        }
    }
    else
    {
        for (uint i = 0u; i < cb_numDirectionalLights; ++i)
            fragColor += DirectLight(LoadDirectionalLight(i), material, worldPos, V, normal, directOcclusion, 1.0f, energyCompensation);
    }

    uint areaCount = cb_numAreaLights;
    uint areaBase = 0u;
    bool useAreaList = false;
    uint slice = 0u;
    if (cb_forwardPlus == 0u)
    {
        for (uint i = 0u; i < cb_numPointLights; ++i)
            fragColor += ComputePointLight(i, material, worldPos, V, normal, directOcclusion, energyCompensation);

        for (uint j = 0u; j < cb_numSpotLights; ++j)
            fragColor += ComputeSpotLight(j, material, worldPos, V, normal, directOcclusion, energyCompensation);
    }
    else if (cb_numPointLights != 0u || cb_numSpotLights != 0u || cb_numAreaLights != 0u)
    {
        uint forwardPlusTileIndex = ForwardPlusTileIndex(input.uv);
        uint forwardPlusListBase = ForwardPlusListBase(forwardPlusTileIndex);
        uint4 forwardPlusTileData = ForwardPlusTileLightData[forwardPlusTileIndex];

        slice = asuint(distance(cb_camPos.xyz, worldPos)) >> 23;
        useAreaList = (forwardPlusTileData.z & 4u) == 0u;
        if (useAreaList)
        {
            uint2 counts = ForwardPlusTileCounts();
            areaBase = ForwardPlusListBase(counts.x * counts.y) + forwardPlusTileIndex * 32u;
            areaCount = forwardPlusTileData.z >> 8;
        }

        if ((forwardPlusTileData.z & 1u) != 0u)
        {
            for (uint i = 0u; i < cb_numPointLights; ++i)
                fragColor += ComputePointLight(i, material, worldPos, V, normal, directOcclusion, energyCompensation);
        }
        else
        {
            for (uint i = 0u; i < forwardPlusTileData.x; ++i)
            {
                uint entry = ForwardPlusPointLightIndices[forwardPlusListBase + i];
                if (!ClusterContains(entry, slice))
                    continue;

                fragColor += ComputePointLight(entry & 65535u,
                                               material,
                                               worldPos,
                                               V,
                                               normal,
                                               directOcclusion,
                                               energyCompensation);
            }
        }

        if ((forwardPlusTileData.z & 2u) != 0u)
        {
            for (uint j = 0u; j < cb_numSpotLights; ++j)
                fragColor += ComputeSpotLight(j, material, worldPos, V, normal, directOcclusion, energyCompensation);
        }
        else
        {
            for (uint j = 0u; j < forwardPlusTileData.y; ++j)
            {
                uint entry = ForwardPlusSpotLightIndices[forwardPlusListBase + j];
                if (!ClusterContains(entry, slice))
                    continue;

                fragColor += ComputeSpotLight(entry & 65535u,
                                               material,
                                               worldPos,
                                               V,
                                               normal,
                                               directOcclusion,
                                               energyCompensation);
            }
        }
    }

    for (uint k = 0u; k < areaCount; ++k)
    {
        uint index = k;
        if (useAreaList)
        {
            uint entry = ForwardPlusSpotLightIndices[areaBase + k];
            if (!ClusterContains(entry, slice))
                continue;

            index = entry & 65535u;
        }

        fragColor += ComputeAreaLight(index, material, worldPos, V, normal, directOcclusion, energyCompensation);
    }

    float4 indirect = ProbeLighting(worldPos, normal);
    if (cb_screenProbes != 0u)
    {
        float4 screen = ScreenProbeIrradianceAt(input.uv);
        float weight = lerp(indirect.a, 1.0f, screen.a);
        indirect.rgb = weight > 0.0f ? lerp(indirect.rgb * indirect.a, screen.rgb, screen.a) / weight : 0.0f.xxx;
        indirect.a = weight;
    }

    float indirectWeight = gi_intensity > 0.0f ? indirect.a : 0.0f;
    if (indirectWeight > 0.0f)
    {
        float3 diffuseWeight = max(0.0f, 1.0f - (material.F0 * envBRDF.x + envBRDF.y) * energyCompensation) *
                               (1.0f - material.metallic);
        const float3 indirectOcclusion = cb_screenProbes != 0u ? materialAO.xxx : diffuseOcclusion;
        fragColor += indirect.rgb * material.albedo * diffuseWeight * indirectOcclusion * (gi_intensity * indirectWeight / PI);
    }

    float cubeSpecular = 1.0f;
    if (cb_reflections != 0u)
    {
        float4 reflection = ScreenReflectionsAt(input.uv);
        if (reflection.a != 0.0)
        {
            cubeSpecular = ReflectionEnvironmentWeight(reflection.a, material.roughness);
            const float3 reflected = reflection.rgb * (material.F0 * envBRDF.x + envBRDF.y);
            fragColor += reflected * energyCompensation * specOcclusion * (1.0 - cubeSpecular);
        }
    }

    if (cb_IBL != 0u)
    {
        float3 ibl = ImageBasedLighting(material,
                                        normal,
                                        V,
                                        Cube,
                                        sampler_Cube,
                                        envBRDF,
                                        diffuseOcclusion,
                                        specOcclusion,
                                        bentNormal,
                                        1.0f - indirectWeight,
                                        cubeSpecular);
        fragColor += ibl * cb_IBL_intensity;
    }

    if (mat.attenuationColor.w > 0.5f)
        emissive *= 1.0f - saturate(dot(fragColor, float3(0.2126f, 0.7152f, 0.0722f)) * 4.0f);

    output.color.rgb = fragColor + emissive;
    output.color.a = 1.0f;

    if (cb_fogDensity > 0.0f)
    {
        float dist = length(worldPos - cb_camPos.xyz);
        float fogAmount = 1.0f - exp(-max(dist - cb_fogStart, 0.0f) * cb_fogDensity);
        float3 fogDir = cb_orthographicCamera != 0u ? OrthoSkyDirection(input.uv) : -V;
        float3 fogColor = Cube.SampleLevel(sampler_Cube, fogDir, 2.0f).xyz;
        output.color.rgb = lerp(output.color.rgb, fogColor, fogAmount);
    }

    return output;
#endif
}
