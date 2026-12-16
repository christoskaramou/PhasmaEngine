#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

static const int MAX_DATA_SIZE = 2048; // TODO: calculate on init
#if defined(PE_DX12)
struct EdgeConstants
{
    float2 extent;
    uint meshDataOffset;
    uint color;
    float width;
    uint cornerByteOffset;
};

[[vk::push_constant]] EdgeConstants pc;
[[vk::binding(1)]] ByteAddressBuffer corners;
#else
[[vk::push_constant]] PushConstants_AABB pc;
#endif

[[vk::binding(0)]] ByteAddressBuffer data;

float4x4 LoadMatrix(uint offset)
{
    float4x4 result;
    result[0] = asfloat(data.Load4(offset + 0 * 16));
    result[1] = asfloat(data.Load4(offset + 1 * 16));
    result[2] = asfloat(data.Load4(offset + 2 * 16));
    result[3] = asfloat(data.Load4(offset + 3 * 16));
    return result;
}

float4x4 GetViewProjection() { return LoadMatrix(0); }
float4x4 GetMeshMatrix()     { return LoadMatrix(pc.meshDataOffset); }

#if defined(PE_DX12)
// Clip the centerline before perspective division, including reverse Z.
bool ClipDepth(inout float4 a, inout float4 b, float da, float db)
{
    if (da < 0 && db < 0)
        return false;

    if (da < 0)
        a = lerp(a, b, da / (da - db));
    else if (db < 0)
        b = lerp(b, a, db / (db - da));

    return true;
}

VS_OUTPUT_AABB mainVS(uint vertex : SV_VertexID, uint edge : SV_InstanceID)
{
    // One four-vertex strip per pair in Scene::s_aabbIndices.
    static const uint2 edges[12] = {
        uint2(0,1), uint2(1,2), uint2(2,3), uint2(3,0),
        uint2(4,5), uint2(5,6), uint2(6,7), uint2(7,4),
        uint2(0,4), uint2(1,5), uint2(2,6), uint2(3,7)
    };
    uint2 offsets = pc.cornerByteOffset + edges[edge] * 12;
    float4x4 transform = mul(GetMeshMatrix(), GetViewProjection());
    float4 a = mul(float4(asfloat(corners.Load3(offsets.x)), 1), transform);
    float4 b = mul(float4(asfloat(corners.Load3(offsets.y)), 1), transform);

    VS_OUTPUT_AABB output = (VS_OUTPUT_AABB)0;
    output.position = float4(0, 0, -1, 1);
    if (!ClipDepth(a, b, a.z, b.z))
        return output;

    if (!ClipDepth(a, b, a.w - a.z, b.w - b.z) || min(a.w, b.w) <= 0)
        return output;

    float2 delta = (b.xy / b.w - a.xy / a.w) * pc.extent;
    if (dot(delta, delta) == 0)
        return output;

    float2 normal = normalize(float2(-delta.y, delta.x));
    float4 position = vertex < 2 ? a : b;
    float side = (vertex & 1) ? 1.0 : -1.0;
    position.xy += side * normal * pc.width * position.w / pc.extent;

    output.position = ApplyViewportYConvention(position);
    output.color = UnpackColorRGBA(pc.color);
    return output;
}
#else
VS_OUTPUT_AABB mainVS(VS_INPUT_Position input)
{
    VS_OUTPUT_AABB output;
    output.position = ApplyViewportYConvention(
        mul(float4(input.position, 1.0f), mul(GetMeshMatrix(), GetViewProjection())));
    output.color    = UnpackColorRGBA(pc.color);
    return output;
}
#endif
