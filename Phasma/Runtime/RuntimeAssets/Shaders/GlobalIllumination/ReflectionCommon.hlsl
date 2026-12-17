#ifndef REFLECTION_COMMON_H
#define REFLECTION_COMMON_H
// Lumen-style reflections (ReflectionPass): one ray per pixel (Lumen's DownsampleFactor 1); ReflectionResolve.hlsl
// regenerates any pixel's ray direction and pdf with the same functions, so neither has to be stored.
#include "ProbeVolume.hlsl"
#include "ReflectionFade.hlsl"

#include "ReflectionSampling.hlsl"

#ifdef REFLECTIONS
[[vk::binding(6, 2)]] Texture2D<float> lr_traceDepth;
[[vk::binding(7, 2)]] Texture2D<float4> lr_traceNormal;
[[vk::binding(8, 2)]] Texture2D<float4> lr_traceMaterial; // srm target: x occlusion, y roughness, z metallic
#endif

// Reverse-Z orthographic depth increases toward the viewer. Scale offsets by the viewport half-height.
float3 ReflectionView(float4x4 invViewProj, float3 toCamera, out float receiverScale)
{
    if (invViewProj[3][3] != 0.0)
    {
        receiverScale = length(invViewProj[1].xyz);
        return normalize(invViewProj[2].xyz);
    }

    receiverScale = length(toCamera);
    return normalize(toCamera);
}
#endif
