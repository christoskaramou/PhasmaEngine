#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

TexSamplerDecl(0, 0, Display)

struct DisplayConstants
{
    float peakNits;
};
[[vk::push_constant]] ConstantBuffer<DisplayConstants> pc;

PS_OUTPUT_Color mainPS(PS_INPUT_UV input)
{
    PS_OUTPUT_Color output;
    output.color = Display.SampleLevel(sampler_Display, input.uv, 0);
    if (pc.peakNits > 0.0)
    {
        // Extended sRGB display and UI -> linear scRGB, same Rec.709 primaries, 80 nits per unit.
        float3 nits = SrgbToLinear(output.color.rgb) * 203.0;
        float peak = max(max(nits.r, nits.g), nits.b);
        output.color.rgb = nits * (pc.peakNits / max(pc.peakNits, peak)) / 80.0;
    }

    return output;
}
