#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

TexSamplerDecl(0, 0, Color)
TexSamplerDecl(1, 0, Mask)
TexSamplerDecl(2, 0, Lut)
TexSamplerDecl(3, 0, SecondaryLut)

// Display RGB cube packed as horizontal blue slices, red across, green down.
float3 ReadStrip(float3 rgb, Texture2D strip, SamplerState stripSampler)
{
    float2 size = TextureSize(0, strip).xy;
    float n = size.y;
    float3 p = saturate(rgb) * (n - 1.0);
    float2 uv = (p.xy + 0.5 + float2(floor(p.z) * n, 0.0)) / size;
    float2 next = uv + float2(p.z < n - 1.0 ? 1.0 / n : 0.0, 0.0);
    return lerp(strip.SampleLevel(stripSampler, uv, 0).rgb,
                strip.SampleLevel(stripSampler, next, 0).rgb, frac(p.z));
}

[[vk::push_constant]] PushConstants_ColorGrading pc;

float3 SampleCubeStrip(float3 graded)
{
    float3 result = graded;
    if (pc.pad0 > 0.0)
        result += saturate(pc.pad0) * (ReadStrip(graded, Lut, sampler_Lut) - graded);

    if (pc.pad1 > 0.0)
        result += saturate(pc.pad1) * (ReadStrip(graded, SecondaryLut, sampler_SecondaryLut) - graded);

    return result;
}

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    PS_OUTPUT_Color output;

    float4 source = Color.Sample(sampler_Color, input.uv);
    float3 color = source.rgb;

    // Lift / Gamma / Gain (ASC CDL-style) operate on display values, without another transfer.
    // pc.intensity mixes between the graded and untouched color.
    float3 lift = pc.lift.rgb;
    float3 gamma = max(pc.gamma.rgb, float3(0.01, 0.01, 0.01));
    float3 gain = pc.gain.rgb;

    float3 graded = pow(saturate(color * gain + lift), 1.0 / gamma);

    // Saturation around luminance.
    float luminance = dot(graded, float3(0.2126, 0.7152, 0.0722));
    graded = lerp(float3(luminance, luminance, luminance), graded, max(pc.saturation, 0.0));

    // Contrast pivot at 0.5.
    graded = saturate((graded - 0.5) * max(pc.contrast, 0.0) + 0.5);

    graded = SampleCubeStrip(graded);

    // Keep extended display highlights outside the calibrated unit cube.
    graded += max(color - 1.0, 0.0);
    float3 finalColor = lerp(color, graded, saturate(pc.intensity));

    // Single-channel strength mask (e.g. a vignette): scales the whole effect per pixel.
    float mask = lerp(1.0, Mask.Sample(sampler_Mask, input.uv).r, saturate(pc.use_mask));

    // Volume blend: fade the whole effect back toward the unprocessed input.
    finalColor = lerp(color, finalColor, saturate(pc.blend) * mask);

    output.color = float4(finalColor, source.a);
    return output;
}
