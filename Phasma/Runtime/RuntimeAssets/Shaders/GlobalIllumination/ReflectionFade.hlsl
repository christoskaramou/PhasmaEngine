#ifndef REFLECTION_FADE_H
#define REFLECTION_FADE_H

#define REFLECTION_MAX_ROUGHNESS 0.4
#define REFLECTION_FADE_START (REFLECTION_MAX_ROUGHNESS - 0.1)

float ReflectionFade(float roughness)
{
    return smoothstep(REFLECTION_FADE_START, REFLECTION_MAX_ROUGHNESS, roughness);
}

// Negative frame counts mark traces without usable probes. Only lighting knows the actual environment BRDF.
float ReflectionEnvironmentWeight(float frames, float roughness)
{
    return frames < 0.0 ? ReflectionFade(roughness) : 0.0;
}

#endif
