#define mainPS EvaluateBlend
#include "GBufferPS.hlsl"
#undef mainPS

struct WeightedOutput
{
    float4 color : SV_TARGET0;
    float4 emission : SV_TARGET1;
};

// Accumulate before the ordinary nearest-surface draw, against opaque depth only.
// Use optical density so additive blending also composes transmittance.
WeightedOutput mainPS(PS_INPUT_Gbuffer input)
{
    PS_OUTPUT_Gbuffer surface = EvaluateBlend(input);
    float opacity = saturate(surface.albedo.a);
    float weight = opacity * (0.01 + opacity * opacity);
    float3 color = pc.linearColor != 0u ? SrgbToLinear(surface.albedo.rgb) : surface.albedo.rgb;

    WeightedOutput output;
    output.color = float4(color * weight, weight);
    output.emission = float4(surface.emissive.rgb * weight, -log2(max(1.0 - opacity, 1e-6)));
    return output;
}
