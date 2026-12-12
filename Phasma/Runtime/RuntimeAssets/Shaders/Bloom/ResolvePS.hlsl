#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

TexSamplerDecl(0, 0, NearGlow)
TexSamplerDecl(1, 0, MidGlow)
TexSamplerDecl(2, 0, FarGlow)
TexSamplerDecl(3, 0, Veil)

[[vk::push_constant]] PushConstants_Bloom pc;

float3 Reconstruct(Texture2D level, SamplerState state, float2 uv, float2 size)
{
    float2 d = 0.65 / size;
    float3 sum = level.SampleLevel(state, uv - d, 0).rgb + level.SampleLevel(state, uv + d, 0).rgb;
    d.y = -d.y;
    sum += level.SampleLevel(state, uv - d, 0).rgb + level.SampleLevel(state, uv + d, 0).rgb;
    return sum * 0.25;
}

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    // Shift energy outward rather than spacing taps apart and creating ghost copies.
    float range = max(pc.range, 0.0);
    float spread = range / (range + 0.6);
    float3 a = Reconstruct(NearGlow, sampler_NearGlow, input.uv, TextureSize(0, NearGlow).xy);
    float3 b = Reconstruct(MidGlow, sampler_MidGlow, input.uv, TextureSize(0, MidGlow).xy);
    float3 c = Reconstruct(FarGlow, sampler_FarGlow, input.uv, TextureSize(0, FarGlow).xy);
    float3 d = Reconstruct(Veil, sampler_Veil, input.uv, TextureSize(0, Veil).xy);
    float3 tail = lerp(b, lerp(c, d, spread), spread);

    PS_OUTPUT_Color output;
    output.color = float4(lerp(a, tail, spread), 1.0);
    return output;
}
