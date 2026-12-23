#include "../Common/Structures.hlsl"
#include "ShadowCoverage.hlsl"
#include "../Common/Common.hlsl"
#include "../Common/Wpo.hlsl"
#ifdef PE_GENERATED_MASK
#include "../Common/DeformedGeometry.hlsl"
#endif
#ifdef PE_CLUSTER_VERTEX_PULL
#include "../Compute/ClusterCommon.hlsl"
#endif
#if defined(PE_VSM_ALPHA_CUT) && defined(PE_GENERATED_MASK)
#define PE_SHADOW_MASK_ELIGIBILITY 1
#endif

[[vk::push_constant]] PushConstants_Shadows pc;
[[vk::binding(0, 0)]] ByteAddressBuffer data;
[[vk::binding(1, 0)]] StructuredBuffer<Mesh_Constants> constants;

#ifdef PE_SHADOW_TINT
[[vk::binding(4, 0)]] StructuredBuffer<MaterialGpuData> materials;

// The tint maps keep the product of every surface's transmittance (blend dst * (1 - src)) and, in alpha, the depth of
// the surface nearest the light (MAX, reverse-Z), which CalculateShadows compares receivers against.
float4 mainTintPS(VS_OUTPUT_Position_Uv input) : SV_Target0
{
    return float4(1.0 - input.transmittance, input.position.z);
}
#endif

// Translucent meshes cast into the tint maps alone; the depth maps skip them. A mesh whose material has cast shadows
// off (editorFlags 0x100) casts into neither.
bool PeSkipsShadowCaster(Mesh_Constants mesh)
{
    if ((mesh.editorFlags & 256u) != 0u)
        return true;

    if (mesh.renderType == 3u && mesh.baseColorAlpha <= 0.0f)
        return true;

#ifdef PE_SHADOW_TINT
    return !PeCastsTint(mesh);
#else
    return PeCastsTint(mesh);
#endif
}

#if (defined(PE_SHADOW_MASK_ELIGIBILITY) || defined(PE_CLUSTER_VERTEX_PULL)) && defined(PE_DX12)
struct PeShadowDraw
{
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};
[[vk::binding(2, 0)]] StructuredBuffer<PeShadowDraw> IndirectAll;
#endif

#ifdef PE_CLUSTER_VERTEX_PULL
[[vk::binding(5, 0)]] ByteAddressBuffer GeometryBuffer;
[[vk::binding(6, 0)]] ByteAddressBuffer ClusterPositions;
[[vk::binding(7, 0)]] ByteAddressBuffer ClusterAttributes;
[[vk::binding(8, 0)]] cbuffer ShadowPullMeta
{
    uint shadowPullLodEnabled;
    uint shadowPullDrawCapacity;
    float shadowPullLodBias;
    uint shadowPullSkinnedInstancing;
    float4 shadowPullLodDistances;
    uint shadowPullClustersEnabled;
    float shadowPullClusterErrorPixels;
    float shadowPullClusterProjectionScale;
    uint shadowPullClusterOrthographic;
    uint shadowPullClusterNodeQueueCapacity;
    uint shadowPullClusterLeafQueueCapacity;
    uint shadowPullClusterDrawCapacity;
    uint shadowPullClusterSwQueueCapacity;
    uint shadowPullClusterViewportWidth;
    uint shadowPullClusterViewportHeight;
    uint shadowPullClusterVisBufferEnabled;
    uint shadowPullClusterStreamingEnabled;
    uint shadowPullClusterPageCount;
    uint shadowPullClusterPagePoolIndexBase;
    uint shadowPullPositionsOffset;
    uint shadowPullPad2;
};

struct VS_INPUT_ShadowPull
{
    uint id : PE_DRAW_ID;
    uint vertexId : SV_VertexID;
};
#define PE_SHADOW_VS_INPUT VS_INPUT_ShadowPull

void PePullShadowVertex(VS_INPUT_ShadowPull input,
                        out float3 outPos,
                        out float2 outUv,
                        out uint4 outJoints,
                        out float4 outWeights)
{
    Mesh_Constants mc = constants[input.id];
    // Match the root eligibility in ShadowCullCS: non-clustered casters in the same list keep mesh indices.
    const bool clusterCaster = (mc.renderType == 1u || mc.renderType == 2u) &&
                               (mc.editorFlags & 272u) == 0u && mc.clusterBvhRootCount != 0u;
    const bool streamedClusterVerts = shadowPullClustersEnabled != 0u && clusterCaster &&
                                      (mc.editorFlags & PE_EDITOR_FLAG_CLUSTER_STREAMED_VERTICES) != 0u;
#ifdef PE_DX12
    const uint vid = streamedClusterVerts ? input.vertexId : (input.vertexId + uint(IndirectAll[input.id].vertexOffset));
#else
    const uint vid = input.vertexId;
#endif
    if (streamedClusterVerts)
    {
        float3 aabbMin = float3(mc.aabbMinX, mc.aabbMinY, mc.aabbMinZ);
        float3 aabbMax = float3(mc.aabbMaxX, mc.aabbMaxY, mc.aabbMaxZ);
        float dummySign = 1.0f;
        outPos = PeUnpackClusterPosition(ClusterPositions.Load2(vid * 8u), aabbMin, aabbMax, dummySign);
#ifdef PE_VSM_ALPHA_CUT
        outUv = asfloat(ClusterAttributes.Load2(vid * 20u + 8u));
#else
        outUv = float2(0.0f, 0.0f);
#endif
        outJoints = uint4(0u, 0u, 0u, 0u);
        outWeights = float4(0.0f, 0.0f, 0.0f, 0.0f);
    }
    else
    {
        uint posOff = shadowPullPositionsOffset + vid * 52u;
        outPos = asfloat(GeometryBuffer.Load3(posOff + 0u));
        outUv = asfloat(GeometryBuffer.Load2(posOff + 12u));
        outJoints = GeometryBuffer.Load4(posOff + 20u);
        outWeights = asfloat(GeometryBuffer.Load4(posOff + 36u));
    }
}
#else
#define PE_SHADOW_VS_INPUT VS_INPUT_Depth
#endif

#ifdef PE_SHADOW_MASK_ELIGIBILITY
[[vk::binding(3, 0)]] ByteAddressBuffer pe_deformed;

bool PeShadowMaskEligible(PE_SHADOW_VS_INPUT input, float4 inWeights, uint4 inJoints)
{
    if (inJoints.w == SPRITE_FRAME_BLEND_MARKER)
        return true;

    if ((constants[input.id].editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u)
    {
        uint vertexId = input.vertexId;
#ifdef PE_DX12
        vertexId += uint(IndirectAll[input.id].vertexOffset);
#endif
        PeDeformedVertex deformed;
        if (PeLoadDeformedVertex(pe_deformed, input.id, vertexId, deformed))
            return true;
    }

    const float weightSum = inWeights[0] + inWeights[1] + inWeights[2] + inWeights[3];
    return !(pc.jointsCount > 0u && weightSum > 0.0);
}
#endif

static const uint MATRIX_SIZE = 64u;
static const uint MESH_DATA_SIZE = MATRIX_SIZE * 2u + 16u; // +16B: NodeGpuData render-visible/flags tail

float4x4 LoadMatrix(uint offset)
{
    float4x4 result;
    
    result[0] = asfloat(data.Load4(offset + 0 * 16));
    result[1] = asfloat(data.Load4(offset + 1 * 16));
    result[2] = asfloat(data.Load4(offset + 2 * 16));
    result[3] = asfloat(data.Load4(offset + 3 * 16));
    
    return result;
}

// Matrices
float4x4 GetMeshMatrix(uint id)               { return LoadMatrix(constants[id].meshDataOffset); }
float4x4 GetJointMatrix(uint id, uint index)  { return LoadMatrix(constants[id].meshDataOffset + MESH_DATA_SIZE + index * MATRIX_SIZE); }

struct ShadowVertex
{
    float3 position;
    float2 uv;
    uint4 joints;
    float4 weights;
};

ShadowVertex PeLoadShadowVertex(PE_SHADOW_VS_INPUT input)
{
    ShadowVertex vertex;
#ifdef PE_CLUSTER_VERTEX_PULL
    PePullShadowVertex(input, vertex.position, vertex.uv, vertex.joints, vertex.weights);
#else
    vertex.position = input.position;
    vertex.uv = input.uv;
    vertex.joints = input.joints;
    vertex.weights = input.weights;
#endif
    return vertex;
}

// A sprite frame blend stores its second frame in the joints, so it is never skinned or moved by WPO.
bool PeIsSpriteFrameBlend(ShadowVertex vertex)
{
    return vertex.joints.w == SPRITE_FRAME_BLEND_MARKER;
}

float4x4 PeShadowJointTransform(uint id, ShadowVertex vertex)
{
    if (pc.jointsCount == 0u || PeIsSpriteFrameBlend(vertex))
        return identity_mat;

    // Non-skinned nodes allocate no joint tail; zero weights keep them from loading past NodeGpuData.
    const float4 weights = vertex.weights;
    const float weightSum = weights[0] + weights[1] + weights[2] + weights[3];
    if (weightSum <= 0.0)
        return identity_mat;

    return mul(GetJointMatrix(id, vertex.joints[0]), weights[0]) +
           mul(GetJointMatrix(id, vertex.joints[1]), weights[1]) +
           mul(GetJointMatrix(id, vertex.joints[2]), weights[2]) +
           mul(GetJointMatrix(id, vertex.joints[3]), weights[3]);
}

float4 PeShadowClipPosition(uint id, ShadowVertex vertex)
{
    const Mesh_Constants mesh = constants[id];
    const float4x4 world = mul(PeShadowJointTransform(id, vertex), GetMeshMatrix(id));
    const bool hasWpo = !PeIsSpriteFrameBlend(vertex) && (mesh.editorFlags & PE_EDITOR_FLAG_WPO) != 0u;

    float4 positionCS;
    if (hasWpo)
    {
        const float4 wpoTime = PeLoadWpoTime(data);
        float3 worldPosition = mul(float4(vertex.position, 1.0f), world).xyz;
        worldPosition += PeEvaluateWpoOffset(worldPosition, vertex.position, mesh, wpoTime.x, wpoTime.zw);
        positionCS = mul(float4(worldPosition, 1.0f), pc.vp);
    }
    else
    {
        positionCS = mul(float4(vertex.position, 1.0), mul(world, pc.vp));
    }

    return ApplyViewportYConvention(positionCS);
}

// Outside the reverse-Z clip range: the caster's triangles are dropped.
static const float4 PE_CULLED_POSITION = float4(0.0, 0.0, -1.0, 1.0);

#ifdef PE_VSM_ALPHA_CUT
VS_OUTPUT_Position_Uv_ID mainVS(PE_SHADOW_VS_INPUT input)
{
    VS_OUTPUT_Position_Uv_ID output = (VS_OUTPUT_Position_Uv_ID)0;

    const uint id = input.id;
    output.id = id;
    output.alphaFactor = constants[id].baseColorAlpha;

    if (PeSkipsShadowCaster(constants[id]))
    {
        output.position = PE_CULLED_POSITION;
        return output;
    }

    const ShadowVertex vertex = PeLoadShadowVertex(input);
    output.uv = vertex.uv;
#ifdef PE_SHADOW_MASK_ELIGIBILITY
    // VsmAlphaCutPS leaves eligible triangles of generated-mask casters to the module's shadow pass.
    const bool maskEligible = PeUsesGeneratedMask(constants[id]) &&
                              PeShadowMaskEligible(input, vertex.weights, vertex.joints);
    output.visEligible = maskEligible ? 1u : 0u;
#endif

    const bool spriteFrameBlend = PeIsSpriteFrameBlend(vertex);
    output.nextUv = spriteFrameBlend ? asfloat(vertex.joints.xy) : vertex.uv;
    output.spriteBlend = spriteFrameBlend ? asfloat(vertex.joints.z) : 0.0f;
    output.position = PeShadowClipPosition(id, vertex);
    return output;
}
#else
VS_OUTPUT_Position_Uv mainVS(PE_SHADOW_VS_INPUT input)
{
    VS_OUTPUT_Position_Uv output = (VS_OUTPUT_Position_Uv)0;

    const uint id = input.id;

    if (PeSkipsShadowCaster(constants[id]))
    {
        output.position = PE_CULLED_POSITION;
        return output;
    }

#ifdef PE_SHADOW_TINT
    output.transmittance = materials[constants[id].materialId].shadowTransmittance.rgb;
#endif

#ifdef PE_GENERATED_MASK
    if (PeUsesGeneratedMask(constants[id]))
    {
        output.position = PE_CULLED_POSITION;
        return output;
    }
#endif

    const ShadowVertex vertex = PeLoadShadowVertex(input);
#ifndef PE_CLUSTER_VERTEX_PULL
    // Keep UV live: reflection derives the packed depth-stream stride from vertex inputs.
    output.uv = vertex.uv;
#endif
    output.position = PeShadowClipPosition(id, vertex);
    return output;
}
#endif
