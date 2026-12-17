#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"
#include "../Common/IBL.hlsl"
#include "../GlobalIllumination/ReflectionSampling.hlsl"

// Sampler Declarations
TexSamplerDecl(0, 0, Color)
TexSamplerDecl(1, 0, Depth)
TexSamplerDecl(2, 0, Normal)
TexSamplerDecl(3, 0, MetallicRoughness)
TexSamplerDecl(4, 0, Albedo)
CubeSamplerDecl(6, 0, Cube)
TexSamplerDecl(7, 0, LutIBL)
TexSamplerDecl(8, 0, Ssao)
TexSamplerDecl(9, 0, Transparency)

struct PushConstants_SSRBlend
{
    float blend;
    uint historyValid;
    float probeIntensity;
    uint linearColor; // albedo target holds sRGB-encoded albedo
};
[[vk::push_constant]] ConstantBuffer<PushConstants_SSRBlend> pc;

// Camera Buffer
[[vk::binding(5, 0)]] cbuffer Camera : register(b5, space0)
{
    float4 cb_camPos;
    float4 cb_camFront;
    float4 cb_env; // LightPass's IBL intensity (0 = IBL off), fog density, fog start and cb_ssao AO flags
    float4 cb_march; // x: maximum steps, y: thickness coefficient, z: stochastic phase or zero
    float4x4 cb_projection;
    float4x4 cb_view;
    float4x4 cb_invProj;
    float4x4 cb_toPreviousView;
}

// Only orthographic cameras support a forward depth range.
float OrderedDepth(float depth)
{
    return cb_projection[3][3] != 0 && cb_projection[2][2] > 0 ? 1 - depth : depth;
}

// Constants for better readability and tweaking
static const int SSR_MIN_LOOPS = 5;
static const float SSR_ANGLE_THRESHOLD = 0.1;

float2 GetUVFromViewPos(float3 view_position)
{
    float4 clip = mul(float4(view_position, 1.0), cb_projection);
    return NdcToUv(clip.xy / clip.w);
}

// Marches the view-space reflection ray: rgb = the lit colour it hits, a = hit confidence (screen-edge fade), 0 = miss.
float4 ScreenSpaceReflections(float3 position, float3 reflection, float3 incident, bool orthographic, float2 originUV)
{
    float VdotR       = saturate(dot(incident, normalize(reflection)));
    float3 step       = reflection;
    float3 new_pos    = position + step;

    float angleFactor = 1.0 - abs(VdotR); // Closer to 1 means the vectors are more perpendicular
    int loops = int(lerp(cb_march.x, float(SSR_MIN_LOOPS), angleFactor));

    if(abs(VdotR) < SSR_ANGLE_THRESHOLD)
    {
        return 0.0;
    }

    // Binary search for the closest point on the surface
    for (int i = 0; i < loops; i++)
    {
        float2 uv = GetUVFromViewPos(new_pos);

        // UV boundaries
        if (any(uv < 0.0f) || any(uv > 1.0f))
        {
            step *= 0.5;
            new_pos -= step + 0.000001;
            continue;
        }

        float depth_sample = DepthAt(Depth, sampler_Depth, uv);

        if (OrderedDepth(depth_sample) == 0.0f)
        {
            new_pos += step + 0.000001;
            continue;
        }

        // Orthographic +Z stays ordered across the eye plane; the footprint scales with half-height, not Z.
        float surfaceZ = GetPosFromUV(uv, depth_sample, cb_invProj).z;
        float delta = orthographic ? new_pos.z - surfaceZ : abs(new_pos.z) - abs(surfaceZ);
        float scale = orthographic ? abs(cb_invProj[1][1]) : abs(new_pos.z);
        float adaptive_threshold = cb_march.y * (1.0 + scale);

        if (abs(delta) < adaptive_threshold)
        {
            if (orthographic)
            {
                uint width, height;
                Depth.GetDimensions(width, height);
                float2 size = float2(width, height);
                if (all(uint2(uv * size) == uint2(originUV * size)))
                    return 0.0;
            }

            float3 color = Color.Sample(sampler_Color, uv).xyz;
            float2 fade  = 1.0f - abs(uv * 2.0f - 1.0f);
            return float4(color, saturate(min(fade.x, fade.y)));
        }

        // If delta is positive, we moved through the surface, so we need to reduce the step and invert the direction
        if (delta > 0.0f)
        {
            step *= 0.5f;
            new_pos -= step + 0.000001;
        }
        else
        {
            new_pos += step + 0.000001; // keep going
        }
    }

    return 0.0;
}

// LightingPS's specular occlusion from the AO target; cb_env.w holds its cb_ssao flags (2 = GTAO, 8 = bent normals).
float SpecularOcclusion(float2 uv, float3 R, float roughness, bool transparent)
{
    uint flags = uint(cb_env.w);
    if (flags == 0u || transparent)
        return 1.0f;

    float4 ao = SampleAO(Ssao, sampler_Ssao, uv);
    if ((flags & 2u) == 0u)
        return ao.r;

    float3 bentNormal = ao.rgb * 2.0f - 1.0f;
    if ((flags & 8u) == 0u || dot(bentNormal, bentNormal) <= 1e-6f)
        return ao.a;

    return ComputeBentSpecularOcclusion(R, normalize(bentNormal), ao.a, roughness);
}

// The weight LightPass gives its cubemap specular (ImageBasedLighting's Fr and specular occlusion, then
// LightingPS's transmission and fog lerps); a reflection that replaces the cubemap carries the same weight.
float3 SpecularWeight(float2 uv, float3 position, float3 N, float3 V, float3 R, float4 metRough, float4 albedo)
{
    float roughness = metRough.g;
    float3 F0       = lerp(0.04f, albedo.rgb, metRough.b);
    float NdV       = clamp(dot(N, V), 0.001f, 1.0f);
    float2 envBRDF  = LutIBL.SampleLevel(sampler_LutIBL, float2(NdV, roughness), 0.0f).xy;
    float E_spec    = envBRDF.x + envBRDF.y;
    float3 Fr       = (F0 * envBRDF.x + envBRDF.y) * (1.0f + F0 * (1.0f / max(E_spec, 0.001f) - 1.0f));

    // Match LightTransparent's discard and source alpha; opaque cutouts contribute at full weight.
    bool transparent    = Transparency.SampleLevel(sampler_Transparency, uv, 0.0f).r >= 0.5f;
    float opacity       = transparent ? albedo.a : 1.0f;
    float specOcclusion = SpecularOcclusion(uv, R, roughness, transparent) * metRough.r;
    float transmission  = 1.0f - saturate(metRough.a) * 0.8f;
    float fog           = exp(-max(length(position) - cb_env.z, 0.0f) * cb_env.y);

    return Fr * specOcclusion * transmission * fog * opacity;
}

// ImageBasedLighting's prefiltered cubemap sample, times the IBL intensity LightPass applies.
float3 CubeSpecular(float3 R, float roughness)
{
    float width, height, levels;
    Cube.GetDimensions(0, width, height, levels);

    return Cube.SampleLevel(sampler_Cube, R, roughness * max(0.0f, levels - 1.0f)).rgb * cb_env.x;
}

// Gather outgoing light before SSR writes it. Reject separated layers and occluded chords.
float3 ScreenBounce(float2 uv, float3 position, float3 normal, float scale)
{
    uint width, height;
    Depth.GetDimensions(width, height);
    float2 size = float2(width, height);
    float3 sum = 0;
    [unroll]
    for (uint i = 0; i < 8; ++i)
    {
        float angle = i * 2.399963;
        float2 offset = float2(cos(angle), sin(angle)) * ((i + 1) * 0.006 * height) / size;
        float2 source = uv + offset;
        if (any(source <= 0) || any(source >= 1))
            continue;

        int3 tap = int3(source * size, 0);
        float depth = Depth.Load(tap).r;
        if (OrderedDepth(depth) == 0 || Transparency.Load(tap).r >= 0.5)
            continue;

        float3 delta = GetPosFromUV(source, depth, cb_invProj) - position;
        float distance = length(delta);
        float3 L = delta / max(distance, 1e-5);
        float cosine = saturate(dot(normal, L));
        if (cosine == 0 || distance > scale * 0.25)
            continue;

        float3 mid = position + 0.5 * delta;
        float2 midUV = GetUVFromViewPos(mid);
        float z = Depth.Load(int3(midUV * size, 0)).r;
        if (OrderedDepth(z) > 0 && GetPosFromUV(midUV, z, cb_invProj).z < mid.z - scale * 0.002)
            continue;

        float3 n = Normal.Load(tap).xyz * 2 - 1;
        float facing = saturate(-dot(mul(float4(n, 0), cb_view).xyz, L));
        sum += Color.Load(tap).rgb * cosine * facing * saturate(1 - distance * 4 / scale);
    }

    return sum / 8;
}

// Main Pixel Shader
#ifdef SSR_ULTRA
#include "SSRHierarchy.hlsl"
#else
#define ReflectionOutput PS_OUTPUT_Color
#endif
ReflectionOutput mainPS(PS_INPUT_UV input)
{
    ReflectionOutput output = (ReflectionOutput)0;

    float4 albedo            = Albedo.Sample(sampler_Albedo, input.uv);
    if (pc.linearColor != 0)
        albedo.rgb = SrgbToLinear(albedo.rgb);
    float4 color             = Color.Sample(sampler_Color, input.uv);
    float depth              = DepthAt(Depth, sampler_Depth, input.uv);

    output.color = color;
    const bool sky = OrderedDepth(depth) == 0.0;
#ifdef SSR_ULTRA
    output.surface.w = -1;
#else
    if (sky)
        return output;
#endif

    float3 position = float3(0, 0, 1);
    float3 worldNormal = float3(0, 0, 1);
    float4 metallicRoughness = 0;
    if (!sky)
    {
        position = GetPosFromUV(input.uv, depth, cb_invProj);
        worldNormal = normalize(Normal.SampleLevel(sampler_Normal, input.uv, 0).xyz * 2.0 - 1.0);
        metallicRoughness = MetallicRoughness.SampleLevel(sampler_MetallicRoughness, input.uv, 0);
    }

    float3 normal = normalize(mul(float4(worldNormal, 0.0), cb_view).xyz);
    float roughness = metallicRoughness.g;

    bool orthographic = cb_projection[3][3] != 0.0f;
    if (!sky && cb_camPos.w > 0 && Transparency.SampleLevel(sampler_Transparency, input.uv, 0).r < 0.5)
    {
        float scale = orthographic ? abs(cb_invProj[1][1]) : abs(position.z);
        float diffuse = (1 - metallicRoughness.b) * (1 - metallicRoughness.a) * metallicRoughness.r;
        color.rgb += ScreenBounce(input.uv, position, normal, scale) * albedo.rgb * diffuse * cb_camPos.w;
        output.color = color;
    }
#ifndef SSR_ULTRA
    if (pc.blend <= 0)
        return output;
#endif

    float3 incident = orthographic ? float3(0.0f, 0.0f, 1.0f) : normalize(position);
    float3 reflection = reflect(incident, normalize(normal));
    bool stochastic = !sky && cb_march.z > 0.0 && roughness > REFLECTION_MIN_ROUGHNESS;
    if (stochastic)
    {
        uint width, height;
        Depth.GetDimensions(width, height);
        uint2 pixel = uint2(input.uv * float2(width, height));
        float2 random = ReflectionRandom(pixel, uint(cb_march.z));
        reflection = ReflectionSample(normal, -incident, roughness, random).xyz;
    }

#ifdef SSR_ULTRA
    float4 hit = 0;
    if (!sky && dot(normal, reflection) > 0)
        hit = TraceHierarchy(position, reflection, input.uv, orthographic);

    // A missed stochastic ray can have a hit next door. Evaluate the quad
    // before sky pixels leave; for a miss the derivatives are the adjacent confidences.
    const float adjacent = saturate(abs(ddx_fine(hit.a)) + abs(ddy_fine(hit.a)));
    if (sky)
        return output;

    output.surface = Surface(worldNormal, position.z, roughness);
    bool glass = Transparency.SampleLevel(sampler_Transparency, input.uv, 0).r >= 0.5;
    if (glass)
        output.surface.w = -1;

    // A stationary receiver does not imply a stationary reflected object.
    // Deterministic rays already have the current answer, including misses.
    if (!glass && stochastic)
        hit = ResolveReflection(input.uv, hit, output.surface, position, adjacent);

    output.radiance = hit;
    // Screen probes supply cosine-integrated irradiance, suitable only for broad glossy lobes.
    // The unclaimed fraction keeps LightPass's prefiltered sky.
    if (!glass && pc.probeIntensity > 0)
    {
        uint w, h;
        LocalIrradiance.GetDimensions(w, h);
        float4 probe = LocalIrradiance.Load(int3(input.uv * float2(w, h), 0));
        float local = (1 - hit.a) * saturate(probe.a) * smoothstep(0.35, 0.85, roughness);
        hit.rgb = (hit.rgb * hit.a + local * probe.rgb * (pc.probeIntensity / PI)) / max(hit.a + local, 1e-5);
        hit.a += local;
    }
#else
    float4 hit = ScreenSpaceReflections(position, reflection, incident, orthographic, input.uv);
#endif
    float confidence = hit.a * (1.0f - roughness) * saturate(pc.blend);
    if (confidence <= 0.0f)
        return output;

    // World space for the cubemap: cb_view's rotation is orthonormal, so multiplying from the left inverts it
    float3 V = orthographic ? normalize(-cb_camFront.xyz) : normalize(mul((float3x3)cb_view, -incident));
    float3 R = reflect(-V, worldNormal);

    // Replace, not add: the hit swaps out the cubemap specular LightPass wrote, in proportion to its confidence
    float3 weight      = SpecularWeight(input.uv, position, worldNormal, V, R, metallicRoughness, albedo);
    float3 replacement = weight * (hit.rgb - CubeSpecular(R, roughness));
    output.color.rgb   = max(color.rgb + confidence * replacement, 0.0f);

    return output;
}
