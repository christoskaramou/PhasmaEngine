#include "FXAA.hlsl"
#include "../Common/Structures.hlsl"

// Edge-search taps, compiled in as FXAA_STEPS (FXAAPass.cpp EffectiveFxaaSteps); 0 is the Low tier's fast path.
#ifndef FXAA_STEPS
#define FXAA_STEPS 8
#endif

struct PushConstants_FXAABlend
{
    float blend;
    float subpixel; // edge-search path only: 0 keeps sub-pixel detail, 1 smooths it fully
    float2 sourceTexel;
};
[[vk::push_constant]] ConstantBuffer<PushConstants_FXAABlend> pc;

TexSamplerDecl(0, 0, Frame)

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    PS_OUTPUT_Color output;

    const float4 raw = Frame.SampleLevel(sampler_Frame, input.uv, 0);
#if FXAA_STEPS == 0
    const float3 filtered = FXAA(Frame, sampler_Frame, input.uv);
#else
    const float3 filtered = FXAAQuality(Frame, sampler_Frame, input.uv, FXAA_STEPS, saturate(pc.subpixel), pc.sourceTexel);
#endif

    output.color.xyz = lerp(raw.xyz, filtered, saturate(pc.blend));
    output.color.w = raw.w;

    return output;
}
