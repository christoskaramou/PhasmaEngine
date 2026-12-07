#define PE_OPENPBR_SHADE 1
#include "../Common/Structures.hlsl"

#ifndef CLUSTER_TILE_BUCKET
#define CLUSTER_TILE_BUCKET 0
#endif

[[vk::push_constant]] PushConstants_Lighting pc;

[[vk::binding(24, 0)]] StructuredBuffer<uint> pe_clusterTileLists;

static const float2 kClusterTileCorners[6] = {
    float2(0.0f, 0.0f),
    float2(1.0f, 0.0f),
    float2(0.0f, 1.0f),
    float2(0.0f, 1.0f),
    float2(1.0f, 0.0f),
    float2(1.0f, 1.0f),
};

struct VS_OUTPUT_ClusterTile
{
    float2 uv : TEXCOORD0;
    float4 position : SV_POSITION;
};

VS_OUTPUT_ClusterTile mainVS(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID)
{
    const uint2 fbSize = uint2(max(1.0f, pc.framebufferSize.x), max(1.0f, pc.framebufferSize.y));
    const uint tilesX = (fbSize.x + 15u) >> 4u;
    const uint tilesY = (fbSize.y + 15u) >> 4u;
    const uint bucketOffset = uint(CLUSTER_TILE_BUCKET) * (tilesX * tilesY);
    const uint packedTile = pe_clusterTileLists[bucketOffset + instanceId];

    const uint tileX = packedTile & 0xFFFFu;
    const uint tileY = packedTile >> 16u;

    const float2 pxMin = float2(float(tileX * 16u), float(tileY * 16u));
    const float2 pxMax = float2(float(min((tileX + 1u) * 16u, fbSize.x)),
                                float(min((tileY + 1u) * 16u, fbSize.y)));
    const float2 invSize = 1.0f / float2(fbSize);
    const float2 uvMin = pxMin * invSize;
    const float2 uvMax = pxMax * invSize;

    const float2 corner = kClusterTileCorners[vertexId];

    VS_OUTPUT_ClusterTile output;
    output.uv = lerp(uvMin, uvMax, corner);
    const float2 ndc = output.uv * 2.0f - 1.0f;
    output.position = ApplyViewportYConvention(float4(ndc, 0.0f, 1.0f));
    return output;
}
