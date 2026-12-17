#include "../Common/Common.hlsl"

struct PushConstants
{
    float sharpness;
    float blend;
};

[[vk::push_constant]] ConstantBuffer<PushConstants> pc;

[[vk::binding(0)]] Texture2D<float4> in_color : register(t0);
#ifdef HDR_DISPLAY
[[vk::binding(1)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> out_color : register(u1);
#else
[[vk::binding(1)]] [[vk::image_format("rgba8")]] RWTexture2D<float4> out_color : register(u1);
#endif

// Robust Contrast Adaptive Sharpening, after the published FSR1 RCAS description. A 5-tap cross
//     b
//   d e f
//     h
// gets the most negative lobe that still keeps the result inside [0, 1] for this neighbourhood (so edges cannot
// overshoot into halos or clip), scaled down where the centre stands out alone (noise or grain).
static const float kMaxLobe = 0.25 - 1.0 / 16.0; // bounds the gain: 4 * lobe + 1 >= 0.25

float3 LoadClamped(int2 p, int2 size)
{
    return saturate(in_color.Load(int3(clamp(p, int2(0, 0), size - 1), 0)).rgb);
}

// The negative lobe that keeps every channel of the result inside [0, 1].
float LimitedLobe(float3 b, float3 d, float3 e, float3 f, float3 h)
{
    const float3 mn4 = min(min(b, d), min(f, h));
    const float3 mx4 = max(max(b, d), max(f, h));

    const float3 hitMin = min(mn4, e) / max(4.0 * mx4, 0.0001);
    const float3 hitMax = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, -0.0001);
    const float3 lobe = max(-hitMin, hitMax);

    const float safest = max(lobe.r, max(lobe.g, lobe.b));
    return max(-kMaxLobe, min(safest, 0.0));
}

// 1 where the centre follows its neighbours, down to 0 for an isolated outlier.
float NoiseAttenuation(float3 b, float3 d, float3 e, float3 f, float3 h)
{
    const float lb = Luminance(b);
    const float ld = Luminance(d);
    const float le = Luminance(e);
    const float lf = Luminance(f);
    const float lh = Luminance(h);

    const float lumaMin = min(min(min(lb, ld), min(lf, lh)), le);
    const float lumaMax = max(max(max(lb, ld), max(lf, lh)), le);
    const float outlier = abs(0.25 * (lb + ld + lf + lh) - le);
    const float noise = saturate(outlier / max(lumaMax - lumaMin, 0.0001));

    // An isolated impulse has no supporting neighbours; do not amplify it.
    return 1.0 - noise * noise;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint width;
    uint height;
    out_color.GetDimensions(width, height);
    if (id.x >= width || id.y >= height)
        return;

    const int2 size = int2(width, height);
    const int2 coord = int2(id.xy);
    const float3 b = LoadClamped(coord + int2(0, -1), size);
    const float3 d = LoadClamped(coord + int2(-1, 0), size);
    const float3 center = in_color.Load(int3(coord, 0)).rgb;
    const float3 e = saturate(center);
    const float3 f = LoadClamped(coord + int2(1, 0), size);
    const float3 h = LoadClamped(coord + int2(0, 1), size);

    const float lobe = LimitedLobe(b, d, e, f, h) * NoiseAttenuation(b, d, e, f, h) * saturate(pc.sharpness);
    const float3 candidate = ((b + d + f + h) * lobe + e) / (4.0 * lobe + 1.0);
    const float3 low = min(e, min(min(b, d), min(f, h)));
    const float3 high = max(e, max(max(b, d), max(f, h)));
    const float3 sharpened = clamp(candidate, low, high);

    // Apply the bounded sharpening delta without clipping extended display highlights.
    out_color[coord] = float4(center + (sharpened - e) * saturate(pc.blend), 1.0);
}
