#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

TexSamplerDecl(0, 0, Display)

[[vk::push_constant]] PushConstants_Bloom pc;

float3 Extract(float3 c)
{
    c = max(c, 0.0);
    float peak = max(c.r, max(c.g, c.b));

    // Soft positive part of peak - threshold. Apply one gain to preserve chromaticity.
    float knee = 0.4 * pc.range;
    float excess = peak - pc.range;
    float soft = clamp(excess + knee, 0.0, 2.0 * knee);
    return c * (max(excess, soft * soft / (4.0 * knee)) / max(peak, 1e-5));
}

float3 Highlight(float2 uv)
{
    return Extract(Display.SampleLevel(sampler_Display, uv, 0).rgb);
}

// Odd extents span fractional texels. Threshold before averaging so a moving point
// cannot drop below the knee between samples. Each footprint overlaps at most 3x3.
float3 AreaHighlight(float2 uv, uint2 size)
{
    float2 extent = float2(size) / ((size + 1) / 2);
    float2 lo = floor(uv * ((size + 1) / 2)) * extent;
    float2 hi = lo + extent;
    float3 sum = 0;
    float largest = 0;
    float second = 0;
    float3 strongest = 0;
    for (int y = int(lo.y); y < min(hi.y, float(size.y)); ++y)
    {
        for (int x = int(lo.x); x < min(hi.x, float(size.x)); ++x)
        {
            float2 p = float2(x,y);
            float2 overlap = min(hi,p+1) - max(lo,p);
            float3 c = Extract(Display.Load(int3(x,y,0)).rgb);
            float3 weighted = c * overlap.x * overlap.y;
            sum += weighted;
            float peak = max(c.r,max(c.g,c.b));
            second = max(second,min(largest,peak));
            if (peak > largest)
                strongest = weighted;

            largest = max(largest,peak);
        }
    }

    if (pc.strength > 0.0)
    {
        float shoulder = 8.0 * (second + pc.range);
        float excess = max(largest - shoulder,0.0);
        sum -= strongest * (excess / (shoulder + excess)) * (excess / max(largest,1e-5));
    }

    return sum / (extent.x * extent.y);
}

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    uint2 size = TextureSize(0, Display).xy;
    if (any(size % 2))
    {
        PS_OUTPUT_Color odd;
        odd.color = float4(AreaHighlight(input.uv, size), 1.0);
        return odd;
    }

    float2 d = 0.5 / TextureSize(0, Display).xy;
    // Ultra: compress isolated spikes relative to the second brightest footprint.
    // Equal samples retain their energy; one RGB multiplier keeps the hue.
    if (pc.strength > 0.0)
    {
        float3 a = Highlight(input.uv - d);
        float3 b = Highlight(input.uv + d);
        d.y = -d.y;
        float3 c = Highlight(input.uv - d);
        float3 e = Highlight(input.uv + d);
        float4 peaks = max(max(float4(a.r, b.r, c.r, e.r), float4(a.g, b.g, c.g, e.g)), float4(a.b, b.b, c.b, e.b));
        float second = max(max(min(peaks.x, peaks.y), min(peaks.z, peaks.w)),
                           min(max(peaks.x, peaks.y), max(peaks.z, peaks.w)));
        float shoulder = 8.0 * (second + pc.range);
        float4 excess = max(peaks - shoulder, 0.0);
        float4 gain = 1.0 - (excess / (shoulder + excess)) * (excess / max(peaks, 1e-5));

        PS_OUTPUT_Color filtered;
        filtered.color = float4((a * gain.x + b * gain.y + c * gain.z + e * gain.w) * 0.25, 1.0);
        return filtered;
    }

    float3 sum = Highlight(input.uv - d) + Highlight(input.uv + d);
    sum += Highlight(input.uv - float2(d.x, -d.y)) + Highlight(input.uv + float2(d.x, -d.y));

    PS_OUTPUT_Color output;
    output.color = float4(sum * 0.25, 1.0);
    return output;
}
