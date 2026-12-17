#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

// Glow levels read (BloomPass.cpp EffectiveBloomLevels): the ones beyond it are not declared, bound or rendered.
#ifndef BLOOM_LEVELS
#define BLOOM_LEVELS 4
#endif

TexSamplerDecl(0, 0, NearGlow)
TexSamplerDecl(1, 0, MidGlow)
#if BLOOM_LEVELS >= 3
TexSamplerDecl(2, 0, FarGlow)
#endif
#if BLOOM_LEVELS >= 4
TexSamplerDecl(3, 0, Veil)
#endif

[[vk::push_constant]] PushConstants_Bloom pc;

float3 Tent(Texture2D level, SamplerState state, float2 uv, float2 stepUV)
{
    float3 filtered = 0.0;
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            float weight = (2 - abs(x)) * (2 - abs(y));
            filtered += weight * level.SampleLevel(state, uv + float2(x, y) * stepUV, 0).rgb;
        }
    }

    return filtered / 16.0;
}

float3 Reconstruct(Texture2D level, SamplerState state, float2 uv, float2 size)
{
    if (pc.strength > 0.0)
        return Tent(level, state, uv, 1.0 / size);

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
#if BLOOM_LEVELS == 2
    // Without a third level, keep a broad tail on the quarter-resolution image.
    float3 b = Tent(MidGlow, sampler_MidGlow, input.uv, 1.75 / TextureSize(0, MidGlow).xy);
#else
    float3 b = Reconstruct(MidGlow, sampler_MidGlow, input.uv, TextureSize(0, MidGlow).xy);
#endif

    // The last level present takes the weight of the ones skipped, so the total stays the same.
#if BLOOM_LEVELS >= 4
    float3 c = Reconstruct(FarGlow, sampler_FarGlow, input.uv, TextureSize(0, FarGlow).xy);
    float3 d = Reconstruct(Veil, sampler_Veil, input.uv, TextureSize(0, Veil).xy);
    float3 tail = lerp(b, lerp(c, d, spread), spread);
#elif BLOOM_LEVELS == 3
    float3 c = Reconstruct(FarGlow, sampler_FarGlow, input.uv, TextureSize(0, FarGlow).xy);
    float3 tail = lerp(b, c, spread);
#else
    float3 tail = b;
#endif

    PS_OUTPUT_Color output;
    output.color = float4(lerp(a, tail, spread), 1.0);
    return output;
}
