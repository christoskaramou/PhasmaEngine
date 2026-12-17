#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"
#include "../Common/Wpo.hlsl"
#ifdef PE_SUBJECT_DEPTH
#include "../Common/Cutaway.hlsl"
#endif
#ifdef VISIBILITY
#include "../Common/DeformedGeometry.hlsl"
[[vk::binding(3, 0)]] ByteAddressBuffer pe_deformed;
#endif

// --- ByteAddressBuffer data ---
// PerFrameData                 -> 4 * sizeof(mat4)
// Constant Buffer indices      -> num of draw calls * sizeof(uint)
// for (num of draw calls)
//      NodeGpuData            -> sizeof(mat4) * 2  [worldMatrix, prevWorldMatrix]
// --- ByteAddressBuffer data ---

#ifdef PE_OPENPBR_MASK
[[vk::push_constant]] PushConstants_OpenPBRMask pc;
#else
[[vk::push_constant]] PushConstants_DepthPass pc;
#endif
[[vk::binding(0, 0)]] ByteAddressBuffer data;
[[vk::binding(1, 0)]] StructuredBuffer<Mesh_Constants> constants;

#if (defined(VISIBILITY) || defined(PE_CLUSTER_VERTEX_PULL)) && defined(PE_DX12)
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

// Set 0 keeps this away from DepthPS's unbounded textures[] table in set 1.
[[vk::binding(2, 0)]] StructuredBuffer<DrawIndexedIndirectCommand> IndirectAll;
#endif

#if defined(VISIBILITY) && defined(CLUSTER_DISPLACEMENT)
#include "../Common/MaterialFlags.hlsl"
[[vk::binding(5, 0)]] StructuredBuffer<MaterialGpuData> MaterialTable;
[[vk::binding(6, 0)]] ByteAddressBuffer MaterialBytes;
[[vk::binding(1, 1)]] SamplerState material_sampler : register(s1, space1);
[[vk::binding(0, 2)]] Texture2D pe_textures[] : register(t0, space100);
#endif

#if (defined(VISIBILITY) && defined(CLUSTER_DISPLACEMENT)) || defined(PE_CLUSTER_VERTEX_PULL)
#include "../Compute/ClusterCommon.hlsl"
[[vk::binding(4, 0)]] ByteAddressBuffer GeometryBuffer;
#endif

#ifdef PE_CLUSTER_VERTEX_PULL
[[vk::binding(7, 0)]] ByteAddressBuffer ClusterPositions;
[[vk::binding(8, 0)]] ByteAddressBuffer ClusterAttributes;

struct VS_INPUT_DepthPull
{
    uint id : PE_DRAW_ID;
    uint vertexId : SV_VertexID;
};
#define PE_DEPTH_VS_INPUT VS_INPUT_DepthPull
#else
#define PE_DEPTH_VS_INPUT VS_INPUT_Depth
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
float4x4 GetViewProjection()                  { return LoadMatrix(0); }
float4x4 GetMeshMatrix(uint id)               { return LoadMatrix(constants[id].meshDataOffset); }
float4x4 GetJointMatrix(uint id, uint index)
{
    return LoadMatrix(constants[id].meshDataOffset + MESH_DATA_SIZE + index * MATRIX_SIZE);
}

VS_OUTPUT_Position_Uv_ID PeDepthVertex(PE_DEPTH_VS_INPUT input)
{
    VS_OUTPUT_Position_Uv_ID output;

    const uint id = input.id;
    output.id = id;

#ifdef PE_CLUSTER_VERTEX_PULL
    Mesh_Constants mcPull = constants[id];
    const bool streamedClusterVerts = (mcPull.editorFlags & PE_EDITOR_FLAG_CLUSTER_STREAMED_VERTICES) != 0u;
#ifdef PE_DX12
    const uint pulledVid =
        streamedClusterVerts ? input.vertexId : (input.vertexId + uint(IndirectAll[id].vertexOffset));
#else
    const uint pulledVid = input.vertexId;
#endif
    float3 inPos;
    float2 inUv;
    uint4 inJoints;
    float4 inWeights;
    if (streamedClusterVerts)
    {
        float3 aabbMin = float3(mcPull.aabbMinX, mcPull.aabbMinY, mcPull.aabbMinZ);
        float3 aabbMax = float3(mcPull.aabbMaxX, mcPull.aabbMaxY, mcPull.aabbMaxZ);
        float dummySign = 1.0f;
        inPos = PeUnpackClusterPosition(ClusterPositions.Load2(pulledVid * 8u), aabbMin, aabbMax, dummySign);
        inUv = asfloat(ClusterAttributes.Load2(pulledVid * 20u + 8u));
        inJoints = uint4(0u, 0u, 0u, 0u);
        inWeights = float4(0.0f, 0.0f, 0.0f, 0.0f);
    }
    else
    {
        uint posOff = asuint(pc.padding0) + pulledVid * 52u;
        inPos = asfloat(GeometryBuffer.Load3(posOff + 0u));
        inUv = asfloat(GeometryBuffer.Load2(posOff + 12u));
        inJoints = GeometryBuffer.Load4(posOff + 20u);
        inWeights = asfloat(GeometryBuffer.Load4(posOff + 36u));
    }
#else
    float3 inPos = input.position;
    float2 inUv = input.uv;
    uint4 inJoints = input.joints;
    float4 inWeights = input.weights;
#endif

    const bool spriteFrameBlend = inJoints.w == SPRITE_FRAME_BLEND_MARKER;
    output.nextUv = spriteFrameBlend ? float2(asfloat(inJoints.x), asfloat(inJoints.y)) : inUv;
    output.spriteBlend = spriteFrameBlend ? asfloat(inJoints.z) : 0.0f;

#ifdef VISIBILITY
#ifdef PE_CLUSTER_VERTEX_PULL
    output.vertexId = pulledVid;
#elif defined(PE_DX12)
    output.vertexId = input.vertexId + uint(IndirectAll[id].vertexOffset);
#else
    output.vertexId = input.vertexId;
#endif
    if (!spriteFrameBlend && (constants[id].editorFlags & PE_EDITOR_FLAG_DEFORMED) != 0u)
    {
        PeDeformedVertex vertex;
        if (PeLoadDeformedVertex(pe_deformed, id, output.vertexId, vertex))
        {
            float4 clipPos = vertex.clip;
#ifdef CLUSTER_DISPLACEMENT
            Mesh_Constants mc = constants[id];
            if (mc.clusterBvhRootCount != 0u)
            {
                float dispScale = PeLoadDisplacementScale(mc, MaterialTable, MaterialBytes);
                bool useLuminance = false;
                uint heightTexIdx = (abs(dispScale) > 1e-6f)
                                        ? PeSelectHeightTextureIndex(mc, useLuminance)
                                        : 0xFFFFFFFFu;
                if (heightTexIdx != 0xFFFFFFFFu)
                {
                    float4 hSample = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(
                        material_sampler, inUv, 0.0f);
                    vertex.position += PeSafeNormalize(vertex.normal) *
                                       PeComputeHeightOffset(hSample, useLuminance, dispScale);
                    clipPos = mul(float4(vertex.position, 1.0f), GetViewProjection());
                }
            }
#endif
            output.position = ApplyViewportYConvention(clipPos);
            output.uv = inUv;
            output.alphaFactor = constants[id].baseColorAlpha;
            output.visEligible = 1u;
            return output;
        }
    }
#endif

    float3 localPosition = inPos;
#if defined(VISIBILITY) && defined(CLUSTER_DISPLACEMENT)
    if (!spriteFrameBlend)
    {
        Mesh_Constants mc = constants[id];
        if (mc.clusterBvhRootCount != 0u)
        {
            float dispScale = PeLoadDisplacementScale(mc, MaterialTable, MaterialBytes);
            bool useLuminance = false;
            uint heightTexIdx = (abs(dispScale) > 1e-6f)
                                    ? PeSelectHeightTextureIndex(mc, useLuminance)
                                    : 0xFFFFFFFFu;
            if (heightTexIdx != 0xFFFFFFFFu)
            {
                float3 localNormal;
#ifdef PE_CLUSTER_VERTEX_PULL
                if ((mc.editorFlags & PE_EDITOR_FLAG_CLUSTER_STREAMED_VERTICES) != 0u)
                {
                    localNormal = PeDecodeOctSnorm16(ClusterAttributes.Load(output.vertexId * 20u));
                }
                else
                {
                    uint verticesOffset = asuint(pc.cutawayParams.w);
                    localNormal = asfloat(GeometryBuffer.Load3(verticesOffset + output.vertexId * 96u + 20u));
                }
#else
                uint verticesOffset = asuint(pc.cutawayParams.w);
                localNormal = asfloat(GeometryBuffer.Load3(verticesOffset + output.vertexId * 96u + 20u));
#endif
                float4 hSample = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(
                    material_sampler, inUv, 0.0f);
                localPosition += PeSafeNormalize(localNormal) *
                                 PeComputeHeightOffset(hSample, useLuminance, dispScale);
            }
        }
    }
#endif

    float4x4 jointTransform = identity_mat;
    if (pc.jointsCount > 0 && !spriteFrameBlend)
    {
        float weightSum = inWeights[0] + inWeights[1] + inWeights[2] + inWeights[3];
        // Non-skinned nodes allocate no joint tail; zero weights keep them from loading past NodeGpuData.
        if (weightSum > 0.0)
        {
            jointTransform = mul(GetJointMatrix(id, inJoints[0]), inWeights[0]) +
                             mul(GetJointMatrix(id, inJoints[1]), inWeights[1]) +
                             mul(GetJointMatrix(id, inJoints[2]), inWeights[2]) +
                             mul(GetJointMatrix(id, inJoints[3]), inWeights[3]);
        }
    }

    Mesh_Constants mcDepth = constants[id];
    float4x4 combinedMatrix = mul(jointTransform, GetMeshMatrix(id));
    precise float4 positionCS;
    if (!spriteFrameBlend && (mcDepth.editorFlags & PE_EDITOR_FLAG_WPO) != 0u)
    {
        float4 wpoTime = PeLoadWpoTime(data);
        float3 wp = mul(float4(localPosition, 1.0f), combinedMatrix).xyz;
        wp += PeEvaluateWpoOffset(wp, localPosition, mcDepth, wpoTime.x, wpoTime.zw);
        positionCS = mul(float4(wp, 1.0f), GetViewProjection());
    }
    else
    {
        float4x4 final = mul(combinedMatrix, GetViewProjection());
        // precise: GBufferVS repeats this maths and depth-tests EQUAL against it.
        positionCS = mul(float4(localPosition, 1.0), final);
    }
    output.position = ApplyViewportYConvention(positionCS);
    output.uv = inUv;
    output.alphaFactor = constants[id].baseColorAlpha;

#ifdef VISIBILITY
    // A source vertex may be reconstructed only when raster and resolve use the same deformation.
    // Match the legacy skinning branch: older boneless cooked meshes can still carry weight 1.
    const float weightSum = inWeights[0] + inWeights[1] + inWeights[2] + inWeights[3];
    output.visEligible = (!spriteFrameBlend && pc.jointsCount > 0 && weightSum > 0.0) ? 0u : 1u;
#endif

    return output;
}

#ifndef PE_OPENPBR_MASK
VS_OUTPUT_Position_Uv_ID mainVS(PE_DEPTH_VS_INPUT input)
{
#ifdef PE_SUBJECT_DEPTH
    if ((constants[input.id].editorFlags & PE_EDITOR_FLAG_CUTAWAY_SUBJECT) == 0u)
    {
        VS_OUTPUT_Position_Uv_ID clipped = (VS_OUTPUT_Position_Uv_ID)0;
        clipped.position = float4(0.0f, 0.0f, -1.0f, 1.0f);
        return clipped;
    }
#endif

    VS_OUTPUT_Position_Uv_ID output = PeDepthVertex(input);
    return output;
}
#endif
