#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

TexSamplerDecl(0, 0, Display)

[[vk::push_constant]] PushConstants_Bloom pc;

float3 Highlight(float2 uv)
{
    float3 c = max(Display.SampleLevel(sampler_Display, uv, 0).rgb, 0.0);
    float peak = max(c.r, max(c.g, c.b));

    // Soft positive part of peak - threshold. Apply one gain to preserve chromaticity.
    float knee = 0.4 * pc.range;
    float excess = peak - pc.range;
    float soft = clamp(excess + knee, 0.0, 2.0 * knee);
    return c * (max(excess, soft * soft / (4.0 * knee)) / max(peak, 1e-5));
}

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    float2 d = 0.5 / TextureSize(0, Display).xy;
    float3 sum = Highlight(input.uv - d) + Highlight(input.uv + d);
    sum += Highlight(input.uv - float2(d.x, -d.y)) + Highlight(input.uv + float2(d.x, -d.y));

    PS_OUTPUT_Color output;
    output.color = float4(sum * 0.25, 1.0);
    return output;
}
