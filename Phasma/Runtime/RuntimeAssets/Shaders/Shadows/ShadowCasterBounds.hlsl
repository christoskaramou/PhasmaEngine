// World bounds of a caster as ShadowsVS draws it. Include after Structures.hlsl and ClusterCommon.hlsl.
struct PeCasterBounds
{
    float3 min;
    float3 max;
};

PeCasterBounds PeTransformBounds(float3 localMin, float3 localMax, float4x4 worldMatrix)
{
    const float3 translation = float3(worldMatrix[3][0], worldMatrix[3][1], worldMatrix[3][2]);

    PeCasterBounds bounds;
    bounds.min = translation;
    bounds.max = translation;

    for (int i = 0; i < 3; ++i)
    {
        const float3 axis = float3(worldMatrix[i][0], worldMatrix[i][1], worldMatrix[i][2]);
        const float3 a = axis * localMin[i];
        const float3 b = axis * localMax[i];
        bounds.min += min(a, b);
        bounds.max += max(a, b);
    }

    return bounds;
}

// skinBoundsOffset: byte offset of the posed bounds in nodeData, 0 for a rigid caster.
PeCasterBounds PeShadowCasterBounds(Mesh_Constants mesh,
                                    ByteAddressBuffer nodeData,
                                    float4x4 worldMatrix,
                                    uint skinBoundsOffset)
{
    const float3 localMin = float3(mesh.aabbMinX, mesh.aabbMinY, mesh.aabbMinZ);
    const float3 localMax = float3(mesh.aabbMaxX, mesh.aabbMaxY, mesh.aabbMaxZ);

    PeCasterBounds bounds = PeTransformBounds(localMin, localMax, worldMatrix);
    if (skinBoundsOffset != 0u)
    {
        bounds.min = asfloat(nodeData.Load3(skinBoundsOffset));
        bounds.max = asfloat(nodeData.Load3(skinBoundsOffset + 16u));
    }

    if ((mesh.editorFlags & PE_EDITOR_FLAG_WPO) != 0u)
    {
        const float wpoPad = abs(mesh.wpoAmplitude);
        bounds.min -= wpoPad;
        bounds.max += wpoPad;
    }

    return bounds;
}
