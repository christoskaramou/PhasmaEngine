#ifndef PE_WPO_HLSL
#define PE_WPO_HLSL

#ifndef PE_EDITOR_FLAG_WPO_DEFINED
#define PE_EDITOR_FLAG_WPO_DEFINED
static const uint PE_EDITOR_FLAG_WPO = 16384u; // Mesh_Constants.editorFlags bit 14
#endif

float4 PeLoadWpoTime(ByteAddressBuffer frameData)
{
    return asfloat(frameData.Load4(256u));
}

float3 PeEvaluateWpoOffset(float3 worldPos, float3 localPos, Mesh_Constants mc, float time, float2 windDir)
{
    if ((mc.editorFlags & PE_EDITOR_FLAG_WPO) == 0u || mc.wpoMode == 0u || abs(mc.wpoAmplitude) <= 1e-6f)
        return float3(0.0f, 0.0f, 0.0f);

    float amp = abs(mc.wpoAmplitude);
    float freq = max(mc.wpoFrequency, 0.01f);
    float speed = mc.wpoSpeed;
    float2 dir = windDir;
    float dirLen2 = dot(dir, dir);
    dir = dirLen2 > 1e-6f ? dir * rsqrt(dirLen2) : float2(0.8f, 0.6f);
    float2 perp = float2(-dir.y, dir.x);

    // Primary sway wave + secondary cross-wind flutter
    float phase1 = dot(worldPos.xz, dir) * freq + worldPos.y * (freq * 0.35f) + time * speed;
    float phase2 = dot(worldPos.xz, perp) * (freq * 2.1f) - worldPos.y * (freq * 0.7f) + time * (speed * 1.73f);
    float sway = sin(phase1) * 0.65f + sin(phase2) * 0.35f;
    float crossSway = cos(phase1 * 0.7f + phase2 * 0.5f) * 0.35f;
    float flutter = sin(phase2 * 1.9f + localPos.x * 3.1f + localPos.z * 2.7f) * 0.25f;

    // Smooth height-relative weight within mesh AABB so trunk bases/anchors move less than canopy tips
    float aabbH = max(mc.aabbMaxY - mc.aabbMinY, 1e-3f);
    float heightWeight = saturate((localPos.y - mc.aabbMinY) / aabbH);
    float weight = 0.25f + 0.75f * heightWeight;

    float3 rawOffset = float3(dir.x * sway + perp.x * crossSway,
                              flutter * 0.5f,
                              dir.y * sway + perp.y * crossSway) *
                       (amp * weight);

    // Strictly clamp magnitude to <= amp so conservative bounds padding by amp is 100% airtight!
    float len2 = dot(rawOffset, rawOffset);
    if (len2 > amp * amp)
        rawOffset *= amp * rsqrt(len2);

    return rawOffset;
}

#endif // PE_WPO_HLSL
