#include "../Common/Structures.hlsl"
#include "../Common/Common.hlsl"

struct EdgeConstants
{
    float2 extent;
    float width;
    uint padding;
    // Matrix byte offset, packed color, corner byte offset, padding.
#if defined(PE_DX12)
    uint4 box0;
    uint4 box1;
    uint4 box2;
    uint4 box3;
    uint4 box4;
    uint4 box5;
    uint4 box6;
#else
    uint4 boxes[7];
#endif
};

[[vk::push_constant]] EdgeConstants pc;
[[vk::binding(1)]] ByteAddressBuffer corners;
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


#if defined(PE_DX12)
// Root constants require statically indexed loads.
uint4 LoadBox(uint index)
{
    switch (index)
    {
    case 0: return pc.box0;
    case 1: return pc.box1;
    case 2: return pc.box2;
    case 3: return pc.box3;
    case 4: return pc.box4;
    case 5: return pc.box5;
    default: return pc.box6;
    }
}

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
    uint4 box = LoadBox(edge / 12);
    uint2 offsets = box.z + edges[edge % 12] * 12;
    float4x4 transform = mul(LoadMatrix(box.x), GetViewProjection());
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
    output.color = UnpackColorRGBA(box.y);
    return output;
}
#else
VS_OUTPUT_AABB mainVS(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
    uint4 box = pc.boxes[instance];
    float3 position = asfloat(corners.Load3(box.z + vertex * 12));

    VS_OUTPUT_AABB output;
    output.position = ApplyViewportYConvention(
        mul(float4(position, 1.0f), mul(LoadMatrix(box.x), GetViewProjection())));
    output.color    = UnpackColorRGBA(box.y);
    return output;
}
#endif
