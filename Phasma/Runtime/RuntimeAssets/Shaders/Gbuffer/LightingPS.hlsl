#include "SurfaceLighting.hlsl"
#ifdef PE_LAYER_LIGHTING
#include "Transmission.hlsl"
[[vk::binding(28, 0)]] Texture2D<float4> weightedColor;
[[vk::binding(29, 0)]] Texture2D<float4> weightedEmission;
#endif

// The sky, or a refracted view of the layers behind, through a transmissive surface.
float3 Transmitted(float2 uv, float depth, Material material, float3 worldPos, float3 normal, float3 V)
{
    const float3 incident = -V;
    const float3 normalOffset = normal - incident * dot(normal, incident);
    const float3 direction = normalize(incident + normalOffset * 0.18f);

    float cubeWidth, cubeHeight, cubeLevels;
    Cube.GetDimensions(0, cubeWidth, cubeHeight, cubeLevels);
    const float mip = material.roughness * material.roughness * max(0.0f, cubeLevels - 1.0f);
    float3 transmitted = Cube.SampleLevel(sampler_Cube, direction, mip).rgb;

#ifdef PE_LAYER_LIGHTING
    float3 behind;
    if (pc.passType == 4u && TransmissionSample(uint2(uv * pc.framebufferSize), depth, worldPos, normal, V, 1.5, behind))
        transmitted = behind;
#endif

    return transmitted * material.albedo;
}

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

        output.color = float4(SkyColor(input.uv, depth), 1.0f);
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
    float3 emission = emissionSample.xyz;
    float3 worldPos  = GetPosFromUV(input.uv, depth, cb_invViewProj);

#ifdef PE_LAYER_LIGHTING
    if (pc.passType == 3u)
    {
        int3 location = int3(input.uv * pc.framebufferSize, 0);
        float4 sum = weightedColor.Load(location);
        float4 layerEmission = weightedEmission.Load(location);
        if (sum.a > 0.0)
        {
            albedo = float4(sum.rgb / sum.a, 1.0 - exp2(-layerEmission.a));
            emission = layerEmission.rgb / sum.a;
        }
    }
#endif

    Material material;
    material.albedo    = albedo.xyz;
    material.roughness = metRough.y;
    material.metallic  = metRough.z;
    material.F0        = lerp(0.04f, material.albedo, material.metallic);
    material.transmission = metRough.w;

    Surface surface;
    surface.material = material;
    surface.materialAO = metRough.x;
    surface.worldPos = worldPos;
    surface.normal = normal;
    surface.V = ViewDirection(worldPos);
    surface.envBRDF = LutIBL.Sample(sampler_LutIBL, EnvBrdfUV(normal, surface.V, material.roughness)).xy;
    surface.opaque = pc.passType == 0u;

    const IndirectOcclusion occlusion = ReadIndirectOcclusion(surface, input.uv);
    const SunShadow sunShadow = ReadSunShadow(surface);
    if (sunShadow.showsDebugView)
    {
        output.color = float4(sunShadow.debugColor, 1.0f);
        return output;
    }

    float3 fragColor = DirectLighting(surface, sunShadow, input.uv) +
                       IndirectLighting(surface, occlusion, input.uv);

    float transmissionWeight = saturate(material.transmission);
    if (transmissionWeight > 0.0f)
    {
        const float3 transmitted = Transmitted(input.uv, depth, material, worldPos, normal, surface.V);
        fragColor = lerp(fragColor, transmitted, transmissionWeight * 0.8f);
    }

    // The opaque G-buffer flags night emission with emissive alpha 0.
    if (!pc.passType && emissionSample.a < 0.1)
        emission *= NightEmissionFade(fragColor);

    output.color.rgb = ApplyFog(fragColor + emission, input.uv, worldPos, surface.V);
    output.color.a = pc.passType == 0u ? 1.0f : albedo.a;

    return output;
}
