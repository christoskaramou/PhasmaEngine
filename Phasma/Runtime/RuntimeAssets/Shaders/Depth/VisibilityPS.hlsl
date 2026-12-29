#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"
#include "../Common/MaterialFlags.hlsl"
#include "../Common/Cutaway.hlsl"
#include "../Common/DeformedGeometry.hlsl"

static const uint PE_EDITOR_FLAG_BASE_COLOR_HAS_ZERO_ALPHA = 1024u;

#ifndef PE_SUBJECT_DEPTH
#include "SubjectDepth.hlsl"
#endif

[[vk::push_constant]] PushConstants_DepthPass pc;
[[vk::binding(0, 1)]] StructuredBuffer<Mesh_Constants> constants : register(t0, space1);
[[vk::binding(1, 1)]] SamplerState material_sampler : register(s1, space1);
[[vk::binding(0, 2)]] Texture2D pe_textures[] : register(t0, space100);

float4 SampleArray(float2 uv, uint index)
{
    if (index == 0xFFFFFFFF)
        return float4(1.0, 1.0, 1.0, 1.0);
    return pe_textures[NonUniformResourceIndex(index)].Sample(material_sampler, uv);
}

uint4 mainPS(PS_INPUT_Position_Uv_ID input) : SV_TARGET0
{
    const uint id = input.id;
#ifndef PE_SUBJECT_DEPTH
    if ((constants[id].editorFlags & PE_EDITOR_FLAG_CUTAWAY) != 0u)
    {
        if (PeSubjectHole(input.position.xyz, pc.cutawayParams.z))
            discard;

        uint2 size;
        subjectDepth.GetDimensions(size.x, size.y);
        if (constants[id].renderType == 1u && PeFadeHole(input.position.xy, input.alphaFactor, float(size.y)))
            discard;

        const PeCutaway cut = {pc.cutawayA, pc.cutawayB, pc.cutawayParams};
        if (PeCutawayHole(cut, input.position.xy, PeCutawayCoverage(cut, input.position.xy, input.position.z)))
            discard;
    }
#endif

    const uint e0 = GetAttributeAtVertex(input.visEligible, 0);
    const uint e1 = GetAttributeAtVertex(input.visEligible, 1);
    const uint e2 = GetAttributeAtVertex(input.visEligible, 2);
#ifdef OPENPBR_ACTIVE
    if (PeUsesGeneratedMask(constants[id]) && (e0 & e1 & e2) != 0u)
        discard;
#endif

    const bool needBaseColorAlpha = constants[id].alphaCut > 0.0f ||
                                    (constants[id].editorFlags & PE_EDITOR_FLAG_BASE_COLOR_HAS_ZERO_ALPHA) != 0u;
    float alpha = input.alphaFactor;
    if (needBaseColorAlpha && HasTexture(constants[id].textureMask, TEX_BASE_COLOR_BIT))
    {
        float4 sampledBase = SampleArray(input.uv, constants[id].meshImageIndex[0]);
        const float spriteBlend = saturate(input.spriteBlend);
        if (spriteBlend > 0.0f)
            sampledBase = lerp(sampledBase, SampleArray(input.nextUv, constants[id].meshImageIndex[0]), spriteBlend);
        alpha *= sampledBase.a;
    }

    // Same coverage as GBufferPS and the generated masks: zero alpha never covers, even at cutoff 0.
    if (alpha <= 0.0f || alpha < constants[id].alphaCut)
        discard;

    if ((e0 & e1 & e2) == 0u)
        return uint4(0u, 0u, 0u, 0u);

    return uint4(id + 1u,
                 GetAttributeAtVertex(input.vertexId, 0),
                 GetAttributeAtVertex(input.vertexId, 1),
                 GetAttributeAtVertex(input.vertexId, 2));
}
