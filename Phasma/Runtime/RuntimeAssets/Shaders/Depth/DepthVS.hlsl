#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"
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

#if defined(VISIBILITY) && defined(PE_DX12)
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
#include "../Compute/ClusterCommon.hlsl"
[[vk::binding(4, 0)]] ByteAddressBuffer GeometryBuffer;
[[vk::binding(5, 0)]] StructuredBuffer<MaterialGpuData> MaterialTable;
[[vk::binding(6, 0)]] ByteAddressBuffer MaterialBytes;
[[vk::binding(1, 1)]] SamplerState material_sampler : register(s1, space1);
[[vk::binding(0, 2)]] Texture2D pe_textures[] : register(t0, space100);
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

VS_OUTPUT_Position_Uv_ID PeDepthVertex(VS_INPUT_Depth input)
{
    VS_OUTPUT_Position_Uv_ID output;

    const uint id = input.id;
    output.id = id;
    const bool spriteFrameBlend = input.joints.w == SPRITE_FRAME_BLEND_MARKER;
    output.nextUv = spriteFrameBlend ? float2(asfloat(input.joints.x), asfloat(input.joints.y)) : input.uv;
    output.spriteBlend = spriteFrameBlend ? asfloat(input.joints.z) : 0.0f;

#ifdef VISIBILITY
#ifdef PE_DX12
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
                        material_sampler, input.uv, 0.0f);
                    vertex.position += PeSafeNormalize(vertex.normal) *
                                       PeComputeHeightOffset(hSample, useLuminance, dispScale);
                    clipPos = mul(float4(vertex.position, 1.0f), GetViewProjection());
                }
            }
#endif
            output.position = ApplyViewportYConvention(clipPos);
            output.uv = input.uv;
            output.alphaFactor = constants[id].baseColorAlpha;
            output.visEligible = 1u;
            return output;
        }
    }
#endif

    float3 localPosition = input.position;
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
                uint verticesOffset = asuint(pc.cutawayParams.w);
                float3 localNormal = asfloat(GeometryBuffer.Load3(verticesOffset + output.vertexId * 96u + 20u));
                float4 hSample = pe_textures[NonUniformResourceIndex(heightTexIdx)].SampleLevel(
                    material_sampler, input.uv, 0.0f);
                localPosition += PeSafeNormalize(localNormal) *
                                 PeComputeHeightOffset(hSample, useLuminance, dispScale);
            }
        }
    }
#endif

    float4x4 jointTransform = identity_mat;
    if (pc.jointsCount > 0 && !spriteFrameBlend)
    {
        float weightSum = input.weights[0] + input.weights[1] + input.weights[2] + input.weights[3];
        // Non-skinned nodes allocate no joint tail; zero weights keep them from loading past NodeGpuData.
        if (weightSum > 0.0)
        {
            jointTransform = mul(GetJointMatrix(id, input.joints[0]), input.weights[0]) +
                             mul(GetJointMatrix(id, input.joints[1]), input.weights[1]) +
                             mul(GetJointMatrix(id, input.joints[2]), input.weights[2]) +
                             mul(GetJointMatrix(id, input.joints[3]), input.weights[3]);
        }
    }

    float4x4 combinedMatrix = mul(jointTransform, GetMeshMatrix(id));
    float4x4 final = mul(combinedMatrix, GetViewProjection());

    // precise: GBufferVS repeats this maths and depth-tests EQUAL against it.
    precise float4 positionCS = mul(float4(localPosition, 1.0), final);
    output.position = ApplyViewportYConvention(positionCS);
    output.uv = input.uv;
    output.alphaFactor = constants[id].baseColorAlpha;

#ifdef VISIBILITY
    // A source vertex may be reconstructed only when raster and resolve use the same deformation.
    // Match the legacy skinning branch: older boneless cooked meshes can still carry weight 1.
    const float weightSum = input.weights[0] + input.weights[1] + input.weights[2] + input.weights[3];
    output.visEligible = (!spriteFrameBlend && pc.jointsCount > 0 && weightSum > 0.0) ? 0u : 1u;
#endif

    return output;
}

#ifndef PE_OPENPBR_MASK
VS_OUTPUT_Position_Uv_ID mainVS(VS_INPUT_Depth input)
{
    VS_OUTPUT_Position_Uv_ID output = PeDepthVertex(input);
    return output;
}
#endif
