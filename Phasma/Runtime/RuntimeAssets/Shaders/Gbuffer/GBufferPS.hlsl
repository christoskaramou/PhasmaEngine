#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"
#include "../Common/MaterialFlags.hlsl"
#ifdef GBUFFER_GENERATED_MASK
#include "../Common/DeformedGeometry.hlsl"
#endif

[[vk::push_constant]] PushConstants_GBuffer pc;
[[vk::binding(0, 1)]] StructuredBuffer<Mesh_Constants> constants : register(t0, space1);
[[vk::binding(1, 1)]] SamplerState material_sampler : register(s1, space1);
[[vk::binding(2, 1)]] StructuredBuffer<MaterialGpuData> materialTable : register(t2, space1);
[[vk::binding(3, 1)]] ByteAddressBuffer materialBytes : register(t3, space1);

MaterialGpuData LoadMaterialFromBytes(uint byteOffset)
{
    MaterialGpuData m;
    m.baseColorFactor      = asfloat(materialBytes.Load4(byteOffset));
    m.emissiveTransmission = asfloat(materialBytes.Load4(byteOffset + 16));
    m.pbrParams            = asfloat(materialBytes.Load4(byteOffset + 32));
    m.transmissionVolume   = asfloat(materialBytes.Load4(byteOffset + 48));
    m.attenuationColor     = asfloat(materialBytes.Load4(byteOffset + 64));
    m.shadowTransmittance  = asfloat(materialBytes.Load4(byteOffset + 80));
    return m;
}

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

float4 GetBaseColor(uint id, float2 uv)          { return SampleArray(uv, constants[id].meshImageIndex[0]); }
float4 GetMetallicRoughness(uint id, float2 uv)  { return SampleArray(uv, constants[id].meshImageIndex[1]); }
float4 GetNormal(uint id, float2 uv)             { return SampleArray(uv, constants[id].meshImageIndex[2]); }
float4 GetOcclusion(uint id, float2 uv)          { return SampleArray(uv, constants[id].meshImageIndex[3]); }
float4 GetEmissive(uint id, float2 uv)           { return SampleArray(uv, constants[id].meshImageIndex[4]); }
#endif

PS_OUTPUT_Gbuffer mainPS(PS_INPUT_Gbuffer input)
{
    PS_OUTPUT_Gbuffer output;

    const uint id = input.id;
    const uint byteOff = constants[id].materialByteOffset;
    MaterialGpuData mat;
    if (byteOff != 0xFFFFFFFF)
        mat = LoadMaterialFromBytes(byteOff);
    else
        mat = materialTable[constants[id].materialId];

    float2 uv = input.uv;
    uint textureMask = constants[id].textureMask;

    const float spriteBlend = saturate(input.spriteBlend);
    float4 sampledBaseColor = HasTexture(textureMask, TEX_BASE_COLOR_BIT) ? GetBaseColor(id, uv) : float4(1.0f, 1.0f, 1.0f, 1.0f);
    if (spriteBlend > 0.0f && HasTexture(textureMask, TEX_BASE_COLOR_BIT))
        sampledBaseColor = lerp(sampledBaseColor, GetBaseColor(id, input.nextUv), spriteBlend);
    float4 authored = input.color * mat.baseColorFactor;
    if (pc.linearColor != 0) // vertex colour and factor are each sRGB-authored
        authored.rgb = SrgbToLinear(input.color.rgb) * SrgbToLinear(mat.baseColorFactor.rgb);
    float4 combinedColor    = sampledBaseColor * authored;

    bool generatedMask = false;
#ifdef GBUFFER_GENERATED_MASK
    const uint e0 = GetAttributeAtVertex(input.maskEligible, 0);
    const uint e1 = GetAttributeAtVertex(input.maskEligible, 1);
    const uint e2 = GetAttributeAtVertex(input.maskEligible, 2);
    generatedMask = PeUsesGeneratedMask(constants[id]) && (e0 & e1 & e2) != 0u;
#endif
    if (!generatedMask && (combinedColor.a <= 0.0f || combinedColor.a < mat.pbrParams.z))
        discard;

    float3 N = normalize(input.normal);
    float3 normalWS = N;
    if (HasTexture(textureMask, TEX_NORMAL_BIT))
    {
        float3 tangentNormal = GetNormal(id, uv).xyz;
        float3 T = normalize(input.tangent.xyz);
        T = normalize(T - dot(T, N) * N);
        float3 B = cross(N, T) * input.tangent.w;
        float3x3 TBN = float3x3(T, B, N);
        normalWS = normalize(mul(tangentNormal * 2.0 - 1.0, TBN));
    }

    float metallic = mat.pbrParams.x;
    float roughness = mat.pbrParams.y;
    if (HasTexture(textureMask, TEX_METAL_ROUGH_BIT))
    {
        float3 mrSample = GetMetallicRoughness(id, uv).xyz;
        metallic *= mrSample.z;
        roughness *= mrSample.y;
    }
    metallic = saturate(metallic);
    roughness = saturate(roughness);

    float occlusion = 1.0f;
    if (HasTexture(textureMask, TEX_OCCLUSION_BIT))
    {
        float occlusionSample = GetOcclusion(id, uv).r;
        occlusion = lerp(1.0f, occlusionSample, mat.pbrParams.w);
    }

    float3 emissive = pc.linearColor != 0 ? SrgbToLinearHdr(mat.emissiveTransmission.xyz) : mat.emissiveTransmission.xyz;
    if (HasTexture(textureMask, TEX_EMISSIVE_BIT))
    {
        float3 sampledEmissive = GetEmissive(id, uv).xyz;
        if (spriteBlend > 0.0f)
            sampledEmissive = lerp(sampledEmissive, GetEmissive(id, input.nextUv).xyz, spriteBlend);
        emissive *= sampledEmissive;
    }

    output.normal = float4(normalWS * 0.5f + 0.5f, 1.0f);
    // Mixed transparent draws share one depth-sorted list.
    bool glass = pc.passType == 2u || (pc.passType == 3u && constants[id].renderType == 4u);
    if (glass && mat.transmissionVolume.x > 0.0 && mat.transmissionVolume.y > 0.0)
    {
        float opticalDepth = mat.transmissionVolume.x / mat.transmissionVolume.y;
        float3 tint = pow(clamp(mat.attenuationColor.rgb, 1e-6, 1.0), opticalDepth);
        combinedColor.rgb *= pc.linearColor != 0 ? tint : LinearToSrgb(tint);
    }

    // 8-bit albedo keeps sRGB precision (Unreal's GBuffer base colour is an sRGB target); its readers decode it.
    output.albedo = float4(pc.linearColor != 0 ? LinearToSrgb(combinedColor.xyz) : combinedColor.xyz, combinedColor.a);
    float transmission = glass ? 1.0f : 0.0f;
    output.metRough = float4(occlusion, roughness, metallic, transmission);
    // attenuationColor.w = nightEmissive flag; alpha 0 marks the pixel for the
    // opaque lighting pass to fade emissive where direct light is strong.
    float nightEmissive = mat.attenuationColor.w;
    float emissionAlpha = pc.passType ? combinedColor.a : 1.0f;
    output.emissive = float4(emissive, nightEmissive > 0.5f ? 0.0f : emissionAlpha);
    output.transparency = pc.passType ? 1.0f : 0.0f;

#ifndef GBUFFER_NO_VELOCITY
    // Calculate the velocity
    // Ensure that the positions are in NDC space by dividing by the w component
    float2 currentNDC = input.positionCS.xy / input.positionCS.w;
    float2 previousNDC = input.prevPositionCS.xy / input.prevPositionCS.w;
    
    // Apply jitter correction to the NDC positions
    currentNDC -= float2(pc.projJitter.x, pc.projJitter.y);
    previousNDC -= float2(pc.prevProjJitter.x, pc.prevProjJitter.y);
    
    // Calculate the velocity in NDC space
    float2 velocityNDC = previousNDC - currentNDC;
    
    // Store the velocity in the output
    output.velocity = GBufferVelocity(velocityNDC, combinedColor.a >= 0.5f ? 1.0f : 0.0f);
#endif

    return output;
}
