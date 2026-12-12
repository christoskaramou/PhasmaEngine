#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

TexSamplerDecl(0, 0, Source)

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    // Separable [1 2 1] tent over bilinear footprints before each decimation.
    float2 stepUV = 1.5 / TextureSize(0, Source).xy;
    float3 sum = 0.0;
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            float weight = (2 - abs(x)) * (2 - abs(y));
            float2 uv = input.uv + float2(x, y) * stepUV;
            sum += weight * Source.SampleLevel(sampler_Source, uv, 0).rgb;
        }
    }

    PS_OUTPUT_Color output;
    output.color = float4(sum / 16.0, 1.0);
    return output;
}
