#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

TexSamplerDecl(0, 0, Mask)
[[vk::push_constant]] PushConstants_SelectionOutline pc;

// The mask RT uses the default color-RT sampler, which is LINEAR + REPEAT. A ring-search read past
// the viewport border would wrap to the opposite edge (still covering the mesh) and draw a phantom
// outline there when a selection runs off-screen. Clamp UV to the texel-center band: at a texel
// center the bilinear weight on the wrapped neighbor is exactly zero, so this reads pure edge
// coverage (0 outside the silhouette) with no wrap contribution -- equivalent to clamp-to-edge.
// ponytail: in-shader clamp instead of a dedicated clamp sampler; only this pass reads the mask.
float SampleMask(float2 uv, float2 texel)
{
    return Mask.Sample(sampler_Mask, clamp(uv, 0.5 * texel, 1.0 - 0.5 * texel)).r;
}

// Average the solid band and native fade samples over the mask pixel's display footprint.
// A one-pixel line at half resolution thus contributes half coverage, not zero or two pixels.
float ScaledCoverage(float start, float pitch, float solid, float fade)
{
    float end = start + pitch;
    float coverage = clamp(solid - start, 0.0, pitch);
    float fadeStart = max(start - solid, 0.0);
    float fadeEnd = min(end - solid, fade);

    [loop] for (float i = floor(fadeStart); i < fadeEnd; i += 1.0)
    {
        float weight = min(i + 1.0, fadeEnd) - max(i, fadeStart);
        coverage += weight * (1.0 - smoothstep(0.0, fade, i + 1.0));
    }

    return coverage / pitch;
}

// X-ray selection outline from an R8 coverage mask. A bounded ring search estimates the signed
// pixel distance to the silhouette edge; the line is solid out to `thickness` and smoothsteps off
// over `outerFade` outward / `innerFade` inward.
// ponytail: 16 dirs x reach px, early-rejected for the empty majority. Editor overlay over selected
// meshes only. Upgrade to a jump-flood SDF if very thick outlines ever get costly.
PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    PS_OUTPUT_Color output;

    float2 texel = pc.params0.xy;
    float thickness = pc.params0.z;
    float innerFade = pc.params0.w;
    float outerFade = pc.params1.x;

    float2 displayPitch = pc.params1.yz;
    bool integrateCoverage = any(displayPitch != 1.0) || frac(thickness) != 0.0;
    float reach = (thickness + max(innerFade, outerFade)) / min(displayPitch.x, displayPitch.y) + 1.0;
    float center = SampleMask(input.uv, texel);

    // Cheap reject: pixel is neither inside a selected silhouette nor within `reach` of one.
    float coarse = center;
    [unroll] for (int k = 0; k < 8; ++k)
    {
        float a = 0.78539816 * k; // 45 deg steps
        float2 d = float2(cos(a), sin(a)) * texel;
        coarse = max(coarse, SampleMask(input.uv + d * reach, texel));
        coarse = max(coarse, SampleMask(input.uv + d * (reach * 0.5), texel));
        if (integrateCoverage)
            coarse = max(coarse, SampleMask(input.uv + d, texel));
    }
    if (integrateCoverage ? coarse <= 0.0 : coarse < 0.5)
    {
        // No selected silhouette in reach: leave the frame untouched (do NOT write a
        // transparent texel — that would replace display if blend is disabled).
        discard;
        output.color = float4(0.0, 0.0, 0.0, 0.0);
        return output;
    }

    // Keep unit mask steps so a thin silhouette cannot fall between display-spaced samples.
    bool inside = center > 0.5;
    float dist = integrateCoverage ? reach * max(displayPitch.x, displayPitch.y) : reach;
    float pitch = 1.0;
    [loop] for (int dir = 0; dir < 16; ++dir)
    {
        float a = 0.39269908 * dir; // 22.5 deg steps
        float2 direction = float2(cos(a), sin(a));
        float2 dirStep = direction * texel;
        [loop] for (float r = 1.0; r <= reach; r += 1.0)
        {
            float s = SampleMask(input.uv + dirStep * r, texel);
            if ((s > 0.5) != inside)
            {
                float stepPx = integrateCoverage ? length(direction * displayPitch) : 1.0;
                float candidate = integrateCoverage ? (r - 1.0) * stepPx : r;
                if (candidate < dist)
                {
                    dist = candidate;
                    pitch = stepPx;
                }
                break;
            }
        }
    }

    float sd = inside ? -dist : dist; // <0 inside the object, >0 outside
    float alpha;
    if (integrateCoverage)
        alpha = ScaledCoverage(dist, pitch, inside ? 0.0 : thickness, inside ? innerFade : outerFade);
    else if (sd >= 0.0)
        alpha = 1.0 - smoothstep(thickness, thickness + max(outerFade, 1e-3), sd);
    else
        alpha = 1.0 - smoothstep(0.0, max(innerFade, 1e-3), -sd);

    float finalAlpha = saturate(alpha) * pc.color.a;
    if (finalAlpha <= 0.0)
        discard;

    output.color = float4(pc.color.rgb, finalAlpha);
    return output;
}
