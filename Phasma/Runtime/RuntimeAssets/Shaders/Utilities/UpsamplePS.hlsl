#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

// Filter compiled in as UPSAMPLE_FILTER (UpsamplePass.cpp EffectiveUpsampleFilter picks it from the quality tier).
#define UPSAMPLE_BILINEAR 0
#define UPSAMPLE_CATMULL_ROM 1
#define UPSAMPLE_LANCZOS2 2
#define UPSAMPLE_EDGE_ADAPTIVE 3

#ifndef UPSAMPLE_FILTER
#define UPSAMPLE_FILTER UPSAMPLE_LANCZOS2
#endif

TexSamplerDecl(0, 0, Frame)

// The scene targets' samplers repeat, so every read clamps itself to the image: texel-centre UVs for bilinear
// taps (exactly clamp-to-edge) and clamped integer coordinates for loads.
float2 ClampUV(float2 uv, float2 size)
{
    const float2 halfTexel = 0.5 / size;
    return clamp(uv, halfTexel, 1.0 - halfTexel);
}

// A bit test, not isfinite: WGSL has no isnan or isinf. Negative lobes would turn an infinity into a NaN.
float3 Sanitize(float3 color)
{
    const uint3 exponent = asuint(color) & 0x7F800000u;
    const bool finite = all(exponent != 0x7F800000u);
    return finite ? max(color, 0.0) : 0.0;
}

float3 LoadTexel(int2 p, float2 size)
{
    const int2 last = int2(size) - 1;
    return Sanitize(Frame.Load(int3(clamp(p, int2(0, 0), last), 0)).rgb);
}

float3 SampleTap(float2 uv, float2 size)
{
    return Sanitize(Frame.SampleLevel(sampler_Frame, ClampUV(uv, size), 0).rgb);
}

// Catmull-Rom from five bilinear taps (the four corner taps carry little weight and are dropped), clamped to the
// nearest 2x2 texels so the negative lobes cannot ring past the local range.
float3 CatmullRom(float2 uv, float2 size)
{
    const float2 position = uv * size;
    const float2 center = floor(position - 0.5) + 0.5;
    const float2 f = position - center;

    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    const float2 w3 = f * f * (-0.5 + 0.5 * f);
    const float2 w12 = w1 + w2;

    const float2 texel = 1.0 / size;
    const float2 uv0 = (center - 1.0) * texel;
    const float2 uv12 = (center + w2 / w12) * texel;
    const float2 uv3 = (center + 2.0) * texel;

    const float wTop = w12.x * w0.y;
    const float wLeft = w0.x * w12.y;
    const float wMid = w12.x * w12.y;
    const float wRight = w3.x * w12.y;
    const float wBottom = w12.x * w3.y;

    float3 color = SampleTap(float2(uv12.x, uv0.y), size) * wTop;
    color += SampleTap(float2(uv0.x, uv12.y), size) * wLeft;
    color += SampleTap(uv12, size) * wMid;
    color += SampleTap(float2(uv3.x, uv12.y), size) * wRight;
    color += SampleTap(float2(uv12.x, uv3.y), size) * wBottom;
    color /= wTop + wLeft + wMid + wRight + wBottom;

    const int2 base = int2(center - 0.5);
    const float3 a = LoadTexel(base, size);
    const float3 b = LoadTexel(base + int2(1, 0), size);
    const float3 c = LoadTexel(base + int2(0, 1), size);
    const float3 d = LoadTexel(base + int2(1, 1), size);
    return clamp(color, min(min(a, b), min(c, d)), max(max(a, b), max(c, d)));
}

// sinc(x) * sinc(x / 2) on [0, 2).
float Lanczos2Weight(float x)
{
    x = abs(x);
    if (x < 0.0001)
        return 1.0;

    if (x >= 2.0)
        return 0.0;

    const float px = PI * x;
    return 2.0 * sin(px) * sin(0.5 * px) / (px * px);
}

// Separable Lanczos-2 over 4x4 texels, clamped to the central 2x2 (anti-ringing).
float3 Lanczos2(float2 uv, float2 size)
{
    const float2 position = uv * size - 0.5;
    const int2 base = int2(floor(position));
    const float2 f = position - floor(position);

    float wx[4];
    float wy[4];
    for (int i = 0; i < 4; ++i)
    {
        wx[i] = Lanczos2Weight(float(i - 1) - f.x);
        wy[i] = Lanczos2Weight(float(i - 1) - f.y);
    }

    float3 color = 0.0;
    float weightSum = 0.0;
    float3 lo = 65504.0;
    float3 hi = 0.0;
    for (int y = 0; y < 4; ++y)
    {
        for (int x = 0; x < 4; ++x)
        {
            const float3 texel = LoadTexel(base + int2(x - 1, y - 1), size);
            const float w = wx[x] * wy[y];
            color += texel * w;
            weightSum += w;

            const bool central = x >= 1 && x <= 2 && y >= 1 && y <= 2;
            lo = central ? min(lo, texel) : lo;
            hi = central ? max(hi, texel) : hi;
        }
    }

    return clamp(color / max(weightSum, 0.0001), lo, hi);
}

// Edge-adaptive reconstruction in the manner of FSR1's EASU (from its published description): the local luma
// gradient picks an edge direction, and a windowed Lanczos-2 approximation is stretched along the edge and kept
// narrow across it, so edges resolve without stair-steps while flat or noisy areas stay soft.
float EdgeLuma(float3 color)
{
    const float luma = Luminance(color);
    return luma / (1.0 + luma); // HDR-safe: a bright texel cannot dominate the direction
}

// Gradient of a centre texel from its cross neighbours, and how edge-like it is (1 = a step, 0 = a one-texel line).
void AccumulateDirection(float left, float center, float right, float up, float down, float weight,
                         inout float2 dir, inout float len)
{
    const float dx = right - left;
    const float dy = down - up;
    const float spanX = max(max(abs(right - center), abs(center - left)), 0.00001);
    const float spanY = max(max(abs(down - center), abs(center - up)), 0.00001);
    const float lenX = saturate(abs(dx) / spanX);
    const float lenY = saturate(abs(dy) / spanY);

    dir += float2(dx, dy) * weight;
    // A coherent shallow edge can have a near-zero gradient on one axis.
    len += max(lenX * lenX, lenY * lenY) * weight;
}

// Approximate Lanczos-2 base (zeros at 1 and 2) times a window whose width follows the edge strength.
void AccumulateTap(float3 color, float2 offset, float2 dir, float2 scale, float window, float clip,
                   inout float3 sum, inout float weightSum)
{
    const float2 rotated = float2(dot(offset, dir), dot(offset, float2(-dir.y, dir.x))) * scale;
    const float d2 = min(dot(rotated, rotated), clip);

    const float lobe = 2.0 / 5.0 * d2 - 1.0;
    const float taper = window * d2 - 1.0;
    const float base = 25.0 / 16.0 * lobe * lobe - (25.0 / 16.0 - 1.0);
    const float w = base * taper * taper;
    sum += color * w;
    weightSum += w;
}

// 12 taps:   b c
//          e f g h
//          i j k l
//            n o
float3 EdgeAdaptive(float2 uv, float2 size)
{
    const float2 position = uv * size - 0.5;
    const int2 p = int2(floor(position));
    const float2 f = position - floor(position);

    const float3 b = LoadTexel(p + int2(0, -1), size);
    const float3 c = LoadTexel(p + int2(1, -1), size);
    const float3 e = LoadTexel(p + int2(-1, 0), size);
    const float3 ff = LoadTexel(p, size);
    const float3 g = LoadTexel(p + int2(1, 0), size);
    const float3 h = LoadTexel(p + int2(2, 0), size);
    const float3 i = LoadTexel(p + int2(-1, 1), size);
    const float3 j = LoadTexel(p + int2(0, 1), size);
    const float3 k = LoadTexel(p + int2(1, 1), size);
    const float3 l = LoadTexel(p + int2(2, 1), size);
    const float3 n = LoadTexel(p + int2(0, 2), size);
    const float3 o = LoadTexel(p + int2(1, 2), size);

    const float lb = EdgeLuma(b);
    const float lc = EdgeLuma(c);
    const float le = EdgeLuma(e);
    const float lf = EdgeLuma(ff);
    const float lg = EdgeLuma(g);
    const float lh = EdgeLuma(h);
    const float li = EdgeLuma(i);
    const float lj = EdgeLuma(j);
    const float lk = EdgeLuma(k);
    const float ll = EdgeLuma(l);
    const float ln = EdgeLuma(n);
    const float lo = EdgeLuma(o);

    // Bilinear blend of the four centre texels' gradients at the output position.
    float2 dir = 0.0;
    float len = 0.0;
    AccumulateDirection(le, lf, lg, lb, lj, (1.0 - f.x) * (1.0 - f.y), dir, len);
    AccumulateDirection(lf, lg, lh, lc, lk, f.x * (1.0 - f.y), dir, len);
    AccumulateDirection(li, lj, lk, lf, ln, (1.0 - f.x) * f.y, dir, len);
    AccumulateDirection(lj, lk, ll, lg, lo, f.x * f.y, dir, len);

    // Stabilize the normal across a stair step using the full footprint. Only
    // reinforce agreeing gradients so opposite sides of thin lines stay separate.
    const float2 wide = float2(lh + ll - le - li, ln + lo - lb - lc) / 3.0;
    const float agreement = saturate(dot(dir, wide) / max(dot(wide, wide), 0.00001));
    dir = lerp(dir, wide, 0.5 * agreement);

    const float dirLengthSq = dot(dir, dir);
    const bool flat = dirLengthSq < 1.0 / 32768.0;
    dir = flat ? float2(1.0, 0.0) : dir * rsqrt(max(dirLengthSq, 1.0 / 32768.0));
    len = flat ? 0.0 : len * len;

    // Diagonal edges see texels farther apart (up to sqrt 2); stretch across, widen along the edge.
    const float stretch = 1.0 / max(abs(dir.x), abs(dir.y));
    const float2 scale = float2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    const float window = 0.5 - 0.29 * len;
    const float clip = 1.0 / window;

    float3 sum = 0.0;
    float weightSum = 0.0;
    AccumulateTap(b, float2(0.0, -1.0) - f, dir, scale, window, clip, sum, weightSum);
    AccumulateTap(c, float2(1.0, -1.0) - f, dir, scale, window, clip, sum, weightSum);
    AccumulateTap(e, float2(-1.0, 0.0) - f, dir, scale, window, clip, sum, weightSum);
    AccumulateTap(ff, float2(0.0, 0.0) - f, dir, scale, window, clip, sum, weightSum);
    AccumulateTap(g, float2(1.0, 0.0) - f, dir, scale, window, clip, sum, weightSum);
    AccumulateTap(h, float2(2.0, 0.0) - f, dir, scale, window, clip, sum, weightSum);
    AccumulateTap(i, float2(-1.0, 1.0) - f, dir, scale, window, clip, sum, weightSum);
    AccumulateTap(j, float2(0.0, 1.0) - f, dir, scale, window, clip, sum, weightSum);
    AccumulateTap(k, float2(1.0, 1.0) - f, dir, scale, window, clip, sum, weightSum);
    AccumulateTap(l, float2(2.0, 1.0) - f, dir, scale, window, clip, sum, weightSum);
    AccumulateTap(n, float2(0.0, 2.0) - f, dir, scale, window, clip, sum, weightSum);
    AccumulateTap(o, float2(1.0, 2.0) - f, dir, scale, window, clip, sum, weightSum);

    const float3 boxMin = min(min(ff, g), min(j, k));
    const float3 boxMax = max(max(ff, g), max(j, k));
    return clamp(sum / max(weightSum, 0.0001), boxMin, boxMax);
}

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    const float2 size = TextureSize(0, Frame).xy;
    const float4 bilinear = Frame.SampleLevel(sampler_Frame, ClampUV(input.uv, size), 0);

#if UPSAMPLE_FILTER == UPSAMPLE_CATMULL_ROM
    const float3 color = CatmullRom(input.uv, size);
#elif UPSAMPLE_FILTER == UPSAMPLE_LANCZOS2
    const float3 color = Lanczos2(input.uv, size);
#elif UPSAMPLE_FILTER == UPSAMPLE_EDGE_ADAPTIVE
    const float3 color = EdgeAdaptive(input.uv, size);
#else
    const float3 color = bilinear.rgb;
#endif

    PS_OUTPUT_Color output;
    output.color = float4(color, bilinear.a);
    return output;
}
