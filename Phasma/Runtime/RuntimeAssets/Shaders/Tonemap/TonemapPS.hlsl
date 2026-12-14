#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"
#include "Tonemap.hlsl"

struct PushConstants_TonemapBlend
{
    float blend;
    uint linearColor;
    float exposure; // exp2(exposure_ev): 1 leaves the image unchanged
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
    output.color.rgb = lerp(color.rgb, ACESFitted(color.rgb), saturate(pc.blend));
    if (pc.linearColor != 0)
        output.color.rgb = LinearToSrgb(output.color.rgb); // the one display encode; later passes see display values
    output.color.a = color.a;

    return output;
}
