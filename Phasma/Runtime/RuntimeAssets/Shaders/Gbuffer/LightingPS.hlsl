#include "Lighting.hlsl"
#ifdef PE_LAYER_LIGHTING
#include "Transmission.hlsl"
[[vk::binding(28, 0)]] Texture2D<float4> weightedColor;
[[vk::binding(29, 0)]] Texture2D<float4> weightedEmission;
#endif

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    PS_OUTPUT_Color output;

    if (pc.passType && Transparency.Sample(sampler_Transparency, input.uv).x < 0.5f)
        discard;

    float depth = DepthAt(Depth, sampler_Depth, input.uv);

#ifdef PE_LAYER_LIGHTING
    // Previous layers retain their TAA mask. Shade only samples this draw replaced.
    if (pc.passType == 4u && depth == pe_behindDepth.Load(int3(input.uv * pc.framebufferSize, 0)))
        discard;
#endif

    // The clear value depends on the camera depth convention.
    if (depth == cb_camForward.w)
    {
        // No need to re-sample skybox for transparent pass
        if (pc.passType)
            discard;

        // Skybox
        float3 samplePos = cb_orthographicCamera != 0u
                               ? OrthoSkyDirection(input.uv)
                               : normalize(GetPosFromUV(input.uv, depth, cb_invViewProj) - cb_camPos.xyz);
        output.color     = float4(Cube.Sample(sampler_Cube, samplePos).xyz, 1.0);

        return output;
    }

    // Thin cluster resolve writes zero normal alpha. Ordinary albedo alpha can round to zero in RGBA8.
    float4 normalSample = Normal.Sample(sampler_Normal, input.uv);
    if (pc.passType == 0u && (pc.shadow_debug_mode & 0x200u) != 0u && normalSample.a <= 0.0f)
        discard;

    float4 albedo = Albedo.Sample(sampler_Albedo, input.uv);
    if (cb_linearColor != 0)
        albedo.rgb = SrgbToLinear(albedo.rgb);

    float3 normal    = normalize(normalSample.xyz * 2.0 - 1.0);
    float4 metRough  = MetRough.Sample(sampler_MetRough, input.uv);
    float4 emissionSample = Emission.Sample(sampler_Emission, input.uv);
    float3 emmission = emissionSample.xyz;
    float3 wolrdPos  = GetPosFromUV(input.uv, depth, cb_invViewProj);

#ifdef PE_LAYER_LIGHTING
    if (pc.passType == 3u)
    {
        int3 location = int3(input.uv * pc.framebufferSize, 0);
        float4 sum = weightedColor.Load(location);
        float4 emission = weightedEmission.Load(location);
        if (sum.a > 0.0)
        {
            albedo = float4(sum.rgb / sum.a, 1.0 - exp2(-emission.a));
            emmission = emission.rgb / sum.a;
        }
    }
#endif

    Material material;
    material.albedo    = albedo.xyz;
    material.roughness = metRough.y;
    material.metallic  = metRough.z;
    material.F0        = lerp(0.04f, material.albedo, material.metallic);
    material.transmission = metRough.w;

    // Ambient
    float materialAO = metRough.x;
    float screenAO = 1.0f;
    float3 bentNormal = normal;
    bool hasBentNormal = false;

    // Both AO targets describe opaque depth and normals, before transparent G-buffer writes.
    if (cb_ssao != 0u && pc.passType == 0u)
    {
        float4 aoSample = SampleAO(Ssao, sampler_Ssao, input.uv);
        if ((cb_ssao & 2u) != 0u)
        {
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
            screenAO = aoSample.r;
        }
    }

    float occlusion = screenAO * materialAO;
    float3 multiBounceAlbedo = cb_linearColor != 0u ? material.albedo : SrgbToLinear(material.albedo);
    float3 diffuseOcclusion = (pc.passType == 0u && (cb_ssao & 4u) != 0u)
                                  ? (GTAOMultiBounce(screenAO, multiBounceAlbedo) * materialAO)
                                  : occlusion.xxx;
    const float3 directOcclusion = materialAO.xxx;

    float3 V = cb_orthographicCamera != 0u
                   ? normalize(-cb_camForward.xyz)
                   : normalize(cb_camPos.xyz - wolrdPos);
    float specOcclusion = (hasBentNormal
                               ? ComputeBentSpecularOcclusion(reflect(-V, normal), bentNormal, screenAO, material.roughness)
                               : screenAO) *
                          materialAO;
    float3 fragColor = 0.0;

    // Energy Compensation (Multi-Scattering)
    float NdV = clamp(dot(normal, V), 0.001, 1.0);
    float2 envBRDF = LutIBL.Sample(sampler_LutIBL, float2(NdV, material.roughness)).xy;
    float E_spec = envBRDF.x + envBRDF.y;
    float3 energyCompensation = 1.0 + material.F0 * (1.0 / max(E_spec, 0.001) - 1.0);

    if (cb_shadows)
    {
        // Shadow only for the first directional light for now, or need to handle cascades for multiple
        DirectionalLight sun = LoadDirectionalLight(0);
        float3 sunDir = RotateVectorByQuat(float3(0, 0, -1), sun.rotation);
        float viewDepth = max(0.0f, dot(wolrdPos - cb_camPos.xyz, cb_camForward.xyz));
        float3 shadowTint;
        float shadow = CalculateShadows(wolrdPos, viewDepth, dot(normal, -sunDir), normal, shadowTint);

        uint shadowDebugMode = pc.shadow_debug_mode & 0xFFu;
        if (shadowDebugMode == 1u)
        {
#ifndef PE_WEB_PROFILE
            if (vsmEnabled == 1u)
            {
                output.color = float4(VsmDebugColor(wolrdPos, 1u), 1.0f);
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
                output.color = float4(VsmDebugColor(wolrdPos, 3u), 1.0f);
                return output;
            }
#endif
            int cascade = SelectShadowCascade(viewDepth);
            output.color = float4(cascade < 0 ? float3(0.08f, 0.08f, 0.08f) : ShadowCascadeDebugColor(cascade), 1.0f);
            return output;
        }

        for (uint i = 0; i < cb_numDirectionalLights; ++i)
        {
            DirectionalLight light = LoadDirectionalLight(i);
            // Use shadow only for the first one for now or all if they share shadow map (unlikely)
            float s = (i == 0) ? shadow : 1.0;
            if (i == 0)
                light.color.rgb *= shadowTint;

            fragColor += DirectLight(light, material, wolrdPos, V, normal, directOcclusion, s, energyCompensation);
        }
    }
    else
    {
         for (uint i = 0; i < cb_numDirectionalLights; ++i)
            fragColor += DirectLight(LoadDirectionalLight(i), material, wolrdPos, V, normal, directOcclusion, 1.0, energyCompensation);
    }

    uint areaCount = cb_numAreaLights;
    uint areaBase = 0u;
    bool useAreaList = false;
    uint slice = 0u;
    if (cb_forwardPlus == 0u)
    {
        for (uint i = 0; i < cb_numPointLights; ++i)
            fragColor += ComputePointLight(i, material, wolrdPos, V, normal, directOcclusion, energyCompensation);

        for (uint j = 0; j < cb_numSpotLights; ++j)
            fragColor += ComputeSpotLight(j, material, wolrdPos, V, normal, directOcclusion, energyCompensation);
    }
    else if (cb_numPointLights != 0u || cb_numSpotLights != 0u || cb_numAreaLights != 0u)
    {
        uint forwardPlusTileIndex = ForwardPlusTileIndex(input.uv);
        uint forwardPlusListBase = ForwardPlusListBase(forwardPlusTileIndex);
        uint4 forwardPlusTileData = ForwardPlusTileLightData[forwardPlusTileIndex];

        slice = asuint(distance(cb_camPos.xyz, wolrdPos)) >> 23;
        useAreaList = (forwardPlusTileData.z & 4u) == 0u;
        if (useAreaList)
        {
            uint2 counts = ForwardPlusTileCounts();
            areaBase = ForwardPlusListBase(counts.x * counts.y) + forwardPlusTileIndex * 32u;
            areaCount = forwardPlusTileData.z >> 8;
        }

        if ((forwardPlusTileData.z & 1u) != 0u)
        {
            for (uint i = 0; i < cb_numPointLights; ++i)
                fragColor += ComputePointLight(i, material, wolrdPos, V, normal, directOcclusion, energyCompensation);
        }
        else
        {
            for (uint i = 0; i < forwardPlusTileData.x; ++i)
            {
                uint entry = ForwardPlusPointLightIndices[forwardPlusListBase + i];
                if (!ClusterContains(entry, slice))
                    continue;

                fragColor += ComputePointLight(entry & 65535u,
                                               material,
                                               wolrdPos,
                                               V,
                                               normal,
                                               directOcclusion,
                                               energyCompensation);
            }
        }

        if ((forwardPlusTileData.z & 2u) != 0u)
        {
            for (uint j = 0; j < cb_numSpotLights; ++j)
                fragColor += ComputeSpotLight(j, material, wolrdPos, V, normal, directOcclusion, energyCompensation);
        }
        else
        {
            for (uint j = 0; j < forwardPlusTileData.y; ++j)
            {
                uint entry = ForwardPlusSpotLightIndices[forwardPlusListBase + j];
                if (!ClusterContains(entry, slice))
                    continue;

                fragColor += ComputeSpotLight(entry & 65535u,
                                               material,
                                               wolrdPos,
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

        fragColor += ComputeAreaLight(index, material, wolrdPos, V, normal, directOcclusion, energyCompensation);
    }

    float4 indirect = ProbeLighting(wolrdPos, normal);
    if (cb_screenProbes != 0 && pc.passType == 0)
    {
        // Screen probes replace world probes where they cover the pixel.
        float4 screen = ScreenProbeIrradianceAt(input.uv);
        float weight = lerp(indirect.a, 1.0, screen.a);
        indirect.rgb = weight > 0.0 ? lerp(indirect.rgb * indirect.a, screen.rgb, screen.a) / weight : 0.0.xxx;
        indirect.a = weight;
    }
    float indirectWeight = gi_intensity > 0.0 ? indirect.a : 0.0;
    if (indirectWeight > 0.0)
    {
        float3 diffuseWeight = max(0.0, 1.0 - (material.F0 * envBRDF.x + envBRDF.y) * energyCompensation) * (1.0 - material.metallic);
        // Screen probe irradiance carries its own short-range AO (ScreenProbeResolve.hlsl), as Lumen's replaces SSAO.
        const float3 indirectOcclusion = cb_screenProbes != 0 && pc.passType == 0 ? materialAO.xxx : diffuseOcclusion;
        fragColor += indirect.rgb * material.albedo * diffuseWeight * indirectOcclusion * (gi_intensity * indirectWeight / PI);
    }

    // Keep the environment separate so IBL intensity only scales the cubemap.
    float cubeSpecular = 1.0;
    if (cb_reflections != 0 && pc.passType == 0)
    {
        float4 reflection = ScreenReflectionsAt(input.uv);
        if (reflection.a != 0.0)
        {
            cubeSpecular = ReflectionEnvironmentWeight(reflection.a, material.roughness);
            const float3 reflected = reflection.rgb * (material.F0 * envBRDF.x + envBRDF.y);
            fragColor += reflected * energyCompensation * specOcclusion * (1.0 - cubeSpecular);
        }
    }
    // Image Based Lighting
    if (cb_IBL)
    {
        float3 ibl = ImageBasedLighting(material, normal, V, Cube, sampler_Cube, envBRDF, diffuseOcclusion, specOcclusion, bentNormal, 1.0 - indirectWeight, cubeSpecular);
        fragColor += ibl * cb_IBL_intensity;
    }

    float transmissionWeight = saturate(material.transmission);
    if (transmissionWeight > 0.0f)
    {
        float3 incident = -V;
        float3 normalOffset = normal - incident * dot(normal, incident);
        float3 transmissionDir = normalize(incident + normalOffset * 0.18f);

        float cubeWidth, cubeHeight, cubeLevels;
        Cube.GetDimensions(0, cubeWidth, cubeHeight, cubeLevels);
        float transmissionMip = material.roughness * material.roughness * max(0.0f, cubeLevels - 1.0f);
        float3 transmitted = Cube.SampleLevel(sampler_Cube, transmissionDir, transmissionMip).rgb * material.albedo;
#ifdef PE_LAYER_LIGHTING
        float3 behind;
        if (pc.passType == 4u && TransmissionSample(uint2(input.uv * pc.framebufferSize), depth, wolrdPos, normal, V, 1.5, behind))
            transmitted = behind * material.albedo;
#endif

        fragColor = lerp(fragColor, transmitted, transmissionWeight * 0.8f);
    }

    // Night emissive: the opaque gbuffer flags it with emissive alpha 0. Show
    // emissive only where direct light is dim, so city lights fade smoothly
    // across the terminator instead of glowing on the day side.
    if (!pc.passType && emissionSample.a < 0.1)
        emmission *= 1.0 - saturate(dot(fragColor, float3(0.2126, 0.7152, 0.0722)) * 4.0);

    // Add emmission
    output.color.rgb = fragColor + emmission;
    output.color.a   = pc.passType == 0u ? 1.0f : albedo.a;

    // Distance haze: exponential fog past cb_fogStart toward the blurred skybox in the view
    // direction â€” the haze color IS the sky behind the pixel, so there is no horizon line. Softens
    // far detail (e.g. voxel LOD band transitions). Runs for the transparent pass too (water).
    if (cb_fogDensity > 0.0f)
    {
        float dist = length(wolrdPos - cb_camPos.xyz);
        float fogAmount = 1.0f - exp(-max(dist - cb_fogStart, 0.0f) * cb_fogDensity);
        float3 fogDir = cb_orthographicCamera != 0u ? OrthoSkyDirection(input.uv) : -V;
        float3 fogColor = Cube.SampleLevel(sampler_Cube, fogDir, 2.0f).xyz;
        output.color.rgb = lerp(output.color.rgb, fogColor, fogAmount);
    }

    return output;
}
