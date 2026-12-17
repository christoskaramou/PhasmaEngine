#include "../Common/Common.hlsl"
#include "../Common/MaterialFlags.hlsl"
#include "../Common/Structures.hlsl"
#include "../Common/DeformedGeometry.hlsl"
#include "../Gbuffer/PBR.hlsl"
#include "../Common/IBL.hlsl"

struct MeshInfoGPU
{
    uint indexOffset;
    uint vertexOffset;
    uint deformedOffset;
    uint renderType;   // 1: Opaque, 2: AlphaCut, 3: AlphaBlend, 4: Transmission
    uint constantsIndex;
    int textures[5];
};

struct HitPayload
{
    float3 radiance;
    float  t;
    uint   hitKind;
    uint   rayType; // 0: Primary, 1: Shadow
    uint   depth;
    uint   isRefractive;
    float  alpha;   // Alpha channel for blending
    float  opaqueTMax;
    float  coneWidth;  // ray cone (RT_RayConeLodBase): width at the ray's origin, world units
    float  coneSpread; // and its growth per unit of distance; both 0 sample mip 0
    float3 previousXYW; // primary camera hit only; 64 bytes total including skipBlended
    uint   skipBlended; // probe passes' rays: alpha-blend and Transmission surfaces are invisible to them, the legacy
                        // any-hit's GI_PROBES rule, which MaterialX hit groups (one any-hit for every pass) read here
};

struct Vertex
{
    float3 position;
    float2 uv;
    float3 normal;
    float4 tangent;
    float4 color;
};

// --- ByteAddressBuffer data ---
// PerFrameData                 -> 4 * sizeof(mat4)
// Constant Buffer indices      -> num of draw calls * sizeof(uint)
// for (num of draw calls)
//      MeshData               -> sizeof(mat4) * 2
//      MeshConstants          -> sizeof(mat4)
// --- ByteAddressBuffer data ---

// Set 0
[[vk::binding(0, 0)]] RaytracingAccelerationStructure tlas;
#ifdef HDR_SCENE
[[vk::binding(1, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> output;
#else
[[vk::binding(1, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<float4> output;
#endif
[[vk::binding(2, 0)]] ByteAddressBuffer data;
[[vk::binding(3, 0)]] StructuredBuffer<Mesh_Constants> constants;
[[vk::binding(4, 0)]] SamplerState material_sampler;
[[vk::binding(5, 0)]] ByteAddressBuffer rtDeformed;
[[vk::binding(6, 0)]] ByteAddressBuffer geometry;
[[vk::binding(7, 0)]] StructuredBuffer<MeshInfoGPU> meshInfos;
[[vk::binding(8, 0)]] TextureCube skybox;
[[vk::binding(9, 0)]] Texture2D LutIBL;
[[vk::binding(10, 0)]] Texture2D<float> depthBuffer;
[[vk::binding(11, 0)]] StructuredBuffer<MaterialGpuData> materialTable;
[[vk::binding(12, 0)]] Texture2D pe_textures[] : register(t0, space100);

// Set 1
[[vk::binding(0, 1)]] cbuffer LightSystemUBO
{

    uint cb_numDirectionalLights;
    uint cb_numPointLights;
    uint cb_numSpotLights;
    uint cb_numAreaLights;
    uint cb_offsetDirectionalLights;
    uint cb_offsetPointLights;
    uint cb_offsetSpotLights;
    uint cb_offsetAreaLights;
};
[[vk::binding(1, 1)]] cbuffer PassUBO
{
    float4x4 cb_invViewProj;
    float4x4 cb_invView;
    float4x4 cb_invProj;
    float4 cb_camPos;
    uint cb_shadows;
    uint cb_use_Disney_PBR;
    float cb_iblIntensity;
    uint cb_IBL;
    uint cb_renderMode;  // 0=Raster, 1=Hybrid, 2=RayTracing
    uint cb_orthographicCamera;
    uint cb_linearColor; // decode authored colours at hits
    uint cb_envSamples;  // MaterialX hits: openpbr_env_samples
    uint cb_frame;       // frame counter: TraceSunShadow's sample sequence
    float cb_sunTanHalfAngle; // tan(sun_angular_diameter / 2); 0 = hard sun shadows
    uint cb_physicalFalloff;  // physical_point_falloff: local lights fall off by inverse square (RT_DistanceFalloff)
    uint cb_shadowMaps;       // raster/Hybrid ReflectionPass: sun shadow from the cascaded maps (RT_MappedSunShadow)
    float4 cb_lens; // xy: aperture radius, focus distance (metres)
    float4 cb_camForward;     // the camera's forward axis: cascade selection, as LightingPS's viewDepth
    float4 cb_cascadeViewZ;   // each cascade's far distance along it (ShadowPass::GetCascadeViewZ)
    float4 cb_cascadeTexel;   // each cascade's world-space texel size (normal bias)
    float4 cb_shadowParams;   // x normal bias, y PCF radius in texels, z 1 / map size, w cascade count
    float4x4 cb_shadowCascades[4];
    float2 cb_jitterDelta;
    uint cb_primaryMotion;
    uint cb_pathSample;
};

// Set 2
[[vk::binding(2, 1)]] ByteAddressBuffer LightsBuffer;

// Primary-hit device depth for RTDepthResolvePass (full RT). Set 1 because set 0 ends with the
// unbounded texture array (binding 12), which must stay the last binding of its set.
[[vk::image_format("r32f")]][[vk::binding(3, 1)]] RWTexture2D<float> rtDepth;
#ifdef REFLECTIONS
[[vk::binding(10, 1)]] Texture2D rs_shadowMaps[4]; // ShadowPass's depth maps (slots past the cascade count repeat one)
[[vk::binding(11, 1)]] SamplerComparisonState rs_shadowSampler;
#endif

// LightingPS's physical_point_falloff: windowed inverse square for point, spot and area lights (intensity in luminance *
// distance^2), else the hit's own artistic falloff.
float RT_DistanceFalloff(float dist, float range, float artistic)
{
    if (cb_physicalFalloff == 0u)
        return artistic;

    const float window = saturate(1.0 - (dist / range) * (dist / range));
    return window * window / max(dist * dist, 1e-4);
}

// 1 when nothing blocks the ray up to dist, the any-hits' transmittance through alpha-blended surfaces and Transmission
// meshes' tints, 0 when opaque geometry does.
float3 TraceTransmittance(float3 origin, float3 dir, float dist)
{
    RayDesc ray;
    ray.Origin    = origin;
    ray.Direction = dir;
    ray.TMin      = 0.001; // Reduced bias to avoid leaks
    ray.TMax      = dist;

    HitPayload shadowPayload = (HitPayload)0;
    shadowPayload.radiance = 1.0.xxx; // Init as visible
    shadowPayload.t        = 0.0; // Init as Hit -> Miss will set to -1.0
    shadowPayload.hitKind  = 0;
    shadowPayload.rayType  = 1; // Mark as Shadow Ray
    shadowPayload.coneWidth = 0.0; // any-hit alpha tests sample mip 0
    shadowPayload.coneSpread = 0.0;
    shadowPayload.skipBlended = 0; // shadows keep glass's tint

    TraceRay(
        tlas,
        RAY_FLAG_SKIP_CLOSEST_HIT_SHADER | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH,
        0xFF,
        0, 0, 0,
        ray,
        shadowPayload
    );

    if (shadowPayload.t != -1.0)
        return 0.0;

    return shadowPayload.radiance;
}

float TraceVisibility(float3 origin, float3 dir, float dist)
{
    return dot(TraceTransmittance(origin, dir, dist), 1.0 / 3.0);
}

#if defined(GI_SHADING) || defined(REFLECTIONS)
// Ray-traced shading and reflection hits trace each world probe's visibility (ProbeVolume.hlsl); probe and screen-probe
// rays keep the distance moments alone, as up to 8 more rays per hit would multiply their cost.
#define GI_TRACED_VISIBILITY 1

// Only first hits on opaque surfaces trace it (depth 0: camera hits and the Reflections pass's own). Glass and
// alpha-blend surfaces, whose diffuse light barely shows, and hits seen through them or in a Full RT mirror keep the
// moments: each traced lookup is up to 9 rays per cascade, so a glass chain of 4-5 shaded hits traced about 80 per
// pixel (Full RT close to two transparent spheres 15 -> 55 ms, 2026-11-06).
static bool rt_traceProbeVisibility = true;
#endif
#if defined(GI_PROBES) || defined(GI_SHADING)
#include "../GlobalIllumination/ProbeVolume.hlsl"
#endif
#ifdef SCREEN_PROBES
#include "../GlobalIllumination/ScreenProbeCommon.hlsl"
#endif
#ifdef REFLECTIONS
#include "../GlobalIllumination/ReflectionCommon.hlsl"
#endif

// Helper functions for loading lights
DirectionalLight LoadDirectionalLight(uint index)
{
    uint offset = cb_offsetDirectionalLights + index * 48;
    DirectionalLight light;
    light.color = asfloat(LightsBuffer.Load4(offset));
    light.position = asfloat(LightsBuffer.Load4(offset + 16));
    light.rotation = asfloat(LightsBuffer.Load4(offset + 32));
    return light;
}

PointLight LoadPointLight(uint index)
{
    uint offset = cb_offsetPointLights + index * 32;
    PointLight light;
    light.color = asfloat(LightsBuffer.Load4(offset));
    light.position = asfloat(LightsBuffer.Load4(offset + 16));
    return light;
}

SpotLight LoadSpotLight(uint index)
{
    uint offset = cb_offsetSpotLights + index * 64;
    SpotLight light;
    light.color = asfloat(LightsBuffer.Load4(offset));
    light.position = asfloat(LightsBuffer.Load4(offset + 16));
    light.rotation = asfloat(LightsBuffer.Load4(offset + 32));
    light.params = asfloat(LightsBuffer.Load4(offset + 48));
    return light;
}

AreaLight LoadAreaLight(uint index)
{
    uint offset = cb_offsetAreaLights + index * 64;
    AreaLight light;
    light.color = asfloat(LightsBuffer.Load4(offset));
    light.position = asfloat(LightsBuffer.Load4(offset + 16));
    light.rotation = asfloat(LightsBuffer.Load4(offset + 32));
    light.size = asfloat(LightsBuffer.Load4(offset + 48));
    return light;
}

static const uint MATRIX_SIZE = 64u;

// Utilities

float4x4 LoadMatrix(uint offset)
{
    float4x4 result;

    result[0] = asfloat(data.Load4(offset + 0 * 16));
    result[1] = asfloat(data.Load4(offset + 1 * 16));
    result[2] = asfloat(data.Load4(offset + 2 * 16));
    result[3] = asfloat(data.Load4(offset + 3 * 16));

    return result;
}

MaterialGpuData LoadMaterial(uint id)
{
    return materialTable[constants[id].materialId];
}

bool IsSelfLitMaterial(float3 emissive, MaterialGpuData mat)
{
    float emissiveStrength = max(emissive.r, max(emissive.g, emissive.b));
    return emissiveStrength > 0.001 && mat.attenuationColor.w < 0.5;
}

float4 SampleArray(float2 uv, uint index)
{
    if (index == 0xFFFFFFFF)
        return float4(1.0, 1.0, 1.0, 1.0);

    return pe_textures[NonUniformResourceIndex(index)].SampleLevel(material_sampler, uv, 0);
}

// Ray cones (Akenine-Moller et al., "Improved Shader and Texture Level of Detail Using Ray Cones", JCGT 2021): the LOD of a
// texture lookup at a hit, without the texture's own 0.5 * log2(width * height). The triangle's texel density, the cone's
// width at the hit and the hit's obliquity. World positions and the ray direction; -1000 (mip 0) for a degenerate triangle.
float RT_RayConeLodBase(float3 p0, float3 p1, float3 p2, float2 uv0, float2 uv1, float2 uv2, float3 dir, float coneWidth)
{
    const float3 facet = cross(p1 - p0, p2 - p0);
    const float worldArea = length(facet);
    const float2 e1 = uv1 - uv0;
    const float2 e2 = uv2 - uv0;
    const float uvArea = abs(e1.x * e2.y - e2.x * e1.y);
    if (!(worldArea > 1e-12) || !(uvArea > 1e-12))
        return -1000.0;

    const float cosine = abs(dot(facet / worldArea, normalize(dir)));
    return 0.5 * log2(uvArea / worldArea) + log2(max(coneWidth, 1e-8)) - log2(max(cosine, 1e-3));
}

// The cone's width where the ray hit (closest-hit and any-hit stages).
float RT_ConeWidthAtHit(HitPayload payload)
{
    return payload.coneWidth + payload.coneSpread * RayTCurrent();
}

// SampleArray at a ray-cone LOD (RT_RayConeLodBase).
float4 SampleArrayCone(float2 uv, uint index, float lodBase)
{
    if (index == 0xFFFFFFFF)
        return float4(1.0, 1.0, 1.0, 1.0);

    uint width;
    uint height;
    pe_textures[NonUniformResourceIndex(index)].GetDimensions(width, height);
    const float lod = lodBase + 0.5 * log2(float(width) * float(height));
    return pe_textures[NonUniformResourceIndex(index)].SampleLevel(material_sampler, uv, max(lod, 0.0));
}

// One camera pixel's ray cone along a column of `height` pixels, from the inverse projection: a perspective camera's angle
// per pixel (spread), or an orthographic camera's parallel rays' pixel height in world units (width).
void RT_PixelCone(float height, out float width, out float spread)
{
    const float4 a = mul(float4(0.0, 0.0, 1.0, 1.0), cb_invProj);
    const float4 b = mul(float4(0.0, 2.0 / height, 1.0, 1.0), cb_invProj);
    const float3 pa = a.xyz / a.w;
    const float3 pb = b.xyz / b.w;
    const bool orthographic = cb_orthographicCamera != 0;
    width = orthographic ? length(pb - pa) : 0.0;
    spread = orthographic ? 0.0 : length(normalize(pb) - normalize(pa));
}

// Matrices
float4x4 GetViewProjection()                  { return LoadMatrix(0); }
float4x4 GetPreviousViewProjection()          { return LoadMatrix(64); }
float4x4 GetMeshMatrix(uint id)               { return LoadMatrix(constants[id].meshDataOffset); }
float4x4 GetMeshPreviousMatrix(uint id)       { return LoadMatrix(constants[id].meshDataOffset + MATRIX_SIZE); }

void RT_LoadPose(uint base, uint index, out float3 position, out float3 normal, out float4 tangent)
{
    const uint offset = base + index * PE_DEFORMED_VERTEX_SIZE;
    position = asfloat(rtDeformed.Load3(offset + 32u));
    normal = asfloat(rtDeformed.Load3(offset + 48u));
    tangent = asfloat(rtDeformed.Load4(offset + 64u));
}

#ifdef LIVE_PATH_TRACING
// Ortho W is constant. Store NDC.xy and distance from the near plane (which can be negative).
// Reserve zero for misses and invalid reprojections. Projection changes invalidate history.
float3 PtProjection(float4 clip)
{
    if (cb_orthographicCamera == 0)
        return clip.xyw;

    if (!(clip.w > 0.0 && clip.z >= 0.0 && clip.z <= clip.w))
        return 0.0.xxx;

    float3 ndc = clip.xyz / clip.w;
    float scale = cb_invProj[2][2];
    float distanceFromNear = (scale > 0.0 ? ndc.z : 1.0 - ndc.z) * abs(scale);
    return float3(ndc.xy, distanceFromNear + 0.001);
}
#endif

float2 RT_PreviousNdc(float3 previous)
{
#ifdef LIVE_PATH_TRACING
    if (cb_orthographicCamera != 0)
        return previous.xy;
#endif
    return previous.xy / previous.z;
}

void RT_PrimaryMotion(inout HitPayload payload, uint instanceId, uint3 indices, float3 bary)
{
#if defined(LIVE_PATH_TRACING) || (defined(GI_SHADING) && !defined(REFLECTIONS))
    if (cb_primaryMotion != 0 && payload.depth == 0 && payload.rayType == 0)
    {
        const MeshInfoGPU mesh = meshInfos[instanceId];
        float4 clip;
        if (mesh.deformedOffset != 0u)
        {
            // Ray barycentrics are already perspective-correct. Divide only after interpolation in raygen.
            const uint3 offsets = mesh.deformedOffset + indices * PE_DEFORMED_VERTEX_SIZE + 16u;
            clip = asfloat(rtDeformed.Load4(offsets.x)) * bary.x
                 + asfloat(rtDeformed.Load4(offsets.y)) * bary.y
                 + asfloat(rtDeformed.Load4(offsets.z)) * bary.z;
        }
        else
        {
            // Rigid LOD and cluster proxies need the BLAS-space intersection, not the shading triangle.
            float3 localHit = ObjectRayOrigin() + ObjectRayDirection() * RayTCurrent();
            float4 previous = mul(float4(localHit, 1.0), GetMeshPreviousMatrix(mesh.constantsIndex));
            clip = mul(previous, GetPreviousViewProjection());
        }

#ifdef LIVE_PATH_TRACING
        payload.previousXYW = PtProjection(clip);
#else
        payload.previousXYW = clip.xyw;
#endif
    }
#endif
}

// Textures - Passing defaults matching PBR expectations
float4 GetBaseColor(uint id, float2 uv)          { return SampleArray(uv, constants[id].meshImageIndex[0]); }
float4 GetMetallicRoughness(uint id, float2 uv)  { return SampleArray(uv, constants[id].meshImageIndex[1]); } // M=0, R=1
float4 GetNormal(uint id, float2 uv)             { return SampleArray(uv, constants[id].meshImageIndex[2]); }
float4 GetOcclusion(uint id, float2 uv)          { return SampleArray(uv, constants[id].meshImageIndex[3]); }
float4 GetEmissive(uint id, float2 uv)           { return SampleArray(uv, constants[id].meshImageIndex[4]); }

// The same at a closest hit's ray-cone LOD.
float4 GetBaseColor(uint id, float2 uv, float lod)          { return SampleArrayCone(uv, constants[id].meshImageIndex[0], lod); }
float4 GetMetallicRoughness(uint id, float2 uv, float lod)  { return SampleArrayCone(uv, constants[id].meshImageIndex[1], lod); }
float4 GetNormal(uint id, float2 uv, float lod)             { return SampleArrayCone(uv, constants[id].meshImageIndex[2], lod); }
float4 GetOcclusion(uint id, float2 uv, float lod)          { return SampleArrayCone(uv, constants[id].meshImageIndex[3], lod); }
float4 GetEmissive(uint id, float2 uv, float lod)           { return SampleArrayCone(uv, constants[id].meshImageIndex[4], lod); }



uint3 GetIndices(uint meshId, uint primitiveId)
{
    uint indexOffset = meshInfos[meshId].indexOffset;
    uint offset = indexOffset + primitiveId * 3 * 4; // 3 indices * 4 bytes
    return geometry.Load3(offset);
}

Vertex GetVertex(uint meshId, uint vertexIndex)
{
    uint vertexOffset = meshInfos[meshId].vertexOffset;
    uint offset = vertexOffset + vertexIndex * 96;

    Vertex v;
    v.uv = asfloat(geometry.Load2(offset + 12));
    v.color = asfloat(geometry.Load4(offset + 48));

    const uint base = meshInfos[meshId].deformedOffset;
    if (base != 0u)
    {
        RT_LoadPose(base, vertexIndex, v.position, v.normal, v.tangent);
    }
    else
    {
        v.position = asfloat(geometry.Load3(offset));
        v.normal = asfloat(geometry.Load3(offset + 20));
        v.tangent = asfloat(geometry.Load4(offset + 32));
    }

    return v;
}

// Calculate Tangent from triangle geometry and UVs
float3 GetTriangleTangent(float3 v0, float3 v1, float3 v2, float2 uv0, float2 uv1, float2 uv2)
{
    float3 edge1 = v1 - v0;
    float3 edge2 = v2 - v0;
    float2 deltaUV1 = uv1 - uv0;
    float2 deltaUV2 = uv2 - uv0;

    float det = deltaUV1.x * deltaUV2.y - deltaUV2.x * deltaUV1.y;
    float f = 1.0f / det;
    if (isinf(f) || isnan(f))
        return float3(1,0,0);

    float3 tangent;
    tangent.x = f * (deltaUV2.y * edge1.x - deltaUV1.y * edge2.x);
    tangent.y = f * (deltaUV2.y * edge1.y - deltaUV1.y * edge2.y);
    tangent.z = f * (deltaUV2.y * edge1.z - deltaUV1.y * edge2.z);

    return length(tangent) > 0.0f ? normalize(tangent) : float3(1, 0, 0);
}

// Improved Single-Scatter Energy Compensation (Kulla-Conty approx)
float3 ComputeIBL(float3 N,
                  float3 V,
                  float3 albedo,
                  float metallic,
                  float roughness,
                  float3 F0,
                  float2 envBRDF,
                  float diffuseWeight = 1.0,
                  float specularWeight = 1.0)
{
    return ComputeIBL_Common(
        N, V, albedo, metallic, roughness, F0, 1.0,
        skybox, material_sampler, envBRDF, diffuseWeight, specularWeight
    );
}

// Full RT's specular for a smooth camera hit: the mirror direction, traced as ReflectionPass traces it in raster and
// Hybrid (Full RT has no G-buffer for that pass). It replaces the environment's specular lobe.
// ponytail: one mirror ray, no GGX sampling or denoise, so roughness up to 0.4 reads sharper than the Reflections pass;
// sample the lobe and accumulate if rough mirrors in Full RT ever matter.
static const float RT_REFLECTION_MAX_ROUGHNESS = 0.4; // REFLECTION_MAX_ROUGHNESS (ReflectionCommon.hlsl)
// Hits this deep still trace their mirror ray, so a mirror seen through glass or an alpha-blend surface reflects
// (camera -> glass -> its exit -> the floor at depth 2). The reflected hit, at depth 3, traces only shadow rays: the
// fifth nested ray (RayTracingPass maxRecursionDepth 5).
static const uint RT_REFLECTION_MAX_DEPTH = 2;

float3 TraceSpecularReflection(HitPayload payload, float3 origin, float3 N, float3 V, float3 F0, float2 envBRDF,
                               float3 energyCompensation, float roughness, float coneWidth)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = reflect(-V, N);
    ray.TMin = 0.01;
    ray.TMax = 10000.0;

    HitPayload next = (HitPayload)0;
    next.t = -1.0;
    next.alpha = 1.0;
    next.depth = payload.depth + 1;
    next.opaqueTMax = 10000.0;
    next.coneWidth = coneWidth;
    next.coneSpread = payload.coneSpread + roughness * roughness;
    next.skipBlended = payload.skipBlended;
    TraceRay(tlas, RAY_FLAG_NONE, 0xFF, 0, 0, 0, ray, next);

    const float3 radiance = next.hitKind == HIT_KIND_TRIANGLE_BACK_FACE && next.t >= 0.0 ? 0.0.xxx : next.radiance;
    return max(radiance, 0.0) * (F0 * envBRDF.x + envBRDF.y) * energyCompensation;
}

// Shadow rays leave from the smooth surface the vertex normals describe (Hanika, "Hacking the Shadow Terminator", Ray
// Tracing Gems II, ch. 4): from the flat triangle, a point the interpolated normal still lights near the terminator
// shadows itself on the neighbouring facets, a hard faceted arc. The offset from the triangle to that surface, in the
// vertices' space; zero on flat and concave parts.
float3 ShadowTerminatorOffset(float3 p0, float3 p1, float3 p2, float3 n0, float3 n1, float3 n2, float3 barycentrics)
{
    float3 p = p0 * barycentrics.x + p1 * barycentrics.y + p2 * barycentrics.z;
    float3 below = min(0.0, dot(p - p0, n0)) * n0 * barycentrics.x;
    below += min(0.0, dot(p - p1, n1)) * n1 * barycentrics.y;
    below += min(0.0, dot(p - p2, n2)) * n2 * barycentrics.z;
    return -below;
}

// Every light's shadow ray: RGB, so glass tints point, spot and area light as it tints the sun.
float3 TraceShadowRay(float3 origin, float3 dir, float dist)
{
    if (cb_shadows == 0)
        return 1.0;

    return TraceTransmittance(origin, dir, dist);
}

// The sun is a disk sun_angular_diameter wide: each frame the shadow ray aims at another point of it (a per-pixel offset
// into the R2 sequence), and the passes' temporal filters (reflection history, TAA, probe averages) turn the hits into a
// penumbra. L points to the sun's centre.
#ifdef REFLECTIONS
// Raster and Hybrid reflection hits take the sun's shadow from the cascaded maps the lit frame uses (Lighting.hlsl
// CalculateShadows: its biases, biasMat and 3x3 bilinear PCF, no cascade blend), so a mirror shows the shadow edge
// the surface shows directly. False outside every cascade (behind the camera, past shadow_distance): those trace.
bool RT_MappedSunShadow(float3 P, float3 N, float3 L, out float3 visibility)
{
    visibility = 1.0;
    const float depth = dot(P - cb_camPos.xyz, cb_camForward.xyz);
    const uint count = min((uint)cb_shadowParams.w, 4u);
    if (cb_shadowMaps == 0u || depth < 0.0)
        return false;

    for (uint i = 0; i < count; ++i)
    {
        if (depth >= cb_cascadeViewZ[i])
            continue;

        const float NdL = saturate(dot(N, L));
        const float texel = cb_shadowParams.z;
        const float zBias = clamp(texel * tan(acos(NdL)), 0.0, texel * 2.0);
        const float normalBiasScale = lerp(0.35, 2.5, 1.0 - NdL);
        const float3 biased = P + N * cb_shadowParams.x * normalBiasScale * cb_cascadeTexel[i];
        float4 sc = mul(float4(biased, 1.0), cb_shadowCascades[i]);
        sc.xy = sc.xy * 0.5 + 0.5 * sc.w; // biasMat
        sc.z += zBias;
        const float3 proj = sc.xyz / sc.w;
        if (any(proj.xy < 0.0) || any(proj.xy > 1.0) || proj.z < 0.0 || proj.z > 1.0)
            return false;

        const float offset = max(cb_shadowParams.y, 0.0) * texel;
        float lit = 0.0;
        [unroll] for (int x = -1; x <= 1; ++x)
        {
            [unroll] for (int y = -1; y <= 1; ++y)
            {
                const float2 uv = proj.xy + float2(x, y) * offset;
                lit += rs_shadowMaps[NonUniformResourceIndex(i)].SampleCmpLevelZero(rs_shadowSampler, uv, proj.z);
            }
        }

        visibility = lit / 9.0;
        return true;
    }

    return false;
}
#endif

#ifdef PATH_TRACING
float2 PtCameraPair(uint pairIndex);
float PtPanel(AreaLight light, float3 P, float3 N, float3 V, float3 forward,
              float roughness, float2 u, out float3 target);
#endif

float3 TraceSunShadow(float3 origin, float3 L, float3 N)
{
#ifdef REFLECTIONS
    float3 mapped;
    if (RT_MappedSunShadow(origin, N, L, mapped))
        return mapped;
#endif

    float3 dir = L;
    if (cb_sunTanHalfAngle > 0.0)
    {
#ifdef PATH_TRACING
        // Pairs 0..13 belong to the camera and four path vertices. Restart with the path history.
        float2 u = PtCameraPair(14u);
#else
        uint2 pixel = DispatchRaysIndex().xy;
        uint seed = pixel.x + 65536u * pixel.y;
        float2 offset = float2(ProbeRandom(seed), ProbeRandom(seed ^ 0x9E3779B9u));
        float2 u = frac(offset + float(cb_frame % 4096u) * float2(0.7548776662, 0.5698402910));
#endif

        float3 helper = abs(L.y) < 0.99 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0);
        float3 tangent = normalize(cross(helper, L));
        float3 bitangent = cross(L, tangent);
        float radius = sqrt(u.x) * cb_sunTanHalfAngle;
        float angle = 6.28318530718 * u.y;
        dir = normalize(L + (tangent * cos(angle) + bitangent * sin(angle)) * radius);
    }

    return TraceShadowRay(origin, dir, 10000.0);
}

// Area light shadow rays aim at the rectangle's centre and stop 1% short of it, so a fixture touching the emitter (a
// lamp's bulb) does not shadow its own light. The lighting keeps its representative point; aimed at that specular
// point instead, a light set inside a lamp shade was hidden from most of the table, and sampling the whole rectangle
// per frame left a 1 m window light's penumbra as noise without a denoiser.
// ponytail: hard shadows from the centre; several stratified rays (and a denoiser) for soft area shadows.
float3 TraceAreaShadow(float3 origin, float3 centre)
{
    float3 toCentre = centre - origin;
    float dist = length(toCentre);
    return TraceShadowRay(origin, toCentre / max(dist, 1e-6), dist * 0.99);
}

float3 RT_DirectLight(DirectionalLight light, float3 worldPos, float3 materialNormal, float3 V, float3 albedo, float metallic, float roughness, float3 F0, float occlusion, float3 shadow, float3 energyCompensation)
{
    roughness = max(roughness, 0.04);

    float3 lightDir = RotateVectorByQuat(float3(0, 0, -1), light.rotation); // Ray direction (from light)
    float3 L        = normalize(-lightDir); // To-light vector for PBR
    float3 H        = normalize(V + L);

    float NoV_clamped = clamp(dot(materialNormal, V), 0.001, 1.0);
    float NoL_raw = dot(materialNormal, L);
    float NoL_clamped = clamp(NoL_raw, 0.001, 1.0);
    float HoV = clamp(dot(H, V), 0.001, 1.0);

    float intensity = light.color.w;

    float3 specularFresnel = Fresnel(F0, HoV);

    float NoL_sat = saturate(NoL_raw);

    float3 specRef;
    if (cb_use_Disney_PBR != 0u)
        specRef = light.color.rgb * intensity * NoL_sat * shadow * CookTorranceSpecular_Disney(materialNormal, H, NoL_clamped, NoV_clamped, specularFresnel, roughness);
    else
        specRef = light.color.rgb * intensity * NoL_sat * shadow * CookTorranceSpecular_GSchlick(materialNormal, H, NoL_clamped, NoV_clamped, specularFresnel, roughness);

    specRef *= energyCompensation;

    float3 diffRef;
    if (cb_use_Disney_PBR != 0u)
    {
        float LoH = clamp(dot(L, H), 0.001, 1.0);
        float3 disneyDiffuse = DisneyDiffuse(albedo, NoV_clamped, NoL_clamped, LoH, roughness);
        diffRef = light.color.rgb * intensity * NoL_sat * shadow * (1.0 - specularFresnel) * disneyDiffuse;
    }
    else
    {
        diffRef = light.color.rgb * intensity * NoL_sat * shadow * (1.0 - specularFresnel) * (albedo / PI);
    }

    float3 diffuseLight = diffRef * (1.0 - metallic) * occlusion;

    return diffuseLight + specRef;
}

float3 RT_ComputePointLight(int index, float3 worldPos, float3 shadowOrigin, float3 materialNormal, float3 V, float3 albedo, float metallic, float roughness, float3 F0, float occlusion, float3 energyCompensation)
{
    roughness = max(roughness, 0.04);

    PointLight light = LoadPointLight(index);
    float3 lightPos = light.position.xyz; // .xyz
    float3 lightDirFull = worldPos - lightPos;
    float dist = length(lightDirFull);
    float range = light.position.w; // radius is .w

    if (dist > range) return 0.0;

    float3 L = normalize(-lightDirFull);
    float3 H = normalize(V + L);

    float attenuation = 1.0 - (dist / range);
    attenuation = RT_DistanceFalloff(dist, range, attenuation * attenuation); // Quadratic

    // Shadow
    float3 shadow = TraceShadowRay(shadowOrigin, L, dist);

    float NoV_clamped = clamp(dot(materialNormal, V), 0.001, 1.0);
    float NoL_raw = dot(materialNormal, L);
    float NoL_clamped = clamp(NoL_raw, 0.001, 1.0);
    float HoV = clamp(dot(H, V), 0.001, 1.0);

    float intensity = light.color.w;

    float3 specularFresnel = Fresnel(F0, HoV);

    float NoL_sat = saturate(NoL_raw);

    float3 specRef;
    if (cb_use_Disney_PBR != 0u)
        specRef = light.color.rgb * intensity * attenuation * NoL_sat * shadow * CookTorranceSpecular_Disney(materialNormal, H, NoL_clamped, NoV_clamped, specularFresnel, roughness);
    else
        specRef = light.color.rgb * intensity * attenuation * NoL_sat * shadow * CookTorranceSpecular_GSchlick(materialNormal, H, NoL_clamped, NoV_clamped, specularFresnel, roughness);

    specRef *= energyCompensation;

    float3 diffRef;
    if (cb_use_Disney_PBR != 0u)
    {
        float LoH = clamp(dot(L, H), 0.001, 1.0);
        float3 disneyDiffuse = DisneyDiffuse(albedo, NoV_clamped, NoL_clamped, LoH, roughness);
        diffRef = light.color.rgb * intensity * attenuation * NoL_sat * shadow * (1.0 - specularFresnel) * disneyDiffuse;
    }
    else
    {
        diffRef = light.color.rgb * intensity * attenuation * NoL_sat * shadow * (1.0 - specularFresnel) * (albedo / PI);
    }

    float3 diffuseLight = diffRef * (1.0 - metallic) * occlusion;

    return diffuseLight + specRef;
}

float3 RT_ComputeSpotLight(int index, float3 worldPos, float3 shadowOrigin, float3 materialNormal, float3 V, float3 albedo, float metallic, float roughness, float3 F0, float occlusion, float3 energyCompensation)
{
    roughness = max(roughness, 0.04);

    SpotLight light = LoadSpotLight(index);
    float3 lightPos = light.position.xyz; // .xyz
    float3 lightDirFull = worldPos - lightPos;
    float dist = length(lightDirFull);
    float range = light.position.w; // range is .w

    if (dist > range) return 0.0;

    // Convert to Direction Vector using Quaternion
    float3 spotDir = normalize(RotateVectorByQuat(float3(0, 0, -1), light.rotation));
    float3 L = normalize(-lightDirFull);
    float theta = dot(-L, spotDir);

    float cutoffCos = cos(radians(light.params.x)); // angle is params.x
    float outerCutoffCos = cos(radians(light.params.x + light.params.y)); // falloff is params.y

    if (theta < outerCutoffCos) return 0.0;

    float spotIntensity = smoothstep(outerCutoffCos, cutoffCos, theta);

    float attenuation = 1.0 - (dist / range);
    attenuation = RT_DistanceFalloff(dist, range, max(0.0, attenuation * attenuation));

    // Shadow
    float3 shadow = TraceShadowRay(shadowOrigin, L, dist);

    float intensity = light.color.w; // intensity is .w

    // PBR calc
    float3 H = normalize(V + L);
    float NoV_clamped = clamp(dot(materialNormal, V), 0.001, 1.0);
    float NoL_raw = dot(materialNormal, L);
    float NoL_clamped = clamp(NoL_raw, 0.001, 1.0);
    float HoV = clamp(dot(H, V), 0.001, 1.0);

    float3 specularFresnel = Fresnel(F0, HoV);
    float NoL_sat = saturate(NoL_raw);

    float3 specRef;
    if (cb_use_Disney_PBR != 0u)
        specRef = light.color.rgb * intensity * attenuation * spotIntensity * NoL_sat * shadow * CookTorranceSpecular_Disney(materialNormal, H, NoL_clamped, NoV_clamped, specularFresnel, roughness);
    else
        specRef = light.color.rgb * intensity * attenuation * spotIntensity * NoL_sat * shadow * CookTorranceSpecular_GSchlick(materialNormal, H, NoL_clamped, NoV_clamped, specularFresnel, roughness);

    specRef *= energyCompensation;

    float3 diffRef;
    if (cb_use_Disney_PBR != 0u)
    {
        float LoH = clamp(dot(L, H), 0.001, 1.0);
        float3 disneyDiffuse = DisneyDiffuse(albedo, NoV_clamped, NoL_clamped, LoH, roughness);
        diffRef = light.color.rgb * intensity * attenuation * spotIntensity * NoL_sat * shadow * (1.0 - specularFresnel) * disneyDiffuse;
    }
    else
    {
        diffRef = light.color.rgb * intensity * attenuation * spotIntensity * NoL_sat * shadow * (1.0 - specularFresnel) * (albedo / PI);
    }

    float3 diffuseLight = diffRef * (1.0 - metallic) * occlusion;

    return diffuseLight + specRef;
}

float3 RT_ComputeAreaLight(int index, float3 worldPos, float3 shadowOrigin, float3 materialNormal, float3 V, float3 albedo, float metallic, float roughness, float3 F0, float occlusion, float3 energyCompensation,
                           bool candidate = false, float3 panelPoint = 0.0.xxx)
{
    roughness = max(roughness, 0.04);

    AreaLight light = LoadAreaLight(index);
    float3 lightPos = light.position.xyz;
    float  range    = light.position.w;
    float width     = light.size.x;
    float height    = light.size.y;

    // Light Vectors using Quaternion
    float3 lightForward = normalize(RotateVectorByQuat(float3(0, 0, -1), light.rotation));
#ifdef PATH_TRACING
    float3 N = materialNormal;
    float3 targetPoint = panelPoint;
    float weight = 1.0;
    if (!candidate)
        weight = PtPanel(light, worldPos, N, V, lightForward, roughness,
                           PtCameraPair(15u + uint(index)), targetPoint);
    float closestDist = distance(worldPos, targetPoint);
    if (closestDist >= range || closestDist <= 0.001)
        return 0.0.xxx;
#else
    float3 lightRight = normalize(cross(lightForward, float3(0, 1, 0)));
    float3 lightUp    = normalize(cross(lightRight, lightForward));

    // 2. Find closest point on area light to WorldPos for Attenuation/Range
    float3 toLight = worldPos - lightPos;
    float distPlane = dot(toLight, lightForward);
    float3 pointOnPlane = worldPos - lightForward * distPlane;
    float3 localPoint = pointOnPlane - lightPos;

    float u = dot(localPoint, lightRight);
    float v = dot(localPoint, lightUp);

    u = clamp(u, -width * 0.5, width * 0.5);
    v = clamp(v, -height * 0.5, height * 0.5);

    float3 closestPoint = lightPos + lightRight * u + lightUp * v;
    float3 L_closest_vec = closestPoint - worldPos;
    float closestDist = length(L_closest_vec);

    if (closestDist > range)
        return 0.0;

    // 3. Specular Representative Point (Karis)
    float3 N = materialNormal;
    float3 R = reflect(-V, N);

    // Intersect reflection ray with plane
    float denom = dot(R, lightForward);
    float3 targetPoint = closestPoint; // Default to closest point

    if (abs(denom) > 0.001)
    {
        float t = dot(lightPos - worldPos, lightForward) / denom;
        if (t > 0)
        {
            float3 intersectP = worldPos + t * R;
            float3 localP = intersectP - lightPos;
            float u_spec = dot(localP, lightRight);
            float v_spec = dot(localP, lightUp);

            u_spec = clamp(u_spec, -width * 0.5, width * 0.5);
            v_spec = clamp(v_spec, -height * 0.5, height * 0.5);

            targetPoint = lightPos + lightRight * u_spec + lightUp * v_spec;
        }
    }
#endif

    // Use targetPoint for lighting vector L
    float3 L_vec = targetPoint - worldPos;
    float distToTarget = length(L_vec);
    float3 L = normalize(L_vec);

    // Attenuation
    // Use closestDist for range falloff to maintain shape
    float lightDistRatio = closestDist / range;
    float attenuation = (1.0 - lightDistRatio * lightDistRatio);
    attenuation = max(0.0, attenuation);
    attenuation *= attenuation;

    // Use distToTarget for inverse square to keep intensity correct at distance
    float distSq = distToTarget * distToTarget;
    attenuation /= cb_physicalFalloff != 0u ? max(distSq, 1e-4) : distSq + 1.0;

    float lightOutputCos = dot(-L, lightForward);
    if (lightOutputCos <= 0.0) return 0.0;

    // Shadow (using L to target point)
#ifdef PATH_TRACING
    if (dot(N, L) <= 0.0)
        return 0.0.xxx;

    // Engine intensity is total output, averaged over the rectangle.
    if (weight <= 0.0)
        return 0.0.xxx;

    float3 shadow = 1.0.xxx;
    if (!candidate)
        shadow = weight * TraceAreaShadow(shadowOrigin, targetPoint);
#else
    float3 shadow = TraceAreaShadow(shadowOrigin, lightPos);
#endif

    float3 areaColor = light.color.xyz * light.color.w * attenuation * lightOutputCos;

    // Standard PBR ...
    float3 H = normalize(V + L);

    float NoV = clamp(dot(N, V), 0.001, 1.0);
    float NoL = clamp(dot(N, L), 0.001, 1.0);
    float HoV = clamp(dot(H, V), 0.001, 1.0);

    float3 specularFresnel  = Fresnel(F0, HoV);

    float3 specRef;
    if (cb_use_Disney_PBR != 0u)
        specRef = NoL * shadow * CookTorranceSpecular_Disney(N, H, NoL, NoV, specularFresnel, roughness);
    else
        specRef = NoL * shadow * CookTorranceSpecular_GSchlick(N, H, NoL, NoV, specularFresnel, roughness);
    specRef *= energyCompensation;

    float3 diffRef;
    if (cb_use_Disney_PBR != 0u)
    {
        float LoH = clamp(dot(L, H), 0.001, 1.0);
        float3 disneyDiffuse = DisneyDiffuse(albedo, NoV, NoL, LoH, roughness);
        diffRef = NoL * shadow * (1.0 - specularFresnel) * disneyDiffuse;
    }
    else
    {
        diffRef = NoL * shadow * (1.0 - specularFresnel) * (albedo / PI);
    }

    float3 reflectedLight   = specRef;
    float3 diffuseLight     = diffRef * (1.0 - metallic) * occlusion;

    return areaColor * (reflectedLight + diffuseLight);
}

// MaterialX GI-probe hits (MaterialHitMain.slang) light their surface as the legacy closest-hit does. These helpers are a copy
// of its fold and lighting (RayTrace.hlsl), which keeps its inline code so legacy shader binaries stay unchanged: change both.

// GI and reflection rays light their hits as Lumen's surface cache does: diffuse only, the specular colour folded into the
// albedo as Unreal's EnvBRDFApproxFullyRough (diffuse + 0.45 x specular colour). A sharp highlight on a mirror would
// otherwise reach the probes as fireflies.
void RT_FoldSurfaceCache(inout float3 albedo, inout float metallic, inout float roughness, inout float3 F0)
{
    albedo = albedo * (1.0 - metallic) + F0 * 0.45;
    metallic = 0.0;
    roughness = 1.0;
    F0 = 0.0.xxx;
}

// Single-scatter energy compensation from the split-sum LUT; envBRDF is its (scale, bias).
float3 RT_EnergyCompensation(float NdV, float roughness, float3 F0, out float2 envBRDF)
{
    envBRDF = LutIBL.SampleLevel(material_sampler, float2(NdV, roughness), 0).xy;
    float E = envBRDF.x + envBRDF.y;
    return 1.0 + F0 * (1.0 / max(E, 0.001) - 1.0);
}

// The hit lighting of an opaque, non-self-lit surface: probe and sky ambient, then every light with its shadow ray.
// Emission is the caller's.
float3 RT_LightOpaque(float3 P,
                      float3 shadowOrigin,
                      float3 N,
                      float3 V,
                      float3 albedo,
                      float metallic,
                      float roughness,
                      float3 F0,
                      float occlusion,
                      float2 envBRDF,
                      float3 energyCompensation,
                      bool skipArea = false)
{
    float3 lighting = 0.0.xxx;
#ifndef PATH_TRACING
    float diffuseIBL = 1.0;
#if defined(GI_PROBES) || defined(GI_SHADING)
    float4 indirect = ProbeLighting(P, N);
    float indirectScale = 1.0;
#ifdef GI_SHADING
    indirectScale = gi_intensity;
#endif
    if (indirect.a > 0.0 && indirectScale > 0.0)
    {
        float3 diffuseWeight = max(0.0, 1.0 - (F0 * envBRDF.x + envBRDF.y) * energyCompensation) * (1.0 - metallic);
        lighting += indirect.rgb * albedo * diffuseWeight * (indirectScale * indirect.a / PI);
        diffuseIBL = 1.0 - indirect.a;
    }
#endif
    if (cb_IBL != 0)
        lighting += ComputeIBL(N, V, albedo, metallic, roughness, F0, envBRDF, diffuseIBL) * cb_iblIntensity;
    lighting *= occlusion;
#endif

    // Direct Lighting
#ifdef PATH_TRACING
    for (uint i = 0; i < cb_numDirectionalLights; i++)
    {
        DirectionalLight sun = LoadDirectionalLight(i);
        float3 L = normalize(RotateVectorByQuat(float3(0, 0, 1), sun.rotation));
        if (dot(N, L) <= 0.0 || sun.color.w <= 0.0)
            continue;

        float3 visibility = TraceSunShadow(shadowOrigin, L, N);
        lighting += RT_DirectLight(sun, P, N, V, albedo, metallic, roughness, F0, occlusion,
                                   visibility, energyCompensation);
    }
#else
    // Assuming single sun for now, or loop for multiple
    DirectionalLight sun = LoadDirectionalLight(0);
    float3 sunDir = normalize(RotateVectorByQuat(float3(0, 0, -1), sun.rotation));
    float3 L = normalize(-sunDir); // Negate: direction is ray dir, L is to-light
    float3 sunShadow = TraceSunShadow(shadowOrigin, L, N);
    for (uint i = 0; i < cb_numDirectionalLights; i++)
    {
        // Only shadowing the first one for now as per previous logic (or optimize shadow tracing)
        float3 s = (i == 0) ? sunShadow : float3(1.0, 1.0, 1.0);
        lighting += RT_DirectLight(LoadDirectionalLight(i), P, N, V, albedo, metallic, roughness, F0, occlusion, s,
                                   energyCompensation);
    }
#endif

    // Point Lights
    for (uint p = 0; p < cb_numPointLights; p++)
    {
        if (LoadPointLight(p).color.w > 0.0) // intensity is .w
        {
            float dist = distance(P, LoadPointLight(p).position.xyz); // position is .xyz
            if (dist < LoadPointLight(p).position.w) // radius is .w
            {
                lighting += RT_ComputePointLight(p, P, shadowOrigin, N, V, albedo, metallic, roughness, F0, occlusion,
                                                 energyCompensation);
            }
        }
    }

    // Spot Lights
    for (uint j = 0; j < cb_numSpotLights; j++)
    {
        if (LoadSpotLight(j).color.w > 0.0) // intensity is .w
            lighting += RT_ComputeSpotLight(j, P, shadowOrigin, N, V, albedo, metallic, roughness, F0, occlusion,
                                            energyCompensation);
    }

    if (skipArea)
        return lighting;

    // Area Lights
    for (uint k = 0; k < cb_numAreaLights; k++)
    {
        if (LoadAreaLight(k).color.w > 0.0)
            lighting += RT_ComputeAreaLight(k, P, shadowOrigin, N, V, albedo, metallic, roughness, F0, occlusion,
                                            energyCompensation);
    }

    return lighting;
}

#ifdef PATH_TRACING
#include "PathTracing.hlsl"
#endif
