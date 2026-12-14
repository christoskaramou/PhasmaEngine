// PE prelude for MaterialX modules in material pass 2: the pe_* hooks the generated code calls, implemented on
// LightingPS's own data (Lighting.hlsl: light buffer, CSM, probe GI, screen probes, reflections, IBL) so a MaterialX
// pixel sees exactly the lights, shadows and environment a legacy pixel does. Include after Lighting.hlsl and
// VisibilityCommon.slang, before the generated module. The resolve sets the pe_* statics per lane.
#ifndef PE_PRELUDE
#define PE_PRELUDE

#define PE_REFRACTION_TWO_SIDED false

static float3 pe_P;      // world position of this lane's sample
static float3 pe_N;      // interpolated geometric normal (shadow bias, as LightingPS's G-buffer normal)
static float3 pe_shadingN; // evaluated shading normal (normal-mapped geometry_normal) for traced reflection occlusion
static uint2 pe_pixel;   // output pixel (GI screen textures)
static float pe_ssao;        // SSAO, 1 when off
static float3 pe_ssaoDiffuse; // screen AO (possibly colored via multi-bounce), 1 when off
static float3 pe_bentNormal;  // world-space bent normal, falls back to surface normal
static bool pe_hasBentNormal;
static float pe_roughness;
static float pe_reflection_env_weight;
static float pe_occlusion; // material AO, outside the graph

float3 pe_view_direction(float3 P)
{
    return cb_orthographicCamera != 0u
               ? normalize(-cb_camForward.xyz)
               : normalize(cb_camPos.xyz - P);
}

float3 pe_apply_fog(float3 color, float opacity)
{
    if (cb_fogDensity <= 0.0f)
        return color;

    const float3 dir = cb_orthographicCamera != 0u
                           ? OrthoSkyDirection((float2(pe_pixel) + 0.5) / pc.framebufferSize)
                           : -normalize(cb_camPos.xyz - pe_P);
    const float amount = 1.0f - exp(-max(length(pe_P - cb_camPos.xyz) - cb_fogStart, 0.0f) * cb_fogDensity);
    const float3 sky = pe_fogCube.SampleLevel(sampler_pe_fogCube, dir, 2.0f).xyz;
    return lerp(color, sky * opacity, amount);
}

float3 pe_view_position()
{
    if (cb_orthographicCamera != 0u)
    {
        const float3 V = normalize(-cb_camForward.xyz);
        return pe_P + V * max(length(pe_P), 1.0);
    }

    return cb_camPos.xyz;
}

// Directional, point, spot, then area (LightSystemUBO counts: enabled lights only). MaterialX has no area light:
// an area light is its centre point with LightingPS's area falloff (the spec's representative-point limit).
uint pe_light_count()
{
    return cb_numDirectionalLights + cb_numPointLights + cb_numSpotLights + cb_numAreaLights;
}

float PeWindow(float dist, float range)
{
    float attenuation = max(0.0, 1.0 - (dist / range) * (dist / range));
    return attenuation * attenuation;
}

// L points to the light; radiance excludes N.L (MaterialX's BSDF responses include it). Mirrors LightingPS's
// DirectLight / ComputePointLight / ComputeSpotLight / ComputeAreaLight attenuation, and its CSM for the first
// directional light.
void pe_light_sample(uint i, float3 P, out float3 L, out float3 radiance, out float occlusion)
{
    occlusion = 1.0;
    if (i < cb_numDirectionalLights)
    {
        const DirectionalLight light = LoadDirectionalLight(i);
        L = -RotateVectorByQuat(float3(0, 0, -1), light.rotation);
        radiance = light.color.rgb * light.color.a;
        if (i == 0 && cb_shadows != 0)
        {
            const float viewDepth = max(0.0f, dot(P - cb_camPos.xyz, cb_camForward.xyz));
            float3 tint;
            occlusion = CalculateShadows(P, viewDepth, dot(pe_N, L), pe_N, tint);
            radiance *= tint;
        }
        return;
    }

    i -= cb_numDirectionalLights;
    if (i < cb_numPointLights)
    {
        const PointLight light = LoadPointLight(i);
        const float3 toSurface = P - light.position.xyz;
        const float range = light.position.w;
        const float dist = max(0.1, length(toSurface));
        float attenuation = PeWindow(dist, range);
        if (cb_physicalPointFalloff > 0.5)
            attenuation /= max(dist * dist, 1e-4);
        L = normalize(-toSurface);
        radiance = dist > range ? float3(0.0, 0.0, 0.0) : light.color.xyz * attenuation * light.color.w;
#ifndef PE_WEB_PROFILE
        if (dist <= range)
        {
            const float3 visibility = SampleVsmPointShadow(int(i), P, pe_N);
            if (vsmEnabled == 2u)
                radiance *= visibility;
            else
                occlusion = visibility.x;
        }
#endif
        return;
    }

    i -= cb_numPointLights;
    if (i < cb_numSpotLights)
    {
        const SpotLight light = LoadSpotLight(i);
        const float3 toSurface = P - light.position.xyz;
        const float range = light.position.w;
        const float dist = max(0.1, length(toSurface));
        L = normalize(-toSurface);
        const float3 spotDir = normalize(RotateVectorByQuat(float3(0, 0, -1), light.rotation));
        const float theta = dot(-L, spotDir);
        const float cutoffCos = cos(radians(light.params.x));
        const float outerCutoffCos = cos(radians(light.params.x + light.params.y));
        const float cone = theta < outerCutoffCos ? 0.0 : smoothstep(outerCutoffCos, cutoffCos, theta);
        float attenuation = PeWindow(dist, range);
        if (cb_physicalPointFalloff > 0.5)
            attenuation /= dist * dist;

        radiance = dist > range ? float3(0.0, 0.0, 0.0) : light.color.xyz * attenuation * cone * light.color.w;
#ifndef PE_WEB_PROFILE
        if (dist <= range && cone > 0.0)
        {
            const float3 visibility = SampleVsmSpotShadow(i, P, pe_N);
            if (vsmEnabled == 2u)
                radiance *= visibility;
            else
                occlusion = visibility.x;
        }
#endif
        return;
    }

    i -= cb_numSpotLights;
    const AreaLight light = LoadAreaLight(i);
    const float3 toSurface = P - light.position.xyz;
    const float range = light.position.w;
    const float dist = max(0.1, length(toSurface));
    L = normalize(-toSurface);

    // LightingPS's area falloff from the centre: one-sided, inverse square (softened unless physical).
    const float3 forward = normalize(RotateVectorByQuat(float3(0, 0, -1), light.rotation));
    const float outputCos = max(dot(-L, forward), 0.0);
    const float attenuation = PeWindow(dist, range) / (cb_physicalPointFalloff > 0.5 ? dist * dist : dist * dist + 1.0);
    radiance = dist > range ? float3(0.0, 0.0, 0.0) : light.color.xyz * attenuation * outputCos * light.color.w;
}

#include "PeEnvironment.slang"

// MaterialX's irradiance is radiance-equivalent (its diffuse multiplies it by the albedo, no 1/pi): LightingPS's
// probe term E * gi_intensity * weight / pi, with the cosine-convolved IBL filling 1 - weight.
float3 pe_env_irradiance(float3 N)
{
    float4 indirect = ProbeLighting(pe_P, N);
#ifndef PE_FORWARD // screen probes describe the opaque surface behind a forward pixel
    if (cb_screenProbes != 0)
    {
        uint width, height;
        gi_screenIrradiance.GetDimensions(width, height);

        const int2 texel = int2((float2(pe_pixel) + 0.5) * float2(width, height) / pc.framebufferSize);
        const float4 screen = gi_screenIrradiance.Load(int3(texel, 0));
        const float weight = lerp(indirect.a, 1.0, screen.a);
        indirect.rgb = weight > 0.0 ? lerp(indirect.rgb * indirect.a, screen.rgb, screen.a) / weight : 0.0.xxx;
        indirect.a = weight;
    }
#endif

    const float indirectWeight = gi_intensity > 0.0 ? indirect.a : 0.0;
    const float3 probeAO = cb_screenProbes != 0 ? float3(1.0, 1.0, 1.0) : pe_ssaoDiffuse;
    float3 result = indirect.rgb * (gi_intensity * indirectWeight / PI) * probeAO;

    if (cb_IBL != 0)
    {
        float3 iblNormal = N;
        if (pe_hasBentNormal && dot(N, pe_shadingN) > 0.0)
        {
            const float3 bent = N + (pe_bentNormal - pe_shadingN);
            if (dot(bent, bent) > 1e-6)
                iblNormal = normalize(bent);
        }
        const float3 ibl = pe_envIrradiance.SampleLevel(pe_envSampler, PeIrradianceUv(iblNormal), 0).rgb;
        result += ibl * cb_IBL_intensity * (1.0 - indirectWeight) * pe_ssaoDiffuse;
    }

    return result * pe_occlusion;
}

// Reflections replace every lobe at the G-buffer roughness pass 1 wrote, as in the prefilter override.
bool pe_traced_reflection(out float3 radiance)
{
    pe_reflection_env_weight = 1.0;
    radiance = float3(0.0, 0.0, 0.0);
#ifndef PE_FORWARD // traced reflections describe the opaque surface behind a forward pixel
    if (cb_reflections != 0)
    {
        uint width, height;
        gi_reflections.GetDimensions(width, height);

        const int2 texel = int2((float2(pe_pixel) + 0.5) * float2(width, height) / pc.framebufferSize);
        const float4 reflection = gi_reflections.Load(int3(texel, 0));
        if (reflection.a != 0.0)
        {
            pe_reflection_env_weight = ReflectionEnvironmentWeight(reflection.a, pe_roughness);
            const float3 V = pe_view_direction(pe_P);
            const float specAO = pe_hasBentNormal
                                     ? ComputeBentSpecularOcclusion(reflect(-V, pe_shadingN), pe_bentNormal, pe_ssao, pe_roughness)
                                     : pe_ssao;
            radiance = reflection.rgb * specAO * pe_occlusion;
            return true;
        }
    }
#endif

    return false;
}

// 0 skips the integral (and its cost) when there is no environment to integrate.
int pe_env_samples()
{
    return cb_IBL == 0 ? 0 : int(pc.env_samples);
}

float3 pe_env_lookup(float3 dir, float lod)
{
    if (cb_IBL == 0)
        return float3(0.0, 0.0, 0.0);

    const float specAO = pe_hasBentNormal
                             ? ComputeBentSpecularOcclusion(dir, pe_bentNormal, pe_ssao, pe_roughness)
                             : pe_ssao;
    return pe_envRadiance.SampleLevel(pe_envSampler, PeLatLongUv(dir), lod).rgb *
           cb_IBL_intensity * specAO * pe_occlusion;
}

#endif
