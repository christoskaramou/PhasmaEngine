#include "RTCommon.hlsl"

#if RT_MOTION == 1
[[vk::image_format("rg16f")]][[vk::binding(14, 1)]] RWTexture2D<float2> rtVelocity;
#elif RT_MOTION == 2
[[vk::image_format("rgba16f")]][[vk::binding(14, 1)]] RWTexture2D<float4> rtVelocity;
#elif RT_MOTION == 3
[[vk::image_format("rgba32f")]][[vk::binding(14, 1)]] RWTexture2D<float4> rtVelocity;
#endif

#ifdef PATH_TRACING
[[vk::binding(16, 1)]] [[vk::image_format("rgba32f")]] RWTexture2D<float4> ptHistory;

#ifdef LIVE_PATH_TRACING
[[vk::binding(18, 1)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> ptMotionDepth;

float4 PtMotionDepth(uint2 pixel, float3 previousXYW, float currentDepth)
{
    if (!(currentDepth > 0.0 && currentDepth <= 65504.0))
        return 0.0.xxxx;

    // The inverse projection in raygen uses top-left UV directly on both APIs. Reproject the sampled
    // surface to the previous image relative to this texel's center, not the jittered ray.
    float2 center = (float2(pixel) + 0.5) / float2(DispatchRaysDimensions().xy);
    if (previousXYW.z > 0.0 && previousXYW.z <= 65504.0)
    {
        float2 motion = RT_PreviousNdc(previousXYW) * 0.5 + 0.5 - center;
        if (all(abs(motion) <= 65504.0))
            return float4(motion, previousXYW.z, currentDepth);
    }

    return float4(0.0, 0.0, 0.0, currentDepth);
}
#endif

float PtCentreInverseDepth(float3 forward, float spread)
{
    RayDesc ray;
    ray.Origin = cb_camPos.xyz;
    ray.Direction = normalize(forward);
    ray.TMin = cb_camPos.w;
    ray.TMax = 3.402823466e+38f;

    HitPayload focus = (HitPayload)0;
    focus.t = -1.0;
    focus.coneSpread = spread;
    focus.opaqueTMax = ray.TMax;
    focus.rayType = 2u;
    TraceRay(tlas, RAY_FLAG_NONE, 0xFF, 0, 0, 0, ray, focus);
    return focus.t > 0.0 ? rcp(focus.t) : 0.0;
}
#endif

[shader("raygeneration")]
void raygeneration()
{
#ifdef SCREEN_PROBES
    // Screen probes (ScreenProbePlace.hlsl): 8x8 rays per tile probe. A ray that runs out of length takes the world
    // probes' far-field radiance; it runs to the far-field start plus the distance to the farthest world probe it
    // interpolates (about the same again), so no surface falls between where it ends and where a world probe's
    // far-field ray begins. A back-face hit means the ray slipped into a closed interior and carries no light.
    uint2 launch = DispatchRaysIndex().xy;
    uint2 tile = launch / 8;
    float4 probe = sp_probePositions.Load(int3(tile, 0));
    float3 probeNormal = sp_probeNormals.Load(int3(tile, 0)).xyz;
    float4 directionPdf = gi_rayDirections.Load(int3(launch, 0));
    if (probe.w <= 0.0 || directionPdf.w <= 0.0 || dot(probeNormal, directionPdf.xyz) <= 0.0)
    {
        output[launch] = 0.0.xxxx; // no probe, or a direction under the surface (dark lower hemisphere)
        return;
    }
    RayDesc ray;
    ray.Origin = probe.xyz + probeNormal * max(0.01, 0.002 * probe.w);
    ray.Direction = directionPdf.xyz;
    ray.TMin = 0.001;
    float handOffEdge;
    uint handOff = min(ProbeCascadeAt(probe.xyz, false, handOffEdge), max(gi_cascadeCount, 1u) - 1);
    ray.TMax = 2.0 * ProbeFarFieldStart(handOff);
    HitPayload payload = (HitPayload)0;
    payload.t = -1.0;
    payload.alpha = 1.0;
    payload.opaqueTMax = ray.TMax;
    payload.coneSpread = sqrt(2.0 * PI / 64.0); // each of the tile's 8x8 rays covers 1/64 of the hemisphere
    payload.skipBlended = 1;
    TraceRay(tlas, RAY_FLAG_NONE, 0xFF, 0, 0, 0, ray, payload);
    float3 radiance;
    if (payload.t >= 0.0)
        radiance = payload.hitKind == HIT_KIND_TRIANGLE_BACK_FACE ? 0.0.xxx : payload.radiance;
    else
        radiance = WorldRadianceCache(probe.xyz, probeNormal, ray.Direction, payload.radiance);
    output[launch] = float4(max(radiance, 0.0), payload.t >= 0.0 ? payload.t : ray.TMax);
#elif defined(REFLECTIONS)
    // Reflections (ReflectionCommon.hlsl): one GGX ray per pixel up to REFLECTION_MAX_ROUGHNESS, long
    // enough to reach anything in the scene. Hits are shaded like probe hits (direct light, world probe irradiance,
    // emission); misses take the sky. rgb radiance, a hit distance (< 0: nothing traced).
    uint2 launch = DispatchRaysIndex().xy;
    uint2 pixel = launch;
    uint width, height;
    lr_traceDepth.GetDimensions(width, height);
    float depth = all(pixel < uint2(width, height)) ? lr_traceDepth.Load(int3(pixel, 0)) : 0.0;
    float roughness = lr_traceMaterial.Load(int3(pixel, 0)).y;
    if (depth == 0.0 || roughness >= REFLECTION_MAX_ROUGHNESS)
    {
        output[launch] = float4(0.0, 0.0, 0.0, -1.0);
        return;
    }
    float3 position = GetPosFromUV((float2(pixel) + 0.5) / float2(width, height), depth, cb_invViewProj);
    float3 N = normalize(lr_traceNormal.Load(int3(pixel, 0)).xyz * 2.0 - 1.0);
    float receiverScale;
    float3 V = ReflectionView(cb_invViewProj, cb_camPos.xyz - position, receiverScale);
    float4 sample = ReflectionSample(N, V, roughness, ReflectionRandom(pixel, gi_frame));
    if (dot(sample.xyz, N) <= 0.0)
    {
        output[launch] = 0.0.xxxx; // under the surface: a sample without light
        return;
    }
    RayDesc ray;
    ray.Origin = position + N * max(0.01, 0.002 * receiverScale);
    ray.Direction = sample.xyz;
    ray.TMin = 0.001;
    ray.TMax = cb_camPos.w; // ReflectionPass primary trace distance in world units
    HitPayload payload = (HitPayload)0;
    payload.t = -1.0;
    payload.alpha = 1.0;
    payload.opaqueTMax = ray.TMax;
    // The cone leaves the pixel's footprint on the surface and spreads by the camera's pixel angle (a mirror keeps it)
    // plus the GGX lobe's width (alpha = roughness^2).
    float pixelWidth;
    float pixelSpread;
    RT_PixelCone(float(height), pixelWidth, pixelSpread);
    payload.coneWidth = pixelWidth + pixelSpread * receiverScale;
    payload.coneSpread = pixelSpread + roughness * roughness;
    payload.skipBlended = 0; // a mirror shows glass and alpha-blend surfaces (2026-11-05)
    TraceRay(tlas, RAY_FLAG_NONE, 0xFF, 0, 0, 0, ray, payload);
    float3 radiance = payload.t >= 0.0 && payload.hitKind == HIT_KIND_TRIANGLE_BACK_FACE ? 0.0.xxx : payload.radiance;
    output[launch] = float4(max(radiance, 0.0), payload.t >= 0.0 ? payload.t : ray.TMax);
#elif defined(GI_PROBES)
    uint2 launch = DispatchRaysIndex().xy;
    if (ProbeReuseRow(launch.y))
        return;

    uint cascade = ProbeCascade(launch.y);
    // Last frame's relocation, from the history atlas this pass reads (ProbeUpdate.hlsl).
    float3 relocation = 0.0.xxx;
    uint oldProbe;
    if (ProbeHistoryIndex(launch.y, oldProbe))
        relocation = ProbeOffset(oldProbe);

    RayDesc ray;
    ray.Origin = ProbePosition(launch.y) + relocation;
    ray.Direction = gi_rayDirections.Load(int3(launch.xy, 0)).xyz;
    ray.TMin = 0.001;
    ray.TMax = ProbeMaxDistance(cascade);
    HitPayload payload = (HitPayload)0;
    payload.t = -1.0;
    payload.alpha = 1.0;
    payload.opaqueTMax = ray.TMax;
    const float probeConeSpread = sqrt(4.0 * PI / float(DispatchRaysDimensions().x)); // each ray's share of the sphere
    payload.coneSpread = probeConeSpread;
    payload.skipBlended = 1;
    TraceRay(tlas, RAY_FLAG_NONE, 0xFF, 0, 0, 0, ray, payload);
    float distance = payload.t < 0.0 ? ray.TMax : payload.t;
    if (payload.hitKind == HIT_KIND_TRIANGLE_BACK_FACE && payload.t >= 0.0)
        distance = -distance;
    output[launch] = float4(max(payload.radiance, 0.0), distance);
    // Far-field radiance for the screen probes' hand-off (Lumen's radiance cache): what the ray sees beyond the probe's
    // interpolation footprint, so a screen probe interpolating this probe never takes light from the far side of a
    // thin wall next to it. A ray that already reaches past the footprint keeps its own hit; one continued from inside
    // geometry (a back face first) has none.
    float footprint = ProbeFarFieldStart(cascade);
    float4 far = float4(max(payload.radiance, 0.0), distance < 0.0 ? -1.0 : 1.0);
    if (payload.t >= 0.0 && payload.t < footprint && footprint < ray.TMax)
    {
        RayDesc farRay = ray;
        farRay.Origin = ray.Origin + ray.Direction * footprint;
        farRay.TMax = ray.TMax - footprint;
        HitPayload farPayload = (HitPayload)0;
        farPayload.t = -1.0;
        farPayload.alpha = 1.0;
        farPayload.opaqueTMax = farRay.TMax;
        farPayload.coneWidth = probeConeSpread * footprint;
        farPayload.coneSpread = probeConeSpread;
        farPayload.skipBlended = 1;
        TraceRay(tlas, RAY_FLAG_NONE, 0xFF, 0, 0, 0, farRay, farPayload);
        bool inside = farPayload.t >= 0.0 && farPayload.hitKind == HIT_KIND_TRIANGLE_BACK_FACE;
        far = float4(max(farPayload.radiance, 0.0), inside ? -1.0 : 1.0);
    }
    gi_farRays[launch] = far;
#else
    uint3 launchIndex = DispatchRaysIndex();
    uint3 launchDim   = DispatchRaysDimensions();

    // Sample in internal pixel coordinates before unprojecting either camera type.
    float2 pixelCenter = (float2)launchIndex.xy + 0.5.xx;
#if defined(PATH_TRACING) && !defined(LIVE_PATH_TRACING)
    pixelCenter += PtCameraPair(0u) - 0.5;
#endif
    float2 uv          = pixelCenter / (float2)launchDim.xy;
    float2 ndc         = uv * 2.0 - 1.0;

    float4x4 invView = LoadMatrix(128); // Offset 128 is invView (64*2)
    float4x4 invProjection = LoadMatrix(192); // Offset 192 is invProjection (64*3)

    // Unproject an NDC point to view space.
    float4 pView = mul(float4(ndc.x, ndc.y, 1.0, 1.0), invProjection);
    pView.xyz /= pView.w;

    float3 originView = 0.0.xxx;
    float3 dirView = normalize(pView.xyz);
    if (cb_orthographicCamera != 0)
    {
        // A scripted orthographic near plane can lie behind the camera. Ray distances cannot be negative.
        float originZ = min(0.0, cb_camPos.w);
        originView = float3(pView.x, pView.y, originZ);
        dirView = float3(0.0, 0.0, 1.0);
    }

    // The ray cone of one pixel.
    float coneWidth;
    float coneSpread;
    RT_PixelCone(float(launchDim.y), coneWidth, coneSpread);

#ifdef PATH_TRACING
#ifndef LIVE_PATH_TRACING
    float4 history = 0.0.xxxx;
    if (cb_pathSample != 0u)
        history = ptHistory[launchIndex.xy];
#endif

    float inverseFocus = 0.0;
    if (cb_lens.x > 0.0 && cb_orthographicCamera == 0)
    {
        if (cb_lens.y > 0.0)
            inverseFocus = rcp(cb_lens.y);
#ifndef LIVE_PATH_TRACING
        // Only stationary accumulation can reuse the previous focus distance.
        else if (cb_pathSample != 0u)
            inverseFocus = history.a;
#endif
        else
            inverseFocus = PtCentreInverseDepth(invView[2].xyz, coneSpread);

        float2 u = PtCameraPair(1u);
        float angle = 2.0 * PI * u.y;
        originView.xy = cb_lens.x * sqrt(u.x) * float2(cos(angle), sin(angle));
        // Aim at the original ray's focal-plane intersection, scaled to unit Z (zero inverse = infinity).
        dirView = normalize(pView.xyz / pView.z - originView * inverseFocus);
    }
#endif

    // Transform ray to world space.
    float3 originWorld = mul(float4(originView, 1.0), invView).xyz;
    float3 dirWorld = normalize(mul(dirView, (float3x3)invView));

    // MODE-BASED CONFIGURATION
    // 0 = Raster
    // 1 = Hybrid
    // 2 = RayTracing
    uint mask = 0xFF;       // Trace all geometry
    // Clip both modes against view planes. Use near directly to avoid cancellation in ortho unprojection.
    bool forwardDepth = cb_orthographicCamera != 0 && invProjection[2][2] > 0;
    float tMin = (cb_camPos.w - originView.z) / dirView.z;
    float tMax = 3.402823466e+38f; // Infinite reverse-Z perspective
    if (cb_orthographicCamera != 0)
    {
        float4 farView = mul(float4(ndc, forwardDepth ? 1.0 : 0.0, 1.0), invProjection);
        tMax = max(tMin, farView.z / farView.w - originView.z);
    }

    if (cb_renderMode == 1)
    {
        mask = 0x80; // Transparent only
        // Full RT may have no raster depth. Zero leaves the camera far limit intact in either projection.
        float opaqueDepth = depthBuffer.Load(int3(launchIndex.xy, 0)).r;
        if (forwardDepth)
            opaqueDepth = 1 - opaqueDepth;

        if (opaqueDepth > 0.0)
        {
            float opaqueDist = cb_orthographicCamera != 0
                ? tMin + (1.0 - opaqueDepth) * (tMax - tMin)
                : tMin / opaqueDepth;

            // Raster depth can be the glass itself. Allow a small overshoot, never beyond the far plane.
            tMax = min(tMax, opaqueDist * 1.001 + 0.001);
        }
    }

    RayDesc ray;
    ray.Origin    = originWorld;
    ray.Direction = dirWorld;
    ray.TMin      = tMin;
    ray.TMax      = tMax;

    // Payload init
    HitPayload payload = (HitPayload)0;
    payload.radiance = 0.0.xxx;
    payload.t        = -1.0;
    payload.hitKind  = 0;
    payload.rayType  = 0;
    payload.depth    = 0;
    payload.isRefractive = 0;
    payload.alpha    = 1.0;
    payload.opaqueTMax = tMax;
    payload.coneWidth = coneWidth;
    payload.coneSpread = coneSpread;
    payload.skipBlended = 0;

    TraceRay(
        tlas,
        RAY_FLAG_NONE,
        mask,
        0,  // hit group index base (ray type 0)
        0,  // geometry contribution multiplier
        0,  // miss shader index
        ray,
        payload
    );

#ifdef PATH_TRACING
    float3 mean = all(isfinite(payload.radiance)) ? payload.radiance : 0.0.xxx;
#ifdef LIVE_PATH_TRACING
    ptHistory[launchIndex.xy] = float4(mean, inverseFocus);
    if (payload.t < 0.0)
    {
        PtStoreReservoir(launchIndex.xy, 0u.xxxx);
        ptNormalRough[launchIndex.xy] = 0.0.xxxx;
        ptAlbedoReactive[launchIndex.xy] = float4(0.0, 0.0, 0.0, 1.0);
        ptMotionDepth[launchIndex.xy] = 0.0.xxxx;
    }
#else
    if (cb_pathSample != 0u)
    {
        float3 previous = history.rgb;
        mean = previous + (mean - previous) / (float(cb_pathSample) + 1.0);
    }

    ptHistory[launchIndex.xy] = float4(mean, inverseFocus);
    output[launchIndex.xy] = float4(cb_linearColor != 0 ? mean : LinearToSrgb(mean), 1.0);
#endif
#else
    if (payload.t != -1.0)
    {
        output[launchIndex.xy] = float4(payload.radiance, payload.alpha);
    }
    else if (cb_renderMode == 2) // With full RT, show skybox when no hit
    {
        float3 direction = normalize(dirWorld);
        output[launchIndex.xy] = float4(skybox.SampleLevel(material_sampler, direction, 0).rgb, 1.0);
    }

#endif

    // Full RT: store the primary hit's device depth for RTDepthResolvePass, which stamps it into
    // the depth buffer so depth-testing overlays (grid, lines, selection outline) keep working.
    if (cb_renderMode >= 2)
    {
        float deviceZ = forwardDepth ? 1.0 : 0.0;
        if (payload.t >= 0.0)
        {
            float3 hitWorld = originWorld + dirWorld * payload.t;
            float4 clip = mul(float4(hitWorld, 1.0), GetViewProjection());
#ifdef LIVE_PATH_TRACING
            ptMotionDepth[launchIndex.xy] = PtMotionDepth(launchIndex.xy, payload.previousXYW, PtProjection(clip).z);
#endif
            deviceZ = clip.w > 0.0 ? saturate(clip.z / clip.w) : deviceZ;
        }
        rtDepth[launchIndex.xy] = deviceZ;

#if RT_MOTION
        // The primary ray goes through this jittered pixel center. Sky uses the consumers' own reprojection.
        float2 motion = 0.0.xx;
        if (payload.t >= 0.0 && payload.previousXYW.z != 0.0)
            motion = RT_PreviousNdc(payload.previousXYW) - ndc + cb_jitterDelta;

#if RT_MOTION == 1
        rtVelocity[launchIndex.xy] = motion;
#else
        rtVelocity[launchIndex.xy] = float4(motion, 0.0, 0.0);
#endif
#endif
    }
#endif
}

float RT_HitLod(Vertex v0, Vertex v1, Vertex v2, float coneWidth)
{
    float3x4 objToWorld = ObjectToWorld3x4();
    return RT_RayConeLodBase(mul(objToWorld, float4(v0.position, 1.0)),
                             mul(objToWorld, float4(v1.position, 1.0)),
                             mul(objToWorld, float4(v2.position, 1.0)),
                             v0.uv, v1.uv, v2.uv, WorldRayDirection(), coneWidth);
}

[shader("anyhit")]
void anyhit(inout HitPayload payload, in BuiltInTriangleIntersectionAttributes attr)
{
    // Probe passes' rays skip alpha-blend and Transmission surfaces (HitPayload::skipBlended, as MaterialX hits do).
    uint renderType = meshInfos[InstanceID()].renderType;
    if (payload.skipBlended != 0 && (renderType == 3 || renderType == 4))
    {
        IgnoreHit();
        return;
    }
    uint instanceId = InstanceID();
    uint constantsId = meshInfos[instanceId].constantsIndex;

    // Shadow rays pass Transmission surfaces, keeping each surface's tint (the raster tint maps' value).
    if (payload.rayType == 1 && renderType == 4)
    {
        payload.radiance *= LoadMaterial(constantsId).shadowTransmittance.rgb;
        IgnoreHit();
        return;
    }

    uint primitiveId = PrimitiveIndex();

    uint3 indices = GetIndices(instanceId, primitiveId);
    Vertex v0 = GetVertex(instanceId, indices.x);
    Vertex v1 = GetVertex(instanceId, indices.y);
    Vertex v2 = GetVertex(instanceId, indices.z);

    float3 barycentricCoords = float3(1.0f - attr.barycentrics.x - attr.barycentrics.y, attr.barycentrics.x, attr.barycentrics.y);
    float2 uv = v0.uv * barycentricCoords.x + v1.uv * barycentricCoords.y + v2.uv * barycentricCoords.z;
    float4 color = v0.color * barycentricCoords.x + v1.color * barycentricCoords.y + v2.color * barycentricCoords.z;

    uint textureMask = constants[constantsId].textureMask;
    MaterialGpuData mat = LoadMaterial(constantsId);
    float4 baseColor = color * mat.baseColorFactor;
    if (HasTexture(textureMask, TEX_BASE_COLOR_BIT))
    {
        if (renderType == 3 && payload.rayType != 1)
            baseColor *= GetBaseColor(constantsId, uv, RT_HitLod(v0, v1, v2, RT_ConeWidthAtHit(payload)));
        else
            baseColor *= GetBaseColor(constantsId, uv);
    }

    // Empty blended texels must not consume a continuation or write primary depth.
    if ((renderType == 2 && baseColor.a < constants[constantsId].alphaCut) ||
        (renderType == 3 && baseColor.a <= 0.0))
    {
        IgnoreHit();
    }
    else if (payload.rayType == 1 && baseColor.a < 1.0)
    {
        payload.radiance *= (1.0 - baseColor.a);
        IgnoreHit();
    }
}

[shader("closesthit")]
void closesthit(inout HitPayload payload, in BuiltInTriangleIntersectionAttributes attr)
{
#ifdef PATH_TRACING
    if (payload.rayType == 2u)
    {
        payload.t = RayTCurrent();
        return;
    }
#endif

    uint instanceId = InstanceID();
    uint constantsId = meshInfos[instanceId].constantsIndex;
    uint primitiveId = PrimitiveIndex();
    uint3 indices = GetIndices(instanceId, primitiveId);

    // Interpolate vertex attributes
    Vertex v0 = GetVertex(instanceId, indices.x);
    Vertex v1 = GetVertex(instanceId, indices.y);
    Vertex v2 = GetVertex(instanceId, indices.z);

    float3 barycentricCoords = float3(1.0f - attr.barycentrics.x - attr.barycentrics.y, attr.barycentrics.x, attr.barycentrics.y);

    float2 uv = v0.uv * barycentricCoords.x + v1.uv * barycentricCoords.y + v2.uv * barycentricCoords.z;
    float3 normalObj = v0.normal * barycentricCoords.x + v1.normal * barycentricCoords.y + v2.normal * barycentricCoords.z;
    float4 tangentObj = v0.tangent * barycentricCoords.x + v1.tangent * barycentricCoords.y + v2.tangent * barycentricCoords.z;
    float4 color = v0.color * barycentricCoords.x + v1.color * barycentricCoords.y + v2.color * barycentricCoords.z;

    // World Space conversion
    float3x4 objToWorld = ObjectToWorld3x4();
    float3x3 worldRotation3x3 = remove_scale3x3((float3x3)objToWorld);
    float3 normalWorld = normalize(mul(normalObj, worldRotation3x3));
    float3 positionWorld = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();

    float3 terminatorOffset = ShadowTerminatorOffset(v0.position,
                                                     v1.position,
                                                     v2.position,
                                                     v0.normal,
                                                     v1.normal,
                                                     v2.normal,
                                                     barycentricCoords);
    float3 shadowOrigin = positionWorld + mul(objToWorld, float4(terminatorOffset, 0.0));

    // Texture LOD from the ray cone at this hit, instead of mip 0.
    const float coneWidth = RT_ConeWidthAtHit(payload);
    const float lod = RT_HitLod(v0, v1, v2, coneWidth);

    // Tangent Space
    float3 tangentWorld = normalize(mul(tangentObj.xyz, worldRotation3x3));

    // GBuffer Logic Adaptation
    uint textureMask = constants[constantsId].textureMask;
    MaterialGpuData mat = LoadMaterial(constantsId);
    uint renderType = meshInfos[instanceId].renderType;
    bool isAlphaCutMaterial = renderType == 2;
    bool isAlphaBlendMaterial = renderType == 3;
    bool isTransmissive = renderType == 4;
#ifdef GI_TRACED_VISIBILITY
    rt_traceProbeVisibility = payload.depth == 0 && !isAlphaBlendMaterial && !isTransmissive;
#endif

    // 1. Base Color
    float4 combinedColor = color * mat.baseColorFactor;
#ifdef PATH_TRACING
    const bool decodeFactors = true;
#else
    const bool decodeFactors = cb_linearColor != 0;
#endif
    if (decodeFactors) // vertex colour and factor are each sRGB-authored
        combinedColor.rgb = SrgbToLinear(color.rgb) * SrgbToLinear(mat.baseColorFactor.rgb);
    if (HasTexture(textureMask, TEX_BASE_COLOR_BIT))
    {
        float4 texel = GetBaseColor(constantsId, uv, lod);
#ifdef PATH_TRACING
        // SceneBuffers binds raw colour views in authored-space scenes.
        if (cb_linearColor == 0)
            texel.rgb = SrgbToLinear(texel.rgb);
#endif
        combinedColor *= texel;
    }
    combinedColor = saturate(combinedColor);

    // 2. Material Properties
    float4 metRoughAlphacutOcl = mat.pbrParams;
    float metallic = metRoughAlphacutOcl.x;
    float roughness = metRoughAlphacutOcl.y;
    if (HasTexture(textureMask, TEX_METAL_ROUGH_BIT))
    {
        float3 mrSample = GetMetallicRoughness(constantsId, uv, lod).xyz;
        metallic *= mrSample.z;
        roughness *= mrSample.y;
    }
    metallic = saturate(metallic);
    roughness = saturate(roughness);

    float occlusion = 1.0f;
    if (HasTexture(textureMask, TEX_OCCLUSION_BIT))
    {
        float occlusionSample = GetOcclusion(constantsId, uv, lod).r;
        occlusion = lerp(1.0f, occlusionSample, metRoughAlphacutOcl.w);
    }

    float3 emissive = decodeFactors ? SrgbToLinearHdr(mat.emissiveTransmission.xyz) : mat.emissiveTransmission.xyz;
    if (HasTexture(textureMask, TEX_EMISSIVE_BIT))
    {
        float4 texel = GetEmissive(constantsId, uv, lod);
#ifdef PATH_TRACING
        // SceneBuffers binds raw colour views in authored-space scenes.
        if (cb_linearColor == 0)
            texel.rgb = SrgbToLinear(texel.rgb);
#endif
        emissive *= texel.rgb;
    }
    emissive = max(emissive, 0.0);
    // Opaque emitters still receive surface lighting.
    bool rtOwnsMaterial = isAlphaCutMaterial || isAlphaBlendMaterial;
    bool selfLitMaterial = rtOwnsMaterial && IsSelfLitMaterial(emissive, mat);

    // 3. Normal Mapping
    float3 N = normalWorld;
    if (HasTexture(textureMask, TEX_NORMAL_BIT))
    {
        float3 tangentNormalSample = GetNormal(constantsId, uv, lod).xyz;
        tangentWorld = normalize(tangentWorld - dot(tangentWorld, normalWorld) * normalWorld);
        float3 bitangentWorld = cross(normalWorld, tangentWorld) * tangentObj.w;
        float3x3 TBN = float3x3(tangentWorld, bitangentWorld, normalWorld);
        N = normalize(mul(tangentNormalSample * 2.0 - 1.0, TBN));
    }

    // 4. Lighting (IBL)
    float3 V = normalize(-WorldRayDirection());
    float3 F0 = float3(0.04, 0.04, 0.04);
    F0 = lerp(F0, combinedColor.rgb, metallic);
#ifdef GI_PROBES
    // GI and reflection rays light their hits as Lumen's surface cache does: diffuse only, the specular colour folded
    // into the albedo as Unreal's EnvBRDFApproxFullyRough (diffuse + 0.45 x specular colour). A sharp highlight on a
    // mirror would otherwise reach the probes as fireflies.
    if (!selfLitMaterial)
    {
        combinedColor.rgb = combinedColor.rgb * (1.0 - metallic) + F0 * 0.45;
        metallic = 0.0;
        roughness = 1.0;
        F0 = 0.0.xxx;
    }
#endif

#ifdef PATH_TRACING
    PtSurface surface = (PtSurface)0;
    surface.P = positionWorld;
    surface.origin = shadowOrigin;
    surface.N = N;
    surface.V = V;
    surface.albedo = combinedColor.rgb;
    surface.F0 = F0;
    surface.metallic = metallic;
    surface.roughness = roughness;
    surface.transmission = isTransmissive ? saturate(mat.emissiveTransmission.w) : 0.0;
    surface.ior = max(mat.transmissionVolume.z, 1.0);
    surface.tint = combinedColor.rgb;
    surface.thickness = mat.transmissionVolume.x;
    float absorptionDistance = mat.transmissionVolume.y;
    if (absorptionDistance > 0.0 && absorptionDistance < 10000.0)
        surface.absorption = -log(clamp(mat.attenuationColor.rgb, 1e-8, 1.0)) / absorptionDistance;

    surface.exiting = isTransmissive && dot(V, normalWorld) < 0.0;
    surface.emission = selfLitMaterial && !isAlphaBlendMaterial ? combinedColor.rgb : emissive;
    surface.coverage = isAlphaBlendMaterial ? combinedColor.a : 1.0;
    surface.unlit = selfLitMaterial;

    RT_PrimaryMotion(payload, instanceId, indices, barycentricCoords);
    float3 lighting = PtShade(surface, payload, renderType);
#else
    // Energy Compensation
    float NdV = clamp(dot(N, V), 0.001, 1.0);
    float2 envBRDF = LutIBL.SampleLevel(material_sampler, float2(NdV, roughness), 0).xy;
    float E = envBRDF.x + envBRDF.y;
    float3 energyCompensation = 1.0 + F0 * (1.0 / max(E, 0.001) - 1.0);

    float3 lighting = 0.0.xxx;

    // Blended emitters carry their own radiance. The continuation below applies coverage once.
    if (selfLitMaterial)
    {
        lighting = isAlphaBlendMaterial ? emissive : combinedColor.rgb;
    }
    else
    {
        float diffuseIBL = 1.0;
#if defined(GI_PROBES) || defined(GI_SHADING)
        float4 indirect = ProbeLighting(positionWorld, N);
        float indirectScale = 1.0;
#ifdef GI_SHADING
        indirectScale = gi_intensity;
#endif
        if (indirect.a > 0.0 && indirectScale > 0.0)
        {
            float3 diffuseWeight = max(0.0, 1.0 - (F0 * envBRDF.x + envBRDF.y) * energyCompensation) * (1.0 - metallic);
            lighting += indirect.rgb * combinedColor.rgb * diffuseWeight * (indirectScale * indirect.a / PI);
            diffuseIBL = 1.0 - indirect.a;
        }
#endif
#ifdef GI_PROBES
        const bool traceReflection = false;
#else
        // Camera-pass hits on smooth surfaces see the scene in their mirror direction, not only the environment: in Full RT
        // every one, in Hybrid the traced ones (glass and alpha-blend surfaces, and what is seen through them).
        const bool traceReflection = cb_renderMode != 0 && payload.depth <= RT_REFLECTION_MAX_DEPTH &&
                                     roughness < RT_REFLECTION_MAX_ROUGHNESS;
#endif
        if (cb_IBL != 0)
        {
            const float specularIBL = traceReflection ? 0.0 : 1.0;
            lighting += ComputeIBL(N, V, combinedColor.rgb, metallic, roughness, F0, envBRDF, diffuseIBL, specularIBL) *
                        cb_iblIntensity;
        }

        if (traceReflection)
        {
            lighting += TraceSpecularReflection(payload,
                                                shadowOrigin,
                                                N,
                                                V,
                                                F0,
                                                envBRDF,
                                                energyCompensation,
                                                roughness,
                                                coneWidth);
        }

        lighting *= occlusion;

        // Direct Lighting
        // Assuming single sun for now, or loop for multiple
        DirectionalLight sun = LoadDirectionalLight(0);
        float3 sunDir = normalize(RotateVectorByQuat(float3(0, 0, -1), sun.rotation));
        float3 L = normalize(-sunDir); // Negate: direction is ray dir, L is to-light
        float3 sunShadow = TraceSunShadow(shadowOrigin, L, N);
        for (uint i = 0; i < cb_numDirectionalLights; i++)
        {
            // Only shadowing the first one for now as per previous logic (or optimize shadow tracing)
            float3 s = (i == 0) ? sunShadow : float3(1.0, 1.0, 1.0);
            lighting += RT_DirectLight(LoadDirectionalLight(i), positionWorld, N, V, combinedColor.rgb, metallic, roughness, F0, occlusion, s, energyCompensation);
        }

        // Point Lights
        for (uint p = 0; p < cb_numPointLights; p++)
        {
            if (LoadPointLight(p).color.w > 0.0) // intensity is .w
            {
                float dist = distance(positionWorld, LoadPointLight(p).position.xyz); // position is .xyz
                if (dist < LoadPointLight(p).position.w) // radius is .w
                    lighting += RT_ComputePointLight(p, positionWorld, shadowOrigin, N, V, combinedColor.rgb, metallic,
                                                     roughness, F0, occlusion, energyCompensation);
            }
        }

        // Spot Lights
        for (uint j = 0; j < cb_numSpotLights; j++)
        {
            if (LoadSpotLight(j).color.w > 0.0) // intensity is .w
                lighting += RT_ComputeSpotLight(j, positionWorld, shadowOrigin, N, V, combinedColor.rgb, metallic,
                                                roughness, F0, occlusion, energyCompensation);
        }

        // Area Lights
        for (uint k = 0; k < cb_numAreaLights; k++)
        {
            if (LoadAreaLight(k).color.w > 0.0)
                lighting += RT_ComputeAreaLight(k, positionWorld, shadowOrigin, N, V, combinedColor.rgb, metallic,
                                                roughness, F0, occlusion, energyCompensation);
        }

        if (!isTransmissive)
            lighting += emissive;
    }

    // Transmission & Volume
    float transmissionFactor = mat.emissiveTransmission.w;
    float thicknessFactor = mat.transmissionVolume.x;
    float attenuationDistance = mat.transmissionVolume.y;
    float ior = mat.transmissionVolume.z;
    float3 attenuationColor = mat.attenuationColor.xyz;

    // Check material type from RenderType enum (1: Opaque, 2: AlphaCut, 3: AlphaBlend, 4: Transmission)
    bool shouldTraceSecondary = isTransmissive || (isAlphaBlendMaterial && combinedColor.a < 1.0f);
    if (shouldTraceSecondary && payload.depth < 2) // 2 Bounces
    {
        RayDesc ray;
        ray.Origin = positionWorld;
        ray.TMin   = 0.01;
        ray.TMax   = 10000.0;

        float3 nextDir = WorldRayDirection();

        if (isTransmissive)
        {
            float r = 1.0 / ior;
            if (dot(WorldRayDirection(), N) > 0.0)
            {
                r = ior / 1.0;
                N = -N;
            }

            float3 refracted = refract(WorldRayDirection(), N, r);
            if (length(refracted) > 0.0)
                nextDir = normalize(refracted);
            else
                nextDir = reflect(WorldRayDirection(), N);
        }

        ray.Direction = isTransmissive ? nextDir : WorldRayDirection(); // refract or pass through

        bool clampToHybridOpaqueDepth = isAlphaBlendMaterial && cb_renderMode == 1;
        if (clampToHybridOpaqueDepth)
            ray.TMax = max(0.0, payload.opaqueTMax - RayTCurrent() - 0.001);

        HitPayload transPayload = (HitPayload)0;
        transPayload.radiance = 0.0.xxx;
        transPayload.t        = -1.0;
        transPayload.hitKind  = 0;
        transPayload.rayType  = 0;
        transPayload.depth    = payload.depth + 1;
        transPayload.isRefractive = isTransmissive ? 1 : 0;
        transPayload.opaqueTMax = clampToHybridOpaqueDepth ? ray.TMax : 10000.0;
        transPayload.coneWidth = coneWidth; // the cone goes on through the surface (refraction's curvature ignored)
        transPayload.coneSpread = payload.coneSpread;
        transPayload.skipBlended = payload.skipBlended;

        // In Full RT mode, alpha blended objects need to see opaque geometry behind them
        uint mask = (isTransmissive || cb_renderMode == 2) ? 0xFF : 0x80;

        if (ray.TMax > ray.TMin)
        {
            TraceRay(
                tlas,
                RAY_FLAG_NONE,
                mask,
                0, 0, 0,
                ray,
                transPayload
            );
        }
        else if (clampToHybridOpaqueDepth)
        {
            uint3 launchIndex = DispatchRaysIndex();
            transPayload.radiance = output[launchIndex.xy].rgb;
        }

        float3 transColor = transPayload.radiance;

        // Base-color tint + Beer's-law absorption apply once per medium traversal, at the ENTRY
        // (front-face) hit, where transPayload.t is the interior chord length; exit hits pass the
        // escaped radiance through untouched (their t measures distance outside the medium).
        bool exitingSurface = isTransmissive && dot(WorldRayDirection(), normalWorld) > 0.0;
        if (isTransmissive && !exitingSurface)
        {
             transColor *= combinedColor.rgb;
             float dist = transPayload.t;

             if (thicknessFactor > 0.0)
                 dist = thicknessFactor;

             if (dist > 0.0 && attenuationDistance < 10000.0)
             {
                 float3 density = -log(attenuationColor) / attenuationDistance;
                 float3 transmission = exp(-density * dist);
                 transColor *= transmission;
             }
        }

        if (isTransmissive)
        {
            // Front faces: Fresnel-weighted mix keeps the surface reflection. Interior exit hits:
            // pure transmission â€” NdV clamps to 0.001 there, driving Fresnel to ~1 and returning
            // the backface's near-black surface lighting; TIR is handled by the refract branch above.
            float3 glass = exitingSurface ? transColor : lerp(transColor, lighting, Fresnel(F0, NdV));
            lighting = lerp(lighting, glass, transmissionFactor);
        }
        else
             lighting = lerp(transColor, lighting, combinedColor.a);
    }
    else if (isAlphaBlendMaterial)
    {
        // No continuation at the recursion limit: retain only the covered radiance.
        lighting *= combinedColor.a;
    }
    else if (isTransmissive)
    {
        // Bounce budget exhausted inside the glass (TIR chains, a thick-walled bottle's four faces): what lies along
        // the current direction instead of this interior face's near-black surface lighting, the probes' light where
        // they cover it (an enclosed room hides the sky), else the environment. Untinted: the entry hit applies the
        // medium tint. Do NOT raise the bounce cap instead: depth-2 hits already put their shadow rays at
        // maxRecursionDepth (4).
        lighting = skybox.SampleLevel(material_sampler, WorldRayDirection(), 0).rgb * cb_iblIntensity;
#ifdef GI_SHADING
        float4 behind = ProbeLighting(positionWorld, WorldRayDirection());
        if (behind.a > 0.0 && gi_intensity > 0.0)
            lighting = lerp(lighting, behind.rgb * (gi_intensity / PI), behind.a);
#endif
    }

    // Glass emits on top of what it transmits, once at its entry face, as LightingPS adds emissive after its
    // transmission lerp. Mixed into the surface term above, a transmission factor of 1 cut the glow to the Fresnel weight.
    if (isTransmissive && dot(WorldRayDirection(), normalWorld) <= 0.0)
        lighting += emissive;
#endif

#ifndef PATH_TRACING
    RT_PrimaryMotion(payload, instanceId, indices, barycentricCoords);
#endif
    payload.radiance = lighting;
    payload.t        = RayTCurrent();
    payload.hitKind  = HitKind();
    payload.alpha    = 1.0; // All hits are opaque, transparency is handled from ray continuation
}

[shader("miss")]
void miss(inout HitPayload payload)
{
    // Shadow ray check
    if (payload.rayType == 1)
    {
        payload.t = -1.0; // Use t to signal miss
        return;
    }

    if (payload.depth > 0 && payload.isRefractive == 0)
    {
        if (cb_renderMode == 1)
        {
            uint3 launchIndex = DispatchRaysIndex();
            payload.radiance = output[launchIndex.xy].rgb;
            payload.t = -1.0;
            return;
        }
    }

    float3 direction = WorldRayDirection();
    payload.radiance = skybox.SampleLevel(material_sampler, direction, 0).rgb * cb_iblIntensity;
#ifdef PATH_TRACING
    if (payload.depth == 0u || payload.rayType == 3u)
        payload.radiance = skybox.SampleLevel(material_sampler, direction, 0).rgb;
    else if (cb_IBL == 0u)
        payload.radiance = 0.0.xxx;
#endif
    payload.t = -1.0;
    payload.alpha = 0.0;
}
