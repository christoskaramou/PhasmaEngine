#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"
#include "../Common/MaterialFlags.hlsl"
#include "../Common/Cutaway.hlsl"

#if defined(PE_SUBJECT_DEPTH) && defined(OPENPBR_ACTIVE)
#include "../Common/DeformedGeometry.hlsl"
#endif

#ifndef PE_SUBJECT_DEPTH
#include "SubjectDepth.hlsl"
#endif

[[vk::push_constant]] PushConstants_DepthPass pc;
[[vk::binding(0, 1)]] StructuredBuffer<Mesh_Constants> constants : register(t0, space1);
[[vk::binding(1, 1)]] SamplerState material_sampler : register(s1, space1);
#ifdef PE_WEB_PROFILE
#include "../Common/WebMaterialTextures.hlsl"
#else
[[vk::binding(0, 2)]] Texture2D pe_textures[] : register(t0, space100);

float4 SampleArray(float2 uv, uint index)
{
    if (index == 0xFFFFFFFF)
        return float4(1.0, 1.0, 1.0, 1.0);
    return pe_textures[NonUniformResourceIndex(index)].Sample(material_sampler, uv);
}

float4 GetBaseColor(uint id, float2 uv)
{
    return SampleArray(uv, constants[id].meshImageIndex[0]);
}
#endif

void mainPS(PS_INPUT_Position_Uv_ID input)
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

#if defined(PE_SUBJECT_DEPTH) && defined(OPENPBR_ACTIVE)
    const uint e0 = GetAttributeAtVertex(input.visEligible, 0);
    const uint e1 = GetAttributeAtVertex(input.visEligible, 1);
    const uint e2 = GetAttributeAtVertex(input.visEligible, 2);
    if (PeUsesGeneratedMask(constants[id]) && (e0 & e1 & e2) != 0u)
        discard;
#endif

    float4 sampledBase = HasTexture(constants[id].textureMask, TEX_BASE_COLOR_BIT) ? GetBaseColor(id, input.uv) : float4(1.0f, 1.0f, 1.0f, 1.0f);
    const float spriteBlend = saturate(input.spriteBlend);
    if (spriteBlend > 0.0f && HasTexture(constants[id].textureMask, TEX_BASE_COLOR_BIT))
        sampledBase = lerp(sampledBase, GetBaseColor(id, input.nextUv), spriteBlend);
    // Same coverage as GBufferPS and the generated masks: zero alpha never covers, even at cutoff 0.
    float alpha = sampledBase.a * input.alphaFactor;
    if (alpha <= 0.0f || alpha < constants[id].alphaCut)
        discard;
}
