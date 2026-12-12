#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"
#include "../Common/MaterialFlags.hlsl"
#ifdef PE_GENERATED_MASK
#include "../Common/DeformedGeometry.hlsl"
#endif

[[vk::binding(0, 1)]] StructuredBuffer<Mesh_Constants> constants : register(t0, space1);
[[vk::binding(1, 1)]] SamplerState material_sampler : register(s1, space1);
[[vk::binding(0, 2)]] Texture2D pe_textures[] : register(t0, space100);

float4 SampleArray(float2 uv, uint index)
{
    if (index == 0xFFFFFFFFu)
        return float4(1.0f, 1.0f, 1.0f, 1.0f);

    return pe_textures[NonUniformResourceIndex(index)].Sample(material_sampler, uv);
}

void mainPS(PS_INPUT_Position_Uv_ID input)
{
    const uint id = input.id;
#ifdef PE_GENERATED_MASK
    // A MaterialX opacity mask casts through its module (VirtualShadowMapPass m_masks); triangles the module cannot
    // draw cast solid, as ShadowPass's mask fallback does.
    if (PeUsesGeneratedMask(constants[id]))
    {
        const uint e0 = GetAttributeAtVertex(input.visEligible, 0);
        const uint e1 = GetAttributeAtVertex(input.visEligible, 1);
        const uint e2 = GetAttributeAtVertex(input.visEligible, 2);
        if ((e0 & e1 & e2) != 0u)
            discard;

        return;
    }

#endif
    const bool hasBaseColor = HasTexture(constants[id].textureMask, TEX_BASE_COLOR_BIT);

    float4 sampledBase = hasBaseColor
                             ? SampleArray(input.uv, constants[id].meshImageIndex[0])
                             : float4(1.0f, 1.0f, 1.0f, 1.0f);

    const float spriteBlend = saturate(input.spriteBlend);
    if (spriteBlend > 0.0f && hasBaseColor)
        sampledBase = lerp(sampledBase, SampleArray(input.nextUv, constants[id].meshImageIndex[0]), spriteBlend);

    // Match DepthPS/VisibilityPS: zero alpha never covers, even at cutoff 0.
    const float alpha = sampledBase.a * input.alphaFactor;
    if (alpha <= 0.0f || alpha < constants[id].alphaCut)
        discard;
}
