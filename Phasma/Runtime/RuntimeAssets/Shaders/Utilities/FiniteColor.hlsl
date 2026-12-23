#ifndef FINITE_COLOR_H_
#define FINITE_COLOR_H_

// Half the RGBA16F limit, so additive bloom and particles cannot overflow a later pass.
static const float MAX_RADIANCE = 32768.0;

// One infinite or NaN pixel would spread through every later filter. Infinity becomes the brightest colour and NaN
// black. A bit test, not isnan: WGSL has none.
float3 FiniteColor(float3 color)
{
    const uint3 magnitude = asuint(color) & 0x7FFFFFFFu;
    const bool isNumber = all(magnitude <= 0x7F800000u);
    return isNumber ? clamp(color, 0.0, MAX_RADIANCE) : 0.0;
}

#endif
