#ifndef SURFACE_LIGHTING_H_
#define SURFACE_LIGHTING_H_

// The lighting of one visible surface, shared by the G-buffer pass (LightingPS.hlsl) and the direct shading of
// visibility-buffer clusters (ClusterVisShadePS.hlsl).
#include "Lighting.hlsl"

struct Surface
{
    Material material;
    float materialAO;
    float3 worldPos;
    float3 normal;
    float3 V;
    float2 envBRDF;
    bool opaque; // the screen-space AO, probe and reflection targets describe opaque pixels only
};

float3 SkyColor(float2 uv, float depth)
{
    const float3 direction = cb_orthographicCamera != 0u
                                 ? OrthoSkyDirection(uv)
                                 : normalize(GetPosFromUV(uv, depth, cb_invViewProj) - cb_camPos.xyz);
    return Cube.Sample(sampler_Cube, direction).xyz;
}

float3 ViewDirection(float3 worldPos)
{
    return cb_orthographicCamera != 0u
               ? normalize(-cb_camForward.xyz)
               : normalize(cb_camPos.xyz - worldPos);
}

float2 EnvBrdfUV(float3 normal, float3 V, float roughness)
{
    return float2(clamp(dot(normal, V), 0.001f, 1.0f), roughness);
}

// Multiple scattering: the energy a single-bounce specular lobe loses.
float3 EnergyCompensation(Surface surface)
{
    const float singleScatter = surface.envBRDF.x + surface.envBRDF.y;
    return 1.0f + surface.material.F0 * (1.0f / max(singleScatter, 0.001f) - 1.0f);
}

// Every light, or with Forward+ the shaded pixel's tile lists. A list that overflowed falls back to every light.
struct LocalLightLists
{
    uint pointCount;
    uint spotCount;
    uint areaCount;
    uint listBase;
    uint areaBase;
    uint slice;
    bool pointList;
    bool spotList;
    bool areaList;
};

LocalLightLists SelectLocalLights(float2 uv, float3 worldPos)
{
    LocalLightLists lists = (LocalLightLists)0;
    lists.pointCount = cb_numPointLights;
    lists.spotCount = cb_numSpotLights;
    lists.areaCount = cb_numAreaLights;

    const bool anyLight = cb_numPointLights != 0u || cb_numSpotLights != 0u || cb_numAreaLights != 0u;
    if (cb_forwardPlus == 0u || !anyLight)
        return lists;

    const uint tileIndex = ForwardPlusTileIndex(uv);
    const uint4 forwardPlusTileData = ForwardPlusTileLightData[tileIndex];
    lists.listBase = ForwardPlusListBase(tileIndex);
    lists.slice = asuint(distance(cb_camPos.xyz, worldPos)) >> 23;

    lists.pointList = (forwardPlusTileData.z & 1u) == 0u;
    if (lists.pointList)
        lists.pointCount = forwardPlusTileData.x;

    lists.spotList = (forwardPlusTileData.z & 2u) == 0u;
    if (lists.spotList)
        lists.spotCount = forwardPlusTileData.y;

    // The area lists follow every tile's spot list in the same buffer.
    lists.areaList = (forwardPlusTileData.z & 4u) == 0u;
    if (lists.areaList)
    {
        const uint2 tiles = ForwardPlusTileCounts();
        lists.areaBase = ForwardPlusListBase(tiles.x * tiles.y) + tileIndex * FORWARD_PLUS_MAX_AREA_LIGHTS_PER_TILE;
        lists.areaCount = forwardPlusTileData.z >> 8;
    }

    return lists;
}

// Each light source has its own loop: testing the list for every light costs up to 13% of the pass on Vulkan (R45).
float3 AddLocalLights(float3 lighting, Surface surface, float2 uv, float3 directOcclusion, float3 energyCompensation)
{
    const Material material = surface.material;
    const float3 worldPos = surface.worldPos;
    const float3 normal = surface.normal;
    const float3 V = surface.V;
    const LocalLightLists lists = SelectLocalLights(uv, worldPos);

    if (lists.pointList)
    {
        for (uint i = 0u; i < lists.pointCount; ++i)
        {
            const uint entry = ForwardPlusPointLightIndices[lists.listBase + i];
            if (!ClusterContains(entry, lists.slice))
                continue;

            const uint index = ForwardPlusLightIndex(entry);
            lighting += ComputePointLight(index, material, worldPos, V, normal, directOcclusion, energyCompensation);
        }
    }
    else
    {
        for (uint i = 0u; i < lists.pointCount; ++i)
            lighting += ComputePointLight(i, material, worldPos, V, normal, directOcclusion, energyCompensation);
    }

    if (lists.spotList)
    {
        for (uint j = 0u; j < lists.spotCount; ++j)
        {
            const uint entry = ForwardPlusSpotLightIndices[lists.listBase + j];
            if (!ClusterContains(entry, lists.slice))
                continue;

            const uint index = ForwardPlusLightIndex(entry);
            lighting += ComputeSpotLight(index, material, worldPos, V, normal, directOcclusion, energyCompensation);
        }
    }
    else
    {
        for (uint j = 0u; j < lists.spotCount; ++j)
            lighting += ComputeSpotLight(j, material, worldPos, V, normal, directOcclusion, energyCompensation);
    }

    for (uint k = 0u; k < lists.areaCount; ++k)
    {
        uint index = k;
        if (lists.areaList)
        {
            const uint entry = ForwardPlusSpotLightIndices[lists.areaBase + k];
            if (!ClusterContains(entry, lists.slice))
                continue;

            index = ForwardPlusLightIndex(entry);
        }

        lighting += ComputeAreaLight(index, material, worldPos, V, normal, directOcclusion, energyCompensation);
    }

    return lighting;
}

// The settings' shadow debug views: 1 = cascades or clipmap levels, 2 = visibility, 3 = cascades or physical pages.
bool ShadowDebugView(float3 worldPos, float viewDepth, float3 visibility, out float3 color)
{
    const uint mode = pc.shadow_debug_mode & 0xFFu;
    color = visibility;
    if (mode != 1u && mode != 3u)
        return mode == 2u;

#ifndef PE_WEB_PROFILE
    if (vsmEnabled == 1u)
    {
        color = VsmDebugColor(worldPos, mode);
        return true;
    }
#endif

    const int cascade = SelectShadowCascade(viewDepth);
    color = cascade < 0 ? float3(0.08f, 0.08f, 0.08f) : ShadowCascadeDebugColor(cascade);
    return true;
}

// Only the first directional light casts shadows.
struct SunShadow
{
    float visibility;
    float3 tint;
    bool showsDebugView;
    float3 debugColor;
};

SunShadow ReadSunShadow(Surface surface)
{
    SunShadow shadow;
    shadow.visibility = 1.0f;
    shadow.tint = 1.0f;
    shadow.showsDebugView = false;
    shadow.debugColor = 0.0f;
    if (cb_shadows != 0u)
    {
        const float3 sunDir = RotateVectorByQuat(float3(0.0f, 0.0f, -1.0f), LoadDirectionalLight(0).rotation);
        const float viewDepth = max(0.0f, dot(surface.worldPos - cb_camPos.xyz, cb_camForward.xyz));
        const float sunCos = dot(surface.normal, -sunDir);
        const bool debugView = (pc.shadow_debug_mode & 0xFFu) != 0u;

        // Surfaces facing away from the sun take none of its light, so their shadow is not worth reading.
        if (sunCos > 0.0f || debugView)
            shadow.visibility = CalculateShadows(surface.worldPos, viewDepth, sunCos, surface.normal, shadow.tint);

        shadow.showsDebugView = ShadowDebugView(surface.worldPos,
                                                viewDepth,
                                                shadow.visibility * shadow.tint,
                                                shadow.debugColor);
    }

    return shadow;
}

float3 DirectLighting(Surface surface, SunShadow sunShadow, float2 uv)
{
    const float3 directOcclusion = surface.materialAO.xxx;
    const float3 energyCompensation = EnergyCompensation(surface);
    float3 lighting = 0.0f;

    for (uint i = 0u; i < cb_numDirectionalLights; ++i)
    {
        DirectionalLight light = LoadDirectionalLight(i);
        const float visibility = i == 0u ? sunShadow.visibility : 1.0f;
        if (i == 0u)
            light.color.rgb *= sunShadow.tint;

        lighting += DirectLight(light,
                                surface.material,
                                surface.worldPos,
                                surface.V,
                                surface.normal,
                                directOcclusion,
                                visibility,
                                energyCompensation);
    }

    return AddLocalLights(lighting, surface, uv, directOcclusion, energyCompensation);
}

// GTAO (cb_ssao bit 2) keeps its visibility in alpha and, with bit 8, a bent normal in rgb. SSAO has one channel.
float ReadScreenAO(float2 uv, inout float3 bentNormal, inout bool hasBentNormal)
{
    const float4 ao = SampleAO(Ssao, sampler_Ssao, uv);
    if ((cb_ssao & 2u) == 0u)
        return ao.r;

    const float3 rawBent = ao.rgb * 2.0f - 1.0f;
    hasBentNormal = (cb_ssao & 8u) != 0u && dot(rawBent, rawBent) > 1e-6f;
    if (hasBentNormal)
        bentNormal = normalize(rawBent);

    return ao.a;
}

struct IndirectOcclusion
{
    float3 diffuse;
    float specular;
    float3 bentNormal;
};

// Read it before the direct lights: after them the whole pass is about 2% slower on Vulkan (R45).
IndirectOcclusion ReadIndirectOcclusion(Surface surface, float2 uv)
{
    const Material material = surface.material;
    const float materialAO = surface.materialAO;
    float screenAO = 1.0f;
    float3 bentNormal = surface.normal;
    bool hasBentNormal = false;
    if (cb_ssao != 0u && surface.opaque)
        screenAO = ReadScreenAO(uv, bentNormal, hasBentNormal);

    const float3 multiBounceAlbedo = cb_linearColor != 0u ? material.albedo : SrgbToLinear(material.albedo);
    const bool multiBounce = surface.opaque && (cb_ssao & 4u) != 0u;
    const float screenSpecular = hasBentNormal
                                     ? ComputeBentSpecularOcclusion(reflect(-surface.V, surface.normal),
                                                                    bentNormal,
                                                                    screenAO,
                                                                    material.roughness)
                                     : screenAO;

    IndirectOcclusion occlusion;
    occlusion.diffuse = multiBounce
                            ? GTAOMultiBounce(screenAO, multiBounceAlbedo) * materialAO
                            : (screenAO * materialAO).xxx;
    occlusion.specular = screenSpecular * materialAO;
    occlusion.bentNormal = bentNormal;
    return occlusion;
}

// Probe irradiance in rgb and its coverage in alpha. Screen probes replace world probes where they cover the pixel.
float4 ProbeIrradiance(Surface surface, float2 uv)
{
    float4 indirect = ProbeLighting(surface.worldPos, surface.normal);
    if (cb_screenProbes != 0 && surface.opaque)
    {
        const float4 screen = ScreenProbeIrradianceAt(uv);
        const float weight = lerp(indirect.a, 1.0f, screen.a);
        indirect.rgb = weight > 0.0f ? lerp(indirect.rgb * indirect.a, screen.rgb, screen.a) / weight : 0.0f.xxx;
        indirect.a = weight;
    }

    return indirect;
}

float3 IndirectLighting(Surface surface, IndirectOcclusion occlusion, float2 uv)
{
    const Material material = surface.material;
    const float3 specularWeight = material.F0 * surface.envBRDF.x + surface.envBRDF.y;
    const float3 energyCompensation = EnergyCompensation(surface);
    float3 lighting = 0.0f;

    const float4 indirect = ProbeIrradiance(surface, uv);
    const float indirectWeight = gi_intensity > 0.0f ? indirect.a : 0.0f;
    if (indirectWeight > 0.0f)
    {
        const float3 diffuseWeight = max(0.0f, 1.0f - specularWeight * energyCompensation) * (1.0f - material.metallic);

        // Screen probe irradiance carries its own short-range AO (ScreenProbeResolve.hlsl), as Lumen's replaces SSAO.
        const bool probesCarryAO = cb_screenProbes != 0 && surface.opaque;
        const float3 indirectOcclusion = probesCarryAO ? surface.materialAO.xxx : occlusion.diffuse;
        const float3 diffuse = material.albedo * diffuseWeight * indirectOcclusion;
        lighting += indirect.rgb * diffuse * (gi_intensity * indirectWeight / PI);
    }

    // The environment stays separate so IBL intensity only scales the cubemap.
    float cubeSpecular = 1.0f;
    if (cb_reflections != 0 && surface.opaque)
    {
        const float4 reflection = ScreenReflectionsAt(uv);
        if (reflection.a != 0.0f)
        {
            cubeSpecular = ReflectionEnvironmentWeight(reflection.a, material.roughness);
            const float3 specular = specularWeight * energyCompensation * occlusion.specular;
            lighting += reflection.rgb * specular * (1.0f - cubeSpecular);
        }
    }

    if (cb_IBL != 0u)
    {
        const float3 ibl = ImageBasedLighting(material,
                                              surface.normal,
                                              surface.V,
                                              Cube,
                                              sampler_Cube,
                                              surface.envBRDF,
                                              occlusion.diffuse,
                                              occlusion.specular,
                                              occlusion.bentNormal,
                                              1.0f - indirectWeight,
                                              cubeSpecular);
        lighting += ibl * cb_IBL_intensity;
    }

    return lighting;
}

// Night emission shows only where the surface is dim, so city lights fade across the terminator instead of glowing on
// the day side.
float NightEmissionFade(float3 litColor)
{
    return 1.0f - saturate(dot(litColor, float3(0.2126f, 0.7152f, 0.0722f)) * 4.0f);
}

// Exponential haze past cb_fogStart toward the blurred skybox in the view direction: the haze colour is the sky
// behind the pixel, so there is no horizon line. Transparent layers (water) take it too.
float3 ApplyFog(float3 color, float2 uv, float3 worldPos, float3 V)
{
    if (cb_fogDensity <= 0.0f)
        return color;

    const float dist = length(worldPos - cb_camPos.xyz);
    const float fogAmount = 1.0f - exp(-max(dist - cb_fogStart, 0.0f) * cb_fogDensity);
    const float3 fogDir = cb_orthographicCamera != 0u ? OrthoSkyDirection(uv) : -V;
    return lerp(color, Cube.SampleLevel(sampler_Cube, fogDir, 2.0f).xyz, fogAmount);
}

#endif
