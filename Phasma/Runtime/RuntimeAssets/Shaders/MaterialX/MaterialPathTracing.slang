// Zero-spill, single-call-site OpenPBR BSDF path tracing for MaterialX RT hits (MaterialHitMain.slang).
// Every heavy helper (PtOpenPBREvalDirect, PtOpenPBRFresnel, TraceShadowRay) has a single call site, and
// PtOpenPBR + PeSurfaceInputs die completely before any TraceRay executes so RT stack spills stay minimal.

struct PtOpenPBR
{
    float3 P;
    float3 origin;
    float3 Ng;
    float3 V;

    float3 N;
    float3 T;
    float NoV;
    float3 Nc;
    float3 Tc;
    float NcoV;

    float baseWeight;
    float3 baseColor;
    float baseDiffuseRoughness;
    float metallic;

    float specWeight;
    float3 specColor;
    float specRoughness;
    float specIor;
    float modulatedEta;
    float2 specAlpha;
    float specAniso;

    float transmissionWeight;
    float3 transTint;
    float3 absorption;
    float dispersionScale;
    float dispersionAbbe;

    float sssWeight;
    float3 sssColor;
    float3 sssWrap;
    float sssAnisotropy;

    float fuzzWeight;
    float3 fuzzColor;
    float fuzzRoughness;
    float fuzzDirAlbedo;

    float coatWeight;
    float3 coatColor;
    float coatRoughness;
    float coatIor;
    float2 coatAlpha;
    float coatAniso;

    float thinFilmWeight;
    float thinFilmThicknessNm;
    float thinFilmIor;

    float3 coatLayerThrough;
    float3 substrateThrough;
    float3 specThrough;
    float coatDirAlbedo;

    float3 emission;
    float coverage;
    bool thin;
    bool exiting;
    bool hasExtraLobes;
};

struct PtShadowPlan
{
    float3 origin;
    float3 dir;
    float dist;
    float3 radiance;
    bool valid;
};

struct PtBounce
{
    float3 origin;
    float3 dir;
    float3 weight;
    float3 absorption;
    bool valid;
    bool coverageOnly;
};

float3 PtOrthoTangent(float3 N, float3 hintT)
{
    float3 t = hintT - N * dot(hintT, N);
    if (dot(t, t) <= 1e-8)
    {
        float3 axis = abs(N.y) < 0.99 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0);
        t = cross(axis, N);
    }

    return normalize(t);
}

float PtFastDirAlbedo(float cosTheta, float alpha, float f0)
{
    float x = 1.0 - saturate(cosTheta);
    float x2 = x * x;
    float fresnel = f0 + (1.0 - f0) * (x2 * x2 * x);
    return saturate(lerp(fresnel, f0 + (1.0 - f0) * 0.25, alpha * 0.65));
}

float PtAnisoLambda(float3 v, float2 alpha)
{
    float vz = max(abs(v.z), 1e-4);
    float2 a = alpha * v.xy;
    return 0.5 * (sqrt(1.0 + (a.x * a.x + a.y * a.y) / (vz * vz)) - 1.0);
}

float PtAnisoG2(float3 v, float3 l, float2 alpha)
{
    return 1.0 / (1.0 + PtAnisoLambda(v, alpha) + PtAnisoLambda(l, alpha));
}

float PtAnisoG2OverG1(float3 v, float3 l, float2 alpha)
{
    float lv = PtAnisoLambda(v, alpha);
    float ll = PtAnisoLambda(l, alpha);
    return (1.0 + lv) / (1.0 + lv + ll);
}

// Single-pass spectral thin-film Fresnel (Airy first-order interference, Belcour-Barla approximation).
float3 PtFastThinFilmFresnel(float cosTheta, float3 baseF, float3 eta3, float thicknessNm, float tfIor)
{
    float eta2 = max(tfIor, 1.001);
    float sin2T = (1.0 - cosTheta * cosTheta) / (eta2 * eta2);
    float cosThetaT = sqrt(max(1.0 - sin2T, 0.0));

    float R12 = mx_fresnel_dielectric(cosTheta, eta2);
    float T121 = 1.0 - R12;
    float3 R23 = baseF;
    float3 r123 = sqrt(max(R12 * R23, 0.0));

    float phi21 = cosTheta < cos(atan(eta2)) ? 0.0 : PI;
    float3 phi23 = float3(eta3.x < eta2 ? PI : 0.0,
                          eta3.y < eta2 ? PI : 0.0,
                          eta3.z < eta2 ? PI : 0.0);
    float3 phaseShift = phi21 + phi23;

    float opdNm = 2.0 * eta2 * cosThetaT * thicknessNm;
    const float3 invLambda = float3(1.0 / 650.0, 1.0 / 535.0, 1.0 / 455.0);
    float3 phase = (2.0 * PI * opdNm) * invLambda + phaseShift;
    float3 decoherence = exp(-0.2 * (opdNm * invLambda) * (opdNm * invLambda));

    float3 Rs = (T121 * T121 * R23) / max(1.0.xxx - R12 * R23, 1e-4);
    float3 C1 = (Rs - T121) * r123;
    return saturate(R12.xxx + Rs + 2.0 * C1 * cos(phase) * decoherence);
}

// Evaluates blended metallic + dielectric Fresnel with a single thin-film call site.
float3 PtOpenPBRSpecFresnel(PtOpenPBR m, float cosTheta, float eta, float metalMix, bool allowThinFilm)
{
    float c = clamp(cosTheta, 0.001, 1.0);
    float3 dielecF = mx_fresnel_dielectric(c, eta).xxx;
    float3 f = dielecF;
    float3 eta3 = eta.xxx;

    if (metalMix > 1e-4)
    {
        float3 f0 = saturate(m.baseColor * m.baseWeight);
        FresnelData fd = mx_init_fresnel_schlick(f0, m.specColor, 1.0.xxx, 5.0, 0.0, 1.5);
        float3 metalF = mx_fresnel_hoffman_schlick(c, fd);
        f = lerp(dielecF, metalF, metalMix);
        eta3 = lerp(eta3, mx_f0_to_ior(f0), metalMix);
    }

    if (allowThinFilm && m.thinFilmWeight > 1e-4 && m.thinFilmThicknessNm > 1e-4)
    {
        float3 fTf = PtFastThinFilmFresnel(c, f, eta3, m.thinFilmThicknessNm, m.thinFilmIor);
        f = lerp(f, fTf, m.thinFilmWeight);
    }

    float3 tint = lerp(m.specColor, m.specWeight.xxx, metalMix);
    return saturate(f * tint);
}

float3 PtOpenPBREvalGGX(float3 N, float3 T, float3 V, float3 L, float NoV, float2 alpha, bool aniso, float3 F)
{
    float NoL = dot(N, L);
    if (NoL <= 1e-4)
        return 0.0.xxx;

    float3 H = normalize(V + L);
    float NoH = max(dot(H, N), 1e-4);
    float D;
    float G2;
    if (aniso)
    {
        float3 B = cross(N, T);
        float3 Vl = float3(dot(V, T), dot(V, B), NoV);
        float3 Ll = float3(dot(L, T), dot(L, B), NoL);
        float3 Hl = float3(dot(H, T), dot(H, B), NoH);
        D = mx_ggx_NDF(Hl, alpha);
        G2 = PtAnisoG2(Vl, Ll, alpha);
    }
    else
    {
        float a = alpha.x;
        float a2 = a * a;
        float d = NoH * NoH * (a2 - 1.0) + 1.0;
        D = a2 / max(PI * d * d, 1e-7);
        G2 = mx_ggx_smith_G2(NoL, NoV, a);
    }

    return D * F * G2 / (4.0 * NoV);
}

PtOpenPBR PtOpenPBRInit(PeSurfaceInputs inputs, PeSurfacePoint sp, uint renderType, float3 shadowOffset, float curvature)
{
    PtOpenPBR m = (PtOpenPBR)0;
    m.P = sp.P;
    m.V = normalize(-WorldRayDirection());
    bool backFacing = dot(m.V, sp.N) < 0.0;
    m.Ng = backFacing ? -sp.N : sp.N;
    m.origin = sp.P + (backFacing ? -shadowOffset : shadowOffset);
    m.thin = inputs.geometry_thin_walled;
    m.exiting = !m.thin && renderType == 4u && backFacing;

    float3 rawN = dot(inputs.geometry_normal, inputs.geometry_normal) > 1e-8
                      ? normalize(inputs.geometry_normal)
                      : sp.N;
    m.N = dot(rawN, m.V) < 0.0 ? -rawN : rawN;
    m.NoV = clamp(dot(m.N, m.V), 0.001, 1.0);

    m.baseWeight = saturate(inputs.base_weight);
    m.baseColor = max(inputs.base_color, 0.0);
    m.baseDiffuseRoughness = saturate(inputs.base_diffuse_roughness);
    m.metallic = saturate(inputs.base_metalness);

    m.specWeight = saturate(inputs.specular_weight);
    m.specColor = max(inputs.specular_color, 0.0);
    m.specIor = max(inputs.specular_ior, 1.0);
    m.specAniso = clamp(inputs.specular_roughness_anisotropy, 0.0, 0.999);
    if (m.specAniso > 1e-4)
        m.T = PtOrthoTangent(m.N, inputs.geometry_tangent);

    m.coatWeight = saturate(inputs.coat_weight);
    m.coatColor = saturate(inputs.coat_color);
    m.coatRoughness = clamp(inputs.coat_roughness, 0.001, 1.0);
    m.coatIor = max(inputs.coat_ior, 1.0);
    m.coatAniso = clamp(inputs.coat_roughness_anisotropy, 0.0, 0.999);

    float rawRough = clamp(inputs.specular_roughness, 0.0, 1.0);
    float coatF0 = 0.0;
    float3 coatAtten = 1.0.xxx;
    float3 coatDark = 1.0.xxx;
    m.Nc = m.N;
    m.NcoV = m.NoV;
    m.specRoughness = rawRough;
    float etaS = m.specIor;

    if (m.coatWeight > 1e-4)
    {
        float3 rawNc = dot(inputs.geometry_coat_normal, inputs.geometry_coat_normal) > 1e-8
                           ? normalize(inputs.geometry_coat_normal)
                           : m.N;
        m.Nc = dot(rawNc, m.V) < 0.0 ? -rawNc : rawNc;
        m.NcoV = clamp(dot(m.Nc, m.V), 0.001, 1.0);
        if (m.coatAniso > 1e-4)
        {
            m.Tc = PtOrthoTangent(m.Nc, inputs.geometry_coat_tangent);
            NG_open_pbr_anisotropy(m.coatRoughness, m.coatAniso, m.coatAlpha);
            m.coatAlpha = clamp(m.coatAlpha, 0.001, 1.0);
        }
        else
        {
            float ca = max(m.coatRoughness * m.coatRoughness, 0.001);
            m.coatAlpha = float2(ca, ca);
        }

        float coatF0Sqrt = (m.coatIor - 1.0) / (m.coatIor + 1.0);
        coatF0 = coatF0Sqrt * coatF0Sqrt;
        m.coatDirAlbedo = PtFastDirAlbedo(m.NcoV, 0.5 * (m.coatAlpha.x + m.coatAlpha.y), coatF0);
        coatAtten = lerp(1.0.xxx, m.coatColor, m.coatWeight);

        float kCoat = 1.0 - (1.0 - coatF0) / (m.coatIor * m.coatIor);
        float3 eDielec = lerp(m.baseColor, max(inputs.subsurface_color, 0.0), saturate(inputs.subsurface_weight));
        float3 eBase = lerp(eDielec, m.baseColor * m.specWeight, m.metallic);
        float3 baseDark = (1.0 - kCoat) / max(1.0.xxx - eBase * kCoat, 1e-4);
        coatDark = lerp(1.0.xxx, baseDark, m.coatWeight * saturate(inputs.coat_darkening));

        float r2 = rawRough * rawRough;
        float c2 = m.coatRoughness * m.coatRoughness;
        float roughened = pow(min(1.0, r2 * r2 + 2.0 * c2 * c2), 0.25);
        m.specRoughness = lerp(rawRough, roughened, m.coatWeight);

        float specToCoat = m.specIor / m.coatIor;
        float coatRatio = specToCoat > 1.0 ? specToCoat : (m.coatIor / m.specIor);
        etaS = lerp(m.specIor, coatRatio, m.coatWeight);
    }

    if (m.specAniso > 1e-4)
    {
        NG_open_pbr_anisotropy(m.specRoughness, m.specAniso, m.specAlpha);
        m.specAlpha = clamp(m.specAlpha, 0.001, 1.0);
    }
    else
    {
        float sa = max(m.specRoughness * m.specRoughness, 0.001);
        m.specAlpha = float2(sa, sa);
    }

    float etaSqrt = (etaS - 1.0) / (etaS + 1.0);
    float scaledF0 = clamp(m.specWeight * etaSqrt * etaSqrt, 0.0, 0.99999);
    float modEps = (etaS >= 1.0 ? 1.0 : -1.0) * sqrt(scaledF0);
    m.modulatedEta = (1.0 + modEps) / max(1.0 - modEps, 1e-5);

    m.thinFilmWeight = saturate(inputs.thin_film_weight);
    m.thinFilmThicknessNm = max(inputs.thin_film_thickness, 0.0) * 1000.0;
    m.thinFilmIor = max(inputs.thin_film_ior, 1.0);

    m.transmissionWeight = saturate(inputs.transmission_weight);
    m.transTint = saturate(inputs.transmission_color);
    if (inputs.transmission_depth > 0.0 && !m.thin)
    {
        float3 extinction = -log(max(m.transTint, 1e-8)) / inputs.transmission_depth;
        float3 scatter = max(inputs.transmission_scatter, 0.0) / inputs.transmission_depth;
        float3 absCoeff = extinction - scatter * 0.5;
        float minAbs = min(absCoeff.x, min(absCoeff.y, absCoeff.z));
        if (minAbs < 0.0)
            absCoeff -= minAbs;

        m.absorption = max(absCoeff, 0.0);
        m.transTint = 1.0.xxx;
    }

    m.dispersionScale = saturate(inputs.transmission_dispersion_scale);
    m.dispersionAbbe = max(inputs.transmission_dispersion_abbe_number, 0.0);

    m.sssWeight = saturate(inputs.subsurface_weight);
    m.sssColor = max(inputs.subsurface_color, 0.0);
    m.sssAnisotropy = clamp(inputs.subsurface_scatter_anisotropy, -0.99, 0.99);
    if (m.sssWeight > 1e-4 && !m.thin)
    {
        float3 mfp = max(inputs.subsurface_radius * inputs.subsurface_radius_scale, 0.0);
        m.sssWrap = clamp(0.45 * curvature * mfp, 0.0, 0.85);
    }

    m.fuzzWeight = saturate(inputs.fuzz_weight);
    m.fuzzColor = max(inputs.fuzz_color, 0.0);
    m.fuzzRoughness = clamp(inputs.fuzz_roughness, 0.01, 1.0);
    if (m.fuzzWeight > 1e-4)
        m.fuzzDirAlbedo = saturate(mx_zeltner_sheen_dir_albedo(m.NoV, m.fuzzRoughness));

    float fuzzThrough = 1.0 - m.fuzzWeight * m.fuzzDirAlbedo;
    m.coatLayerThrough = fuzzThrough.xxx;
    m.substrateThrough = fuzzThrough * (1.0 - m.coatWeight * m.coatDirAlbedo) * coatAtten * coatDark;

    float avgAlpha = 0.5 * (m.specAlpha.x + m.specAlpha.y);
    float dielecF0 = scaledF0;
    if (m.thinFilmWeight > 1e-4 && m.thinFilmThicknessNm > 1e-4)
        dielecF0 = max(dielecF0, 0.15 * m.thinFilmWeight);

    float specReflEst = (abs(m.modulatedEta - 1.0) <= 1e-4 && m.thinFilmWeight <= 1e-4)
                            ? 0.0
                            : PtFastDirAlbedo(m.NoV, avgAlpha, dielecF0);
    m.specThrough = saturate(1.0.xxx - specReflEst * m.specColor);

    float3 rawEmission = max(inputs.emission_color * inputs.emission_luminance, 0.0);
    if (m.coatWeight > 1e-4 && any(rawEmission > 0.0))
    {
        float coatEmitFactor = mx_fresnel_schlick(m.NcoV, 1.0 - coatF0, 0.0, 5.0);
        m.emission = lerp(rawEmission, rawEmission * m.coatColor * coatEmitFactor, m.coatWeight);
    }
    else
    {
        m.emission = rawEmission;
    }

    m.coverage = PeBlendedRenderType(renderType) ? saturate(inputs.geometry_opacity) : 1.0;
    m.hasExtraLobes = m.coatWeight > 1e-4 ||
                      m.fuzzWeight > 1e-4 ||
                      (m.thinFilmWeight > 1e-4 && m.thinFilmThicknessNm > 1e-4) ||
                      m.sssWeight > 1e-4 ||
                      m.specAniso > 1e-4;
    return m;
}

float3 PtOpenPBREvalDirect(PtOpenPBR m, float3 L, bool allowBackside)
{
    float NoL = dot(m.N, L);
    float3 total = 0.0.xxx;

    if (m.fuzzWeight > 1e-4 && NoL > 1e-4)
    {
        float sheenBrdf = mx_zeltner_sheen_brdf(L, m.V, m.N, m.NoV, m.fuzzRoughness);
        total += m.fuzzWeight * m.fuzzColor * m.fuzzDirAlbedo * sheenBrdf;
    }

    if (m.coatWeight > 1e-4)
    {
        float NcoL = dot(m.Nc, L);
        if (NcoL > 1e-4)
        {
            float3 Hc = normalize(m.V + L);
            float VcoH = clamp(dot(m.V, Hc), 0.001, 1.0);
            float fCoat = mx_fresnel_dielectric(VcoH, m.coatIor);
            float2 dCoatAlpha = max(m.coatAlpha, 0.0016);
            total += m.coatLayerThrough * m.coatWeight *
                     PtOpenPBREvalGGX(m.Nc, m.Tc, m.V, L, m.NcoV, dCoatAlpha, m.coatAniso > 1e-4, fCoat.xxx);
        }
    }

    float3 substrate = 0.0.xxx;
    if (NoL > 1e-4)
    {
        bool hasSpec = m.metallic > 1e-4 || abs(m.modulatedEta - 1.0) > 1e-4 || m.thinFilmWeight > 1e-4;
        if (hasSpec)
        {
            float3 H = normalize(m.V + L);
            float VoH = clamp(dot(m.V, H), 0.001, 1.0);
            float3 F = PtOpenPBRSpecFresnel(m, VoH, m.modulatedEta, m.metallic, true);
            float2 dSpecAlpha = max(m.specAlpha, 0.0016);
            substrate += PtOpenPBREvalGGX(m.N, m.T, m.V, L, m.NoV, dSpecAlpha, m.specAniso > 1e-4, F);
        }
    }

    float dielecOpaque = (1.0 - m.metallic) * (1.0 - m.transmissionWeight);
    if (dielecOpaque > 1e-4)
    {
        float3 opaque = 0.0.xxx;
        float diffWeight = (1.0 - m.sssWeight) * m.baseWeight;
        if (diffWeight > 1e-4 && NoL > 1e-4)
        {
            if (m.baseDiffuseRoughness > 1e-4)
            {
                float LoV = clamp(dot(L, m.V), -1.0, 1.0);
                opaque += diffWeight *
                          mx_oren_nayar_compensated_diffuse(m.NoV, NoL, LoV, m.baseDiffuseRoughness, m.baseColor) *
                          (NoL / PI);
            }
            else
            {
                opaque += diffWeight * m.baseColor * (NoL / PI);
            }
        }

        if (m.sssWeight > 1e-4)
        {
            if (m.thin)
            {
                if (NoL > 1e-4)
                    opaque += m.sssWeight * (0.5 * (1.0 - m.sssAnisotropy)) * m.sssColor * (NoL / PI);
                else if (allowBackside && NoL < -1e-4)
                    opaque += m.sssWeight * (0.5 * (1.0 + m.sssAnisotropy)) * m.sssColor * (-NoL / PI);
            }
            else
            {
                float3 wrap = m.sssWrap;
                float3 wrapped = saturate((NoL + wrap) / (1.0.xxx + wrap)) / (PI * (1.0.xxx + wrap));
                opaque += m.sssWeight * m.sssColor * wrapped;
            }
        }

        substrate += dielecOpaque * m.specThrough * opaque;
    }

    total += m.substrateThrough * substrate;
    return all(isfinite(total)) ? max(total, 0.0) : 0.0.xxx;
}

// Plans a single unbiased direct-light sample (single PtOpenPBREvalDirect call site, single shadow ray).
PtShadowPlan PtOpenPBRPlanDirect(PtOpenPBR m, bool skipArea, uint seedPair)
{
    PtShadowPlan plan = (PtShadowPlan)0;
    uint nDir = cb_numDirectionalLights;
    uint nPt = cb_numPointLights;
    uint nSpot = cb_numSpotLights;
    uint nArea = skipArea ? 0u : cb_numAreaLights;
    uint nLocal = nPt + nSpot + nArea;
    if (nDir == 0u && nLocal == 0u)
        return plan;

    float2 uLight = PtCameraPair(seedPair);
    bool pickDir = nLocal == 0u || (nDir > 0u && uLight.x < 0.5);
    float lightScale = (nDir > 0u && nLocal > 0u) ? 2.0 : 1.0;

    float3 L = 0.0.xxx;
    float3 shadowDir = 0.0.xxx;
    float3 rad = 0.0.xxx;
    float sDist = 10000.0;

    if (pickDir)
    {
        uint dIdx = nDir > 1u ? min(uint(uLight.y * float(nDir)), nDir - 1u) : 0u;
        DirectionalLight sun = LoadDirectionalLight(dIdx);
        if (sun.color.w <= 0.0)
            return plan;

        L = normalize(RotateVectorByQuat(float3(0.0, 0.0, 1.0), sun.rotation));
        rad = sun.color.rgb * (sun.color.w * float(nDir) * lightScale);
        shadowDir = L;
        if (cb_sunTanHalfAngle > 0.0)
        {
            float3 tangent = abs(L.y) < 0.99 ? normalize(cross(L, float3(0.0, 1.0, 0.0)))
                                             : normalize(cross(L, float3(1.0, 0.0, 0.0)));
            float3 bitangent = cross(L, tangent);
            float2 u = PtCameraPair(14u);
            float r = sqrt(u.x) * cb_sunTanHalfAngle;
            float a = 2.0 * PI * u.y;
            shadowDir = normalize(L + (tangent * cos(a) + bitangent * sin(a)) * r);
        }
    }
    else
    {
        uint lIdx = nLocal > 1u ? min(uint(uLight.y * float(nLocal)), nLocal - 1u) : 0u;
        if (lIdx < nPt)
        {
            PointLight light = LoadPointLight(lIdx);
            float3 toLight = light.position.xyz - m.P;
            float dist = length(toLight);
            float range = light.position.w;
            if (light.color.w > 0.0 && dist < range && dist > 1e-4)
            {
                L = toLight / dist;
                float falloff = 1.0 - dist / range;
                rad = light.color.rgb * light.color.w * RT_DistanceFalloff(dist, range, falloff * falloff);
                shadowDir = L;
                sDist = dist;
            }
        }
        else if (lIdx < nPt + nSpot)
        {
            SpotLight light = LoadSpotLight(lIdx - nPt);
            float3 toLight = light.position.xyz - m.P;
            float dist = length(toLight);
            float range = light.position.w;
            if (light.color.w > 0.0 && dist < range && dist > 1e-4)
            {
                L = toLight / dist;
                float3 spotDir = normalize(RotateVectorByQuat(float3(0.0, 0.0, -1.0), light.rotation));
                float theta = dot(-L, spotDir);
                float cutoffCos = cos(radians(light.params.x));
                float outerCos = cos(radians(light.params.x + light.params.y));
                if (theta >= outerCos)
                {
                    float falloff = 1.0 - dist / range;
                    float atten = RT_DistanceFalloff(dist, range, max(0.0, falloff * falloff));
                    rad = light.color.rgb * light.color.w * atten * smoothstep(outerCos, cutoffCos, theta);
                    shadowDir = L;
                    sDist = dist;
                }
            }
        }
        else
        {
            uint areaIdx = lIdx - nPt - nSpot;
            AreaLight light = LoadAreaLight(areaIdx);
            if (light.color.w > 0.0)
            {
                float3 lightForward = normalize(RotateVectorByQuat(float3(0.0, 0.0, -1.0), light.rotation));
                float range = light.position.w;
                float guideRough = max(min(m.specRoughness, m.coatWeight > 0.25 ? m.coatRoughness : 1.0), 0.04);
                float3 areaTarget;
                float weight = PtPanel(light, m.P, m.N, m.V, lightForward, guideRough,
                                       PtCameraPair(15u + areaIdx), areaTarget);
                float closestDist = distance(m.P, areaTarget);
                if (closestDist < range && closestDist > 0.001 && weight > 0.0)
                {
                    float3 toTarget = areaTarget - m.P;
                    float dist = length(toTarget);
                    L = toTarget / dist;
                    float outputCos = dot(-L, lightForward);
                    if (outputCos > 0.0)
                    {
                        float ratio = closestDist / range;
                        float atten = max(0.0, 1.0 - ratio * ratio);
                        atten *= atten;
                        atten /= cb_physicalFalloff != 0u ? max(dist * dist, 1e-4) : dist * dist + 1.0;
                        rad = light.color.rgb * light.color.w * atten * outputCos * weight;
                        shadowDir = L;
                        sDist = max(dist - 0.02, 0.001);
                    }
                }
            }
        }

        rad *= float(nLocal) * lightScale;
    }

    if (!any(rad > 0.0))
        return plan;

    bool allowBack = m.sssWeight > 1e-4 && m.thin;
    float3 brdf = PtOpenPBREvalDirect(m, L, allowBack);
    if (!any(brdf > 0.0))
        return plan;

    plan.origin = (dot(m.N, L) < 0.0 && m.thin) ? (m.P - m.Ng * 0.002) : m.origin;
    plan.dir = shadowDir;
    plan.dist = sDist;
    plan.radiance = rad * brdf;
    plan.valid = true;
    return plan;
}

float3 PtOpenPBRSampleHalf(float3 N, float3 T, float3 V, float2 alpha, bool aniso, float2 u)
{
    if (0.5 * (alpha.x + alpha.y) <= 0.002)
        return N;

    float3 basisT = aniso ? T : PtOrthoTangent(N, float3(0.0, 0.0, 0.0));
    float3 basisB = cross(N, basisT);
    float3 Vl = float3(dot(V, basisT), dot(V, basisB), max(dot(V, N), 0.001));
    float3 Hl = mx_ggx_importance_sample_VNDF(u, Vl, alpha);
    return normalize(Hl.x * basisT + Hl.y * basisB + Hl.z * N);
}

float PtOpenPBRGGXWeight(float3 N, float3 T, float3 V, float3 L, float NoV, float2 alpha, bool aniso)
{
    float NoL = max(abs(dot(N, L)), 1e-4);
    if (aniso)
    {
        float3 B = cross(N, T);
        float3 Vl = float3(dot(V, T), dot(V, B), NoV);
        float3 Ll = float3(dot(L, T), dot(L, B), NoL);
        return PtAnisoG2OverG1(Vl, Ll, alpha);
    }

    float a2 = alpha.x * alpha.x;
    float lv = sqrt(a2 + (1.0 - a2) * NoV * NoV) / max(NoV, 1e-4);
    float ll = sqrt(a2 + (1.0 - a2) * NoL * NoL) / NoL;
    return (1.0 + lv) / (lv + ll);
}

void PtOpenPBRPlanRefract(PtOpenPBR m,
                          float3 H,
                          float uDisp,
                          out float eta,
                          out float3 dispWeight,
                          out float3 Lrefr,
                          out bool validRefr)
{
    eta = m.exiting ? m.specIor : m.modulatedEta;
    dispWeight = 1.0.xxx;
    if (!m.exiting && !m.thin && m.dispersionScale > 1e-4 && m.dispersionAbbe > 0.0)
    {
        uint channel = min(uint(uDisp * 3.0), 2u);
        float shift = channel == 0u ? -0.3519 : (channel == 1u ? 0.0 : 0.6481);
        eta = max(eta + m.dispersionScale * ((eta - 1.0) / max(m.dispersionAbbe, 1.0)) * shift, 1.001);
        dispWeight = channel == 0u
                         ? float3(3.0, 0.0, 0.0)
                         : (channel == 1u ? float3(0.0, 3.0, 0.0) : float3(0.0, 0.0, 3.0));
    }

    if (m.thin)
    {
        float avgAlpha = 0.5 * (m.specAlpha.x + m.specAlpha.y);
        float3 Lrefl = reflect(-m.V, H);
        Lrefr = avgAlpha <= 0.002 ? -m.V : normalize(Lrefl - 2.0 * dot(Lrefl, m.N) * m.N);
        validRefr = dot(Lrefr, m.N) < -1e-4;
    }
    else
    {
        Lrefr = refract(-m.V, H, m.exiting ? eta : rcp(eta));
        validRefr = dot(Lrefr, Lrefr) > 1e-6 && dot(Lrefr, m.N) < -1e-4;
        if (validRefr)
            Lrefr = normalize(Lrefr);
    }
}

PtBounce PtOpenPBRPlanBounce(PtOpenPBR m, uint pairIndex, bool pureGlass)
{
    PtBounce b0 = (PtBounce)0;

    float2 uDir = PtCameraPair(pairIndex);
    float2 uLobe = PtCameraPair(pairIndex + 1u);
    bool aniso = m.specAniso > 1e-4;

    if (m.exiting || pureGlass)
    {
        float3 H = PtOpenPBRSampleHalf(m.N, m.T, m.V, m.specAlpha, aniso, uDir);
        float eta;
        float3 dispWeight;
        float3 Lrefr;
        bool validRefr;
        PtOpenPBRPlanRefract(m, H, uLobe.x, eta, dispWeight, Lrefr, validRefr);

        float VoH = clamp(dot(m.V, H), 0.001, 1.0);
        float3 F = m.exiting
                       ? mx_fresnel_dielectric(VoH, rcp(eta)).xxx
                       : PtOpenPBRSpecFresnel(m, VoH, eta, 0.0, true);
        float3 Lrefl = reflect(-m.V, H);
        bool validRefl = dot(Lrefl, m.N) > 1e-4;
        float gRefl = validRefl ? PtOpenPBRGGXWeight(m.N, m.T, m.V, Lrefl, m.NoV, m.specAlpha, aniso) : 0.0;
        float gRefr = validRefr ? PtOpenPBRGGXWeight(m.N, m.T, m.V, Lrefr, m.NoV, m.specAlpha, aniso) : 0.0;

        if (!validRefr)
        {
            if (validRefl)
            {
                b0.origin = m.P;
                b0.dir = Lrefl;
                b0.weight = dispWeight * gRefl;
                b0.absorption = m.exiting ? m.absorption : 0.0.xxx;
                b0.valid = true;
            }

            return b0;
        }

        float fMax = max(F.r, max(F.g, F.b));
        float pRefl = validRefl && fMax > 1e-4 ? clamp(fMax, 0.05, 0.95) : 0.0;
        if (uLobe.y < pRefl)
        {
            b0.origin = m.exiting ? m.P : m.origin;
            b0.dir = Lrefl;
            b0.weight = dispWeight * (F / pRefl) * gRefl;
            b0.absorption = m.exiting ? m.absorption : 0.0.xxx;
            b0.valid = true;
            return b0;
        }

        float3 oneMinusF = max(1.0.xxx - F, 0.0);
        b0.origin = m.P;
        b0.dir = Lrefr;
        b0.weight = dispWeight * (oneMinusF / max(1.0 - pRefl, 1e-4)) * gRefr;
        if (!m.exiting)
        {
            b0.weight *= m.transTint;
            b0.absorption = m.absorption;
        }

        b0.valid = true;
        return b0;
    }

    const float3 luma = float3(0.2126, 0.7152, 0.0722);
    float wFuzz = dot(m.fuzzWeight * m.fuzzColor * m.fuzzDirAlbedo, luma);
    float wCoat = dot(m.coatLayerThrough * m.coatWeight * m.coatDirAlbedo, luma);
    float wMetal = dot(m.substrateThrough * m.metallic * m.specWeight * m.baseColor * m.baseWeight, luma);

    float dielecWeight = 1.0 - m.metallic;
    float3 dielecReflEst = max(1.0.xxx - m.specThrough, 0.0);
    float wSpec = dot(m.substrateThrough * dielecWeight * dielecReflEst, luma);
    float wTrans = dot(m.substrateThrough * dielecWeight * m.specThrough * m.transmissionWeight * m.transTint, luma);

    float opaqueWeight = 1.0 - m.transmissionWeight;
    float3 diffAlbedo = (1.0 - m.sssWeight) * m.baseWeight * m.baseColor + m.sssWeight * m.sssColor;
    float wDiff = dot(m.substrateThrough * dielecWeight * m.specThrough * opaqueWeight * diffAlbedo, luma);

    float wSum = wFuzz + wCoat + wMetal + wSpec + wTrans + wDiff;
    if (wSum <= 1e-6)
        return b0;

    // Floor every active lobe's sampling weight so grazing Fresnel or weak lobes cannot divide by tiny p.
    float minW = 0.06 * wSum;
    if (wFuzz > 1e-6)
        wFuzz = max(wFuzz, minW);
    if (wCoat > 1e-6)
        wCoat = max(wCoat, minW);
    if (wMetal > 1e-6)
        wMetal = max(wMetal, minW);
    if (wSpec > 1e-6)
        wSpec = max(wSpec, minW);
    if (wTrans > 1e-6)
        wTrans = max(wTrans, minW);
    if (wDiff > 1e-6)
        wDiff = max(wDiff, minW);

    float wTotal = wFuzz + wCoat + wMetal + wSpec + wTrans + wDiff;

    float pick = uLobe.x * wTotal;
    if (pick < wFuzz)
    {
        float p = wFuzz / wTotal;
        float pdf;
        float3 L = mx_zeltner_sheen_importance_sample(uDir, m.V, m.N, m.fuzzRoughness, pdf);
        if (dot(m.N, L) <= 1e-4)
            return b0;

        b0.origin = m.origin;
        b0.dir = L;
        b0.weight = (m.fuzzWeight * m.fuzzColor * m.fuzzDirAlbedo) / p;
        b0.valid = true;
        return b0;
    }

    pick -= wFuzz;
    if (pick < wCoat)
    {
        float p = wCoat / wTotal;
        bool cAniso = m.coatAniso > 1e-4;
        float3 H = PtOpenPBRSampleHalf(m.Nc, m.Tc, m.V, m.coatAlpha, cAniso, uDir);
        float3 L = reflect(-m.V, H);
        float VcoH = saturate(dot(m.V, H));
        if (dot(m.Nc, L) <= 1e-4 || VcoH <= 1e-4)
            return b0;

        float fCoat = mx_fresnel_dielectric(VcoH, m.coatIor);
        float g = PtOpenPBRGGXWeight(m.Nc, m.Tc, m.V, L, m.NcoV, m.coatAlpha, cAniso);
        b0.origin = m.origin;
        b0.dir = L;
        b0.weight = m.coatLayerThrough * (m.coatWeight * fCoat * g / p);
        b0.valid = true;
        return b0;
    }

    pick -= wCoat;
    if (pick < wMetal + wSpec)
    {
        bool isMetal = pick < wMetal;
        float p = (isMetal ? wMetal : wSpec) / wTotal;
        float3 H = PtOpenPBRSampleHalf(m.N, m.T, m.V, m.specAlpha, aniso, uDir);
        float3 L = reflect(-m.V, H);
        float VoH = saturate(dot(m.V, H));
        if (dot(m.N, L) <= 1e-4 || VoH <= 1e-4)
            return b0;

        float3 F = PtOpenPBRSpecFresnel(m, VoH, m.modulatedEta, isMetal ? 1.0 : 0.0, true);
        float g = PtOpenPBRGGXWeight(m.N, m.T, m.V, L, m.NoV, m.specAlpha, aniso);
        float scale = isMetal ? (m.metallic / p) : (dielecWeight / p);
        b0.origin = m.origin;
        b0.dir = L;
        b0.weight = m.substrateThrough * scale * F * g;
        b0.valid = true;
        return b0;
    }

    pick -= (wMetal + wSpec);
    if (pick < wTrans)
    {
        float p = wTrans / wTotal;
        float3 H = PtOpenPBRSampleHalf(m.N, m.T, m.V, m.specAlpha, aniso, uDir);
        float eta;
        float3 dispWeight;
        float3 Lrefr;
        bool validRefr;
        PtOpenPBRPlanRefract(m, H, uLobe.y, eta, dispWeight, Lrefr, validRefr);
        if (!validRefr)
            return b0;

        float gRefr = PtOpenPBRGGXWeight(m.N, m.T, m.V, Lrefr, m.NoV, m.specAlpha, aniso);
        b0.origin = m.P;
        b0.dir = Lrefr;
        b0.weight = m.substrateThrough * (dielecWeight * m.transmissionWeight / p) * m.specThrough *
                    m.transTint * dispWeight * gRefr;
        b0.absorption = m.absorption;
        b0.valid = true;
        return b0;
    }

    float p = wDiff / wTotal;
    if (m.sssWeight > 1e-4 && m.thin)
    {
        float diffLuma = dot((1.0 - m.sssWeight) * m.baseWeight * m.baseColor, luma);
        float sssLuma = dot(m.sssWeight * m.sssColor, luma);
        float pBack = (sssLuma / max(diffLuma + sssLuma, 1e-6)) * (0.5 * (1.0 + m.sssAnisotropy));
        if (uLobe.y < pBack)
        {
            float backCos = sqrt(1.0 - uDir.x);
            b0.origin = m.P - m.Ng * 0.002;
            b0.dir = PtDirection(-m.N, backCos, uDir.y);
            b0.weight = m.substrateThrough * (dielecWeight * opaqueWeight / max(p * pBack, 1e-4)) * m.specThrough *
                        (m.sssWeight * 0.5 * (1.0 + m.sssAnisotropy) * m.sssColor);
            b0.valid = true;
            return b0;
        }

        float NoL = sqrt(1.0 - uDir.x);
        float3 L = PtDirection(m.N, NoL, uDir.y);
        float3 frontDiff = (1.0 - m.sssWeight) * m.baseWeight * m.baseColor +
                           m.sssWeight * (0.5 * (1.0 - m.sssAnisotropy)) * m.sssColor;
        b0.origin = m.origin;
        b0.dir = L;
        b0.weight = m.substrateThrough * (dielecWeight * opaqueWeight / max(p * (1.0 - pBack), 1e-4)) *
                    m.specThrough * frontDiff;
        b0.valid = true;
        return b0;
    }

    float NoL = sqrt(1.0 - uDir.x);
    float3 L = PtDirection(m.N, NoL, uDir.y);
    float3 baseDiff = m.baseColor;
    if (m.baseDiffuseRoughness > 1e-4)
    {
        float LoV = clamp(dot(L, m.V), -1.0, 1.0);
        baseDiff = mx_oren_nayar_compensated_diffuse(m.NoV, NoL, LoV, m.baseDiffuseRoughness, m.baseColor);
    }

    float3 diffuse = (1.0 - m.sssWeight) * m.baseWeight * baseDiff + m.sssWeight * m.sssColor;
    b0.origin = m.origin;
    b0.dir = L;
    b0.weight = m.substrateThrough * (dielecWeight * opaqueWeight / p) * m.specThrough * diffuse;
    b0.valid = true;
    return b0;
}

float3 PtOpenPBRShade(PeSurfaceInputs inputs,
                      PeSurfacePoint sp,
                      HitPayload parent,
                      uint renderType,
                      float3 shadowOffset,
                      float curvature)
{
    PtOpenPBR m = PtOpenPBRInit(inputs, sp, renderType, shadowOffset, curvature);
    bool primary = parent.depth == 0u && parent.rayType == 0u;
    float3 result = 0.0.xxx;

#ifdef LIVE_PATH_TRACING
    bool opaque = renderType < 3u && m.coverage >= 1.0 && m.transmissionWeight == 0.0;
    bool lit = !any(m.emission > 0.0);
    bool supported = cb_numAreaLights > 0u && cb_numAreaLights <= 256u;
    bool useReservoir = primary && opaque && lit && supported && !m.hasExtraLobes;
    bool splitCoverage = primary && m.coverage < 1.0 && m.transmissionWeight == 0.0;
    if (primary)
    {
        PtSurface guide = (PtSurface)0;
        guide.P = m.P;
        guide.origin = m.origin;
        guide.N = m.coatWeight > 0.5 ? m.Nc : m.N;
        guide.V = m.V;
        guide.roughness = clamp(min(m.specRoughness, m.coatWeight > 0.25 ? m.coatRoughness : 1.0), 0.04, 1.0);
        float3 baseGuide = lerp(m.baseColor * m.baseWeight, m.sssColor, m.sssWeight);
        guide.albedo = saturate(baseGuide + m.fuzzWeight * m.fuzzColor * m.fuzzDirAlbedo);
        guide.metallic = m.metallic;
        float f = (m.specIor - 1.0) / (m.specIor + 1.0);
        guide.F0 = lerp(saturate(f * f * m.specColor * m.specWeight), guide.albedo, m.metallic);
        guide.transmission = m.transmissionWeight;
        guide.emission = m.emission;
        guide.coverage = m.coverage;
        PtSurfaceGuides(guide, renderType);
        if (useReservoir)
            result += PtResamplePanels(guide, parent.previousXYW);
        else
            PtStoreReservoir(DispatchRaysIndex().xy, 0u.xxxx);
    }
#else
    const bool useReservoir = false;
    const bool splitCoverage = false;
#endif

    // Plan shadow + single indirect bounce so PtOpenPBR `m` dies before TraceShadowRay and recursive PtTrace.
    uint pairIndex = 2u + 3u * parent.depth;
    float coverage = m.coverage;

    PtShadowPlan shadowPlan = (PtShadowPlan)0;
    PtBounce b0 = (PtBounce)0;

    if (m.exiting)
    {
        if (parent.depth < 3u)
            b0 = PtOpenPBRPlanBounce(m, pairIndex + 1u, true);
    }
    else if (!splitCoverage && coverage < 1.0 && PtCameraPair(pairIndex).x >= coverage)
    {
        b0.origin = m.P;
        b0.dir = -m.V;
        b0.weight = 1.0.xxx;
        b0.valid = true;
        b0.coverageOnly = true;
    }
    else
    {
        result += m.emission;
        shadowPlan = PtOpenPBRPlanDirect(m, useReservoir, pairIndex);

        bool pureGlass = m.transmissionWeight >= 0.999 &&
                         m.metallic <= 1e-4 &&
                         m.coatWeight <= 1e-4 &&
                         m.fuzzWeight <= 1e-4;
        if (parent.depth < 3u)
        {
            b0 = PtOpenPBRPlanBounce(m, pairIndex + 1u, pureGlass);
#ifdef LIVE_PATH_TRACING
            if (b0.valid && !pureGlass)
            {
                float peakW = max(b0.weight.r, max(b0.weight.g, b0.weight.b));
                if (peakW > 10.0)
                    b0.weight *= 10.0 / peakW;

                if (parent.depth >= 1u)
                {
                    float pSurvive = parent.depth >= 2u
                                         ? clamp(peakW, 0.15, 0.90)
                                         : clamp(peakW * 1.5, 0.25, 1.0);
                    float rr = parent.depth >= 2u ? PtCameraPair(13u).x : PtCameraPair(12u).x;
                    if (rr >= pSurvive)
                        b0.valid = false;
                    else
                        b0.weight = min(b0.weight / pSurvive, 10.0.xxx);
                }
            }
#endif
        }
    }

    // PtOpenPBR `m` and PeSurfaceInputs are dead from here on.
    if (shadowPlan.valid)
        result += shadowPlan.radiance * TraceShadowRay(shadowPlan.origin, shadowPlan.dir, shadowPlan.dist);

    float dist;
    if (b0.valid && any(b0.weight > 0.0) && all(isfinite(b0.weight)))
    {
        float3 incoming = PtTrace(parent, b0.origin, b0.dir, dist, b0.coverageOnly);
        float3 atten = any(b0.absorption > 0.0) ? exp(-b0.absorption * max(dist, 0.0)) : 1.0.xxx;
        float3 contrib = b0.weight * atten * incoming;
        if (all(isfinite(contrib)))
            result += max(contrib, 0.0);
    }

    [branch]
    if (splitCoverage)
    {
        float3 coverDir = normalize(WorldRayDirection());
        float3 coverOrigin = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
        return lerp(PtTrace(parent, coverOrigin, coverDir, dist, true), result, coverage);
    }

    return result;
}
