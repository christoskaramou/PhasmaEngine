#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

TexSamplerDecl(0, 0, Glow)

[[vk::push_constant]] PushConstants_Bloom pc;

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    PS_OUTPUT_Color output;
    output.color = float4(Glow.SampleLevel(sampler_Glow, input.uv, 0).rgb * (0.30 * pc.strength), 0.0);
    return output;
}
