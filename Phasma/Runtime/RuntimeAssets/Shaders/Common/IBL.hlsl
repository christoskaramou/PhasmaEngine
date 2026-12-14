#ifndef IBL_H_
#define IBL_H_

// Jimenez et al. SIGGRAPH 2016: colored multi-bounce ambient occlusion approximation.
float3 GTAOMultiBounce(float visibility, float3 albedo)
{
    float3 a = 2.0404f * albedo - 0.3324f;
    float3 b = -4.7951f * albedo + 0.6417f;
    float3 c = 2.7552f * albedo + 0.6903f;
    return saturate(max(visibility.xxx, ((visibility * a + b) * visibility + c) * visibility));
}

// Lagarde & de Rousiers (Moving Frostbite to PBR) specular occlusion evaluated along the bent normal.
float ComputeBentSpecularOcclusion(float3 R, float3 bentNormal, float ao, float roughness)
{
    if (ao <= 0.0f)
        return 0.0f;

    float rdotB = saturate(dot(R, bentNormal));
    float alpha = roughness * roughness;
    return saturate(pow(max(rdotB + ao, 1e-4f), exp2(-16.0f * alpha - 1.0f)) - 1.0f + ao);
}

float4 SampleAO(Texture2D tex, SamplerState samp, float2 uv)
{
#ifdef PE_WEB_PROFILE
    uint width, height;
    tex.GetDimensions(width, height);
    return tex.Load(int3(clamp(int2(uv * float2(width, height)), int2(0, 0), int2(int(width) - 1, int(height) - 1)), 0));
#else
    return tex.SampleLevel(samp, uv, 0);
#endif
}

// https://blog.selfshadow.com/publications/s2017-shading-course/imageworks/s2017_pbs_imageworks_sheen.pdf
float3 ComputeIBL_Common(
    float3 diffuseNormal,
    float3 N,
    float3 V,
    float3 albedo,
    float metallic,
    float roughness,
    float3 F0,
    float3 diffuseOcclusion,
    float specularOcclusion,
    TextureCube texCube, SamplerState samplerCube,
    float2 envBRDF, float diffuseWeight = 1.0, float specularWeight = 1.0)
{
    float NdotV = saturate(dot(N, V));
    float3 R = reflect(-V, N);

    float E_spec = envBRDF.x + envBRDF.y;
    float3 energyCompensation = 1.0 + F0 * (1.0 / max(E_spec, 0.001) - 1.0);
    float3 Ess = F0 * envBRDF.x + envBRDF.y;
    float3 Fr = Ess * energyCompensation;

    float3 kS = Fr;
    float3 kD = (1.0 - kS) * (1.0 - metallic);

    float w, h, l;
    texCube.GetDimensions(0, w, h, l);

    float3 irradiance = texCube.SampleLevel(samplerCube, diffuseNormal, max(0, l - 3)).rgb;
    float3 diffuse = irradiance * albedo * diffuseOcclusion;

    // Specular (Reflection)
    float mip = roughness * max(0, l - 1);
    float3 prefilteredColor = texCube.SampleLevel(samplerCube, R, mip).rgb;

    float3 specular = prefilteredColor * kS * specularOcclusion;

    return kD * diffuse * diffuseWeight + specular * specularWeight;
}

float3 ComputeIBL_Common(
    float3 N,
    float3 V,
    float3 albedo,
    float metallic,
    float roughness,
    float3 F0,
    float occlusion,
    TextureCube texCube, SamplerState samplerCube,
    float2 envBRDF, float diffuseWeight = 1.0, float specularWeight = 1.0)
{
    return ComputeIBL_Common(
        N, N, V, albedo, metallic, roughness, F0, occlusion.xxx, occlusion,
        texCube, samplerCube, envBRDF, diffuseWeight, specularWeight);
}

#endif // IBL_H_
