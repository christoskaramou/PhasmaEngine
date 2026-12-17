#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"
#include "Tonemap.hlsl"

struct PushConstants_TonemapBlend
{
    float blend;
    uint linearColor;
    float exposure; // exp2(exposure_ev)
    float headroom;
};
[[vk::push_constant]] ConstantBuffer<PushConstants_TonemapBlend> pc;

TexSamplerDecl(0, 0, Color)
#ifdef AUTO_EXPOSURE
[[vk::binding(1, 0)]] StructuredBuffer<float> Exposure;
#endif

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    PS_OUTPUT_Color output;

    float4 color = Color.Sample(sampler_Color, input.uv);

    // Manual exposure before the ACES blend, in whichever space the scene colour arrives.
#ifdef AUTO_EXPOSURE
    color.rgb *= pc.exposure * exp2(Exposure[0]);
#else
    color.rgb *= pc.exposure;
#endif
    float3 mapped = ACESFitted(color.rgb);
    if (pc.headroom > 1.0)
    {
        // Match SDR midtones, roll specular energy into the available headroom above paper white.
        float3 extra = max(color.rgb - 1.0, 0.0);
        float ceiling = pc.linearColor != 0 ? pc.headroom : LinearToSrgb(pc.headroom.xxx).x;
        float span = max(ceiling - 1.0, 1e-5);
        mapped += span * (extra / (span + extra));
    }

    output.color.rgb = lerp(color.rgb, mapped, saturate(pc.blend));
    if (pc.linearColor != 0)
        output.color.rgb = LinearToSrgb(output.color.rgb); // the one display encode; later passes see display values
    output.color.a = color.a;

    return output;
}
