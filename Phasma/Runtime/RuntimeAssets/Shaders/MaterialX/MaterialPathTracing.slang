// OpenPBR BSDF path tracing for MaterialX RT hits (MaterialHitMain.slang).
// PtOpenPBREvalDirect and TraceShadowRay are inlined once each: keep a single call site. PtOpenPBR and PeSurfaceInputs
// die before any TraceRay executes, so RT stack spills stay minimal.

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
    float2 specAlbedoFit;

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
    float2 coatAlbedoFit;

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

// GGX directional albedo as (scale, bias) of F0: one fit serves every F0 of a lobe. MaterialX's scale is up to 9% low
// on smooth lobes near grazing, so it comes from PtGgxLoss instead: scale + bias is what a white lobe keeps.
float2 PtAlbedoFit(float cosTheta, float2 alpha)
{
    float a = 0.5 * (alpha.x + alpha.y);
    float bias = mx_ggx_dir_albedo(cosTheta, a, 0.0.xxx, 1.0.xxx).x;
    return float2(max(1.0 - PtGgxLoss(cosTheta, a) - bias, 0.0), bias);
}

// Turquin's compensation, as mx_ggx_energy_compensation: the light GGX loses between microfacets, tinted by F.
float3 PtMultiScatter(float3 F, float2 albedoFit)
{
    float single = albedoFit.x + albedoFit.y;
    return 1.0.xxx + F * ((1.0 - single) / max(single, 1e-3));
}

float PtLobeAlbedo(float f0, float2 albedoFit)
{
    float single = f0 * albedoFit.x + albedoFit.y;
    return saturate(single * PtMultiScatter(f0.xxx, albedoFit).x);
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
float3 PtFastThinFilmFresnel(float cosTheta,
                             float cosThetaT,
                             float3 r23,
                             float3 eta3,
                             float thicknessNm,
                             float eta2)
{
    const float3x3 XYZ_TO_RGB = float3x3(2.3706743, -0.5138850, 0.0052982,
                                         -0.9000405, 1.4253036, -0.0146949,
                                         -0.4706338, 0.0885814, 1.0093968);

    float R12 = mx_fresnel_dielectric(cosTheta, eta2);
    float T121 = 1.0 - R12;
    float3 r123 = sqrt(max(R12 * r23, 0.0));

    float3 phi23 = float3(eta3.x < eta2 ? PI : 0.0,
                          eta3.y < eta2 ? PI : 0.0,
                          eta3.z < eta2 ? PI : 0.0);
    float3 phaseShift = PI + phi23;

    float opd = 2.0 * eta2 * cosThetaT * (thicknessNm * 1.0e-9);
    float3 smRgb = mx_matrix_mul(XYZ_TO_RGB, 2.0 * mx_eval_sensitivity(opd, phaseShift));

    float3 Rs = (T121 * T121 * r23) / max(1.0.xxx - R12 * r23, 1e-4);
    float3 C1 = (Rs - T121) * r123;
    return saturate(R12.xxx + Rs + C1 * smRgb);
}

// Blended metallic + dielectric reflectance, multiple scattering included, with a single thin-film call site.
// Each side takes its own tint and compensation before the blend, as the bounce samples them apart.
float3 PtOpenPBRSpecReflectance(PtOpenPBR m, float cosTheta, float eta, float metalMix, bool allowThinFilm)
{
    float c = clamp(cosTheta, 0.001, 1.0);
    float3 dielecF = mx_fresnel_dielectric(c, eta).xxx;
    float3 reflectance = saturate(dielecF * m.specColor) * PtMultiScatter(dielecF, m.specAlbedoFit);
    float3 eta3 = eta.xxx;
    FresnelData metalFd = (FresnelData)0;

    if (metalMix > 1e-4)
    {
        float3 f0 = saturate(m.baseColor * m.baseWeight);
        metalFd = mx_init_fresnel_schlick(f0, m.specColor, 1.0.xxx, 5.0, 0.0, 1.5);
        float3 metalF = mx_fresnel_hoffman_schlick(c, metalFd);
        float3 metalReflectance = metalF * m.specWeight * PtMultiScatter(metalF, m.specAlbedoFit);
        reflectance = lerp(reflectance, metalReflectance, metalMix);
        eta3 = lerp(eta3, mx_f0_to_ior(f0), metalMix);
    }

    if (allowThinFilm && m.thinFilmWeight > 1e-4 && m.thinFilmThicknessNm > 1e-4)
    {
        float eta2 = max(m.thinFilmIor, 1.001);
        float sin2T = (1.0 - c * c) / (eta2 * eta2);
        float cosThetaT = sqrt(max(1.0 - sin2T, 0.0));
        float3 r23 = mx_fresnel_dielectric(cosThetaT, eta / eta2).xxx;
        if (metalMix > 1e-4)
            r23 = lerp(r23, mx_fresnel_hoffman_schlick(cosThetaT, metalFd), metalMix);

        float3 fTf = PtFastThinFilmFresnel(c, cosThetaT, r23, eta3, m.thinFilmThicknessNm, eta2);
        float3 tint = lerp(m.specColor, m.specWeight.xxx, metalMix);
        float3 filmReflectance = saturate(fTf * tint) * PtMultiScatter(fTf, m.specAlbedoFit);
        reflectance = lerp(reflectance, filmReflectance, m.thinFilmWeight);
    }

    return reflectance;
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
        m.coatAlbedoFit = PtAlbedoFit(m.NcoV, m.coatAlpha);
        m.coatDirAlbedo = PtLobeAlbedo(coatF0, m.coatAlbedoFit);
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

    m.specAlbedoFit = PtAlbedoFit(m.NoV, m.specAlpha);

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

    float dielecF0 = scaledF0;
    if (m.thinFilmWeight > 1e-4 && m.thinFilmThicknessNm > 1e-4)
        dielecF0 = max(dielecF0, 0.15 * m.thinFilmWeight);

    float specReflEst = (abs(m.modulatedEta - 1.0) <= 1e-4 && m.thinFilmWeight <= 1e-4)
                            ? 0.0
                            : PtLobeAlbedo(dielecF0, m.specAlbedoFit);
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
            float3 fCoat = mx_fresnel_dielectric(VcoH, m.coatIor).xxx;
            fCoat *= PtMultiScatter(fCoat, m.coatAlbedoFit);
            float2 dCoatAlpha = max(m.coatAlpha, 0.0016);
            total += m.coatLayerThrough * m.coatWeight *
                     PtOpenPBREvalGGX(m.Nc, m.Tc, m.V, L, m.NcoV, dCoatAlpha, m.coatAniso > 1e-4, fCoat);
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
            float3 F = PtOpenPBRSpecReflectance(m, VoH, m.modulatedEta, m.metallic, true);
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

// Light arriving at a surface point from one sampled light, before its shadow ray. No radiance: nothing to trace.
struct PtLightSample
{
    float3 L;
    float3 shadowDir;
    float dist;
    float3 radiance;
};

PtLightSample PtSampleSun(uint index)
{
    PtLightSample s = (PtLightSample)0;
    DirectionalLight sun = LoadDirectionalLight(index);
    if (sun.color.w <= 0.0)
        return s;

    float3 L = normalize(RotateVectorByQuat(float3(0.0, 0.0, 1.0), sun.rotation));
    s.L = L;
    s.radiance = sun.color.rgb * sun.color.w;
    s.shadowDir = L;
    s.dist = 10000.0;
    if (cb_sunTanHalfAngle > 0.0)
    {
        float3 tangent = abs(L.y) < 0.99 ? normalize(cross(L, float3(0.0, 1.0, 0.0)))
                                         : normalize(cross(L, float3(1.0, 0.0, 0.0)));
        float3 bitangent = cross(L, tangent);
        float2 u = PtCameraPair(14u);
        float r = sqrt(u.x) * cb_sunTanHalfAngle;
        float a = 2.0 * PI * u.y;
        s.shadowDir = normalize(L + (tangent * cos(a) + bitangent * sin(a)) * r);
    }

    return s;
}

PtLightSample PtSamplePoint(uint index, float3 P)
{
    PtLightSample s = (PtLightSample)0;
    PointLight light = LoadPointLight(index);
    float3 toLight = light.position.xyz - P;
    float dist = length(toLight);
    float range = light.position.w;
    if (light.color.w > 0.0 && dist < range && dist > 1e-4)
    {
        s.L = toLight / dist;
        float falloff = 1.0 - dist / range;
        s.radiance = light.color.rgb * light.color.w * RT_DistanceFalloff(dist, range, falloff * falloff);
        s.shadowDir = s.L;
        s.dist = dist;
    }

    return s;
}

PtLightSample PtSampleSpot(uint index, float3 P)
{
    PtLightSample s = (PtLightSample)0;
    SpotLight light = LoadSpotLight(index);
    float3 toLight = light.position.xyz - P;
    float dist = length(toLight);
    float range = light.position.w;
    if (light.color.w > 0.0 && dist < range && dist > 1e-4)
    {
        s.L = toLight / dist;
        float3 spotDir = normalize(RotateVectorByQuat(float3(0.0, 0.0, -1.0), light.rotation));
        float theta = dot(-s.L, spotDir);
        float cutoffCos = cos(radians(light.params.x));
        float outerCos = cos(radians(light.params.x + light.params.y));
        if (theta >= outerCos)
        {
            float falloff = 1.0 - dist / range;
            float atten = RT_DistanceFalloff(dist, range, max(0.0, falloff * falloff));
            s.radiance = light.color.rgb * light.color.w * atten * smoothstep(outerCos, cutoffCos, theta);
            s.shadowDir = s.L;
            s.dist = dist;
        }
    }

    return s;
}

PtLightSample PtSampleArea(uint index, PtOpenPBR m)
{
    PtLightSample s = (PtLightSample)0;
    AreaLight light = LoadAreaLight(index);
    if (light.color.w > 0.0)
    {
        float3 lightForward = normalize(RotateVectorByQuat(float3(0.0, 0.0, -1.0), light.rotation));
        float range = light.position.w;
        float guideRough = max(min(m.specRoughness, m.coatWeight > 0.25 ? m.coatRoughness : 1.0), 0.04);
        float3 areaTarget;
        float weight = PtPanel(light, m.P, m.N, m.V, lightForward, guideRough,
                               PtCameraPair(15u + index), areaTarget);
        float closestDist = distance(m.P, areaTarget);
        if (closestDist < range && closestDist > 0.001 && weight > 0.0)
        {
            float3 toTarget = areaTarget - m.P;
            float dist = length(toTarget);
            s.L = toTarget / dist;
            float outputCos = dot(-s.L, lightForward);
            if (outputCos > 0.0)
            {
                float ratio = closestDist / range;
                float atten = max(0.0, 1.0 - ratio * ratio);
                atten *= atten;
                atten /= cb_physicalFalloff != 0u ? max(dist * dist, 1e-4) : dist * dist + 1.0;
                s.radiance = light.color.rgb * light.color.w * atten * outputCos * weight;
                s.shadowDir = s.L;
                s.dist = max(dist - 0.02, 0.001);
            }
        }
    }

    return s;
}

// Plans a single unbiased direct-light sample (single PtOpenPBREvalDirect call site, single shadow ray).
// The coverage test shares seedPair.x: a hit it accepted has uLight.x below acceptedBelow, so rescale it to [0, 1).
PtShadowPlan PtOpenPBRPlanDirect(PtOpenPBR m, bool skipArea, uint seedPair, float acceptedBelow)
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
    uLight.x /= acceptedBelow;
    bool pickDir = nLocal == 0u || (nDir > 0u && uLight.x < 0.5);
    float lightScale = (nDir > 0u && nLocal > 0u) ? 2.0 : 1.0;

    PtLightSample light;
    if (pickDir)
    {
        uint sunIndex = nDir > 1u ? min(uint(uLight.y * float(nDir)), nDir - 1u) : 0u;
        light = PtSampleSun(sunIndex);
        light.radiance *= float(nDir) * lightScale;
    }
    else
    {
        uint localIndex = nLocal > 1u ? min(uint(uLight.y * float(nLocal)), nLocal - 1u) : 0u;
        if (localIndex < nPt)
            light = PtSamplePoint(localIndex, m.P);
        else if (localIndex < nPt + nSpot)
            light = PtSampleSpot(localIndex - nPt, m.P);
        else
            light = PtSampleArea(localIndex - nPt - nSpot, m);

        light.radiance *= float(nLocal) * lightScale;
    }

    if (!any(light.radiance > 0.0))
        return plan;

    bool allowBack = m.sssWeight > 1e-4 && m.thin;
    float3 brdf = PtOpenPBREvalDirect(m, light.L, allowBack);
    if (!any(brdf > 0.0))
        return plan;

    plan.origin = (dot(m.N, light.L) < 0.0 && m.thin) ? (m.P - m.Ng * 0.002) : m.origin;
    plan.dir = light.shadowDir;
    plan.dist = light.dist;
    plan.radiance = light.radiance * brdf;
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

// Both faces bend by specular_ior: coat and specular_weight only change how much reflects (modulatedEta), and a
// different index on each side would turn the light in a flat pane. A negative uDisp means no dispersion.
void PtOpenPBRPlanRefract(PtOpenPBR m,
                          float3 H,
                          float uDisp,
                          out float eta,
                          out float3 dispWeight,
                          out float3 Lrefr,
                          out bool validRefr)
{
    eta = m.specIor;
    dispWeight = 1.0.xxx;
    if (uDisp >= 0.0 && !m.thin && m.dispersionScale > 1e-4 && m.dispersionAbbe > 0.0)
    {
        uint channel = min(uint(uDisp * 3.0), 2u);
        float shift = channel == 0u ? -0.3519 : (channel == 1u ? 0.0 : 0.6481);
        eta = max(eta + m.dispersionScale * ((eta - 1.0) / max(m.dispersionAbbe, 1.0)) * shift, 1.001);

        // The entry already kept one channel; the exit only bends it.
        if (!m.exiting)
        {
            dispWeight = channel == 0u
                             ? float3(3.0, 0.0, 0.0)
                             : (channel == 1u ? float3(0.0, 3.0, 0.0) : float3(0.0, 0.0, 3.0));
        }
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

// Glass faces: a pure glass entry, or any exit from inside. Fresnel picks reflection or refraction.
PtBounce PtOpenPBRPlanGlass(PtOpenPBR m, uint pairIndex, float2 uDir, float2 uLobe, bool pureGlass)
{
    PtBounce b0 = (PtBounce)0;
    bool aniso = m.specAniso > 1e-4;
    float3 H = PtOpenPBRSampleHalf(m.N, m.T, m.V, m.specAlpha, aniso, uDir);
    float eta;
    float3 dispWeight;
    float3 Lrefr;
    bool validRefr;

    // ponytail: the exit repeats the previous vertex's channel draw, which is the entry unless the path bounced
    // inside; carry the channel in HitPayload if internal reflections need exact dispersion.
    float uDisp = uLobe.x;
    if (m.exiting)
    {
        const float2 uEntry = PtCameraPair(pairIndex - 2u);
        uDisp = pairIndex < 6u ? -1.0 : (pureGlass ? uEntry.x : uEntry.y);
    }

    PtOpenPBRPlanRefract(m, H, uDisp, eta, dispWeight, Lrefr, validRefr);

    float VoH = clamp(dot(m.V, H), 0.001, 1.0);
    float3 F = m.exiting
                   ? mx_fresnel_dielectric(VoH, rcp(eta)).xxx
                   : PtOpenPBRSpecReflectance(m, VoH, m.modulatedEta, 0.0, true);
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
            b0.weight = dispWeight * F * gRefl;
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

static const float3 PT_LUMA = float3(0.2126, 0.7152, 0.0722);

// How often each lobe is sampled, from its estimated reflectance. A zero total means the surface returns nothing.
struct PtLobeWeights
{
    float fuzz;
    float coat;
    float metal;
    float spec;
    float trans;
    float diff;
    float total;
};

float PtFloorLobe(float weight, float floorWeight)
{
    return weight > 1e-6 ? max(weight, floorWeight) : weight;
}

PtLobeWeights PtOpenPBRLobeWeights(PtOpenPBR m)
{
    PtLobeWeights w = (PtLobeWeights)0;
    w.fuzz = dot(m.fuzzWeight * m.fuzzColor * m.fuzzDirAlbedo, PT_LUMA);
    w.coat = dot(m.coatLayerThrough * m.coatWeight * m.coatDirAlbedo, PT_LUMA);
    float3 metalAlbedo = saturate(m.baseColor * m.baseWeight) * m.specAlbedoFit.x + m.specAlbedoFit.y;
    w.metal = dot(m.substrateThrough * m.metallic * m.specWeight * metalAlbedo, PT_LUMA);

    float dielecWeight = 1.0 - m.metallic;
    float3 dielecReflEst = max(1.0.xxx - m.specThrough, 0.0);
    w.spec = dot(m.substrateThrough * dielecWeight * dielecReflEst, PT_LUMA);
    w.trans = dot(m.substrateThrough * dielecWeight * m.specThrough * m.transmissionWeight * m.transTint, PT_LUMA);

    float opaqueWeight = 1.0 - m.transmissionWeight;
    float3 diffAlbedo = (1.0 - m.sssWeight) * m.baseWeight * m.baseColor + m.sssWeight * m.sssColor;
    w.diff = dot(m.substrateThrough * dielecWeight * m.specThrough * opaqueWeight * diffAlbedo, PT_LUMA);

    float sum = w.fuzz + w.coat + w.metal + w.spec + w.trans + w.diff;
    if (sum <= 1e-6)
        return w;

    // Floor every active lobe's sampling weight so grazing Fresnel or weak lobes cannot divide by tiny p.
    float floorWeight = 0.06 * sum;
    w.fuzz = PtFloorLobe(w.fuzz, floorWeight);
    w.coat = PtFloorLobe(w.coat, floorWeight);
    w.metal = PtFloorLobe(w.metal, floorWeight);
    w.spec = PtFloorLobe(w.spec, floorWeight);
    w.trans = PtFloorLobe(w.trans, floorWeight);
    w.diff = PtFloorLobe(w.diff, floorWeight);
    w.total = w.fuzz + w.coat + w.metal + w.spec + w.trans + w.diff;
    return w;
}

// Diffuse and subsurface, cosine sampled. Thin subsurface also leaves through the back.
PtBounce PtOpenPBRPlanDiffuse(PtOpenPBR m, float2 uDir, float uBack, float p)
{
    PtBounce b0 = (PtBounce)0;
    float dielecWeight = 1.0 - m.metallic;
    float opaqueWeight = 1.0 - m.transmissionWeight;
    if (m.sssWeight > 1e-4 && m.thin)
    {
        float diffLuma = dot((1.0 - m.sssWeight) * m.baseWeight * m.baseColor, PT_LUMA);
        float sssLuma = dot(m.sssWeight * m.sssColor, PT_LUMA);
        float pBack = (sssLuma / max(diffLuma + sssLuma, 1e-6)) * (0.5 * (1.0 + m.sssAnisotropy));
        if (uBack < pBack)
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

PtBounce PtOpenPBRPlanBounce(PtOpenPBR m, uint pairIndex, bool pureGlass)
{
    PtBounce b0 = (PtBounce)0;

    float2 uDir = PtCameraPair(pairIndex);
    float2 uLobe = PtCameraPair(pairIndex + 1u);
    bool aniso = m.specAniso > 1e-4;

    if (m.exiting || pureGlass)
        return PtOpenPBRPlanGlass(m, pairIndex, uDir, uLobe, pureGlass);

    float dielecWeight = 1.0 - m.metallic;
    PtLobeWeights w = PtOpenPBRLobeWeights(m);
    if (w.total <= 0.0)
        return b0;

    float pick = uLobe.x * w.total;
    if (pick < w.fuzz)
    {
        float p = w.fuzz / w.total;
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

    pick -= w.fuzz;
    if (pick < w.coat)
    {
        float p = w.coat / w.total;
        bool cAniso = m.coatAniso > 1e-4;
        float3 H = PtOpenPBRSampleHalf(m.Nc, m.Tc, m.V, m.coatAlpha, cAniso, uDir);
        float3 L = reflect(-m.V, H);
        float VcoH = saturate(dot(m.V, H));
        if (dot(m.Nc, L) <= 1e-4 || VcoH <= 1e-4)
            return b0;

        float3 fCoat = mx_fresnel_dielectric(VcoH, m.coatIor).xxx;
        fCoat *= PtMultiScatter(fCoat, m.coatAlbedoFit);
        float g = PtOpenPBRGGXWeight(m.Nc, m.Tc, m.V, L, m.NcoV, m.coatAlpha, cAniso);
        b0.origin = m.origin;
        b0.dir = L;
        b0.weight = m.coatLayerThrough * fCoat * (m.coatWeight * g / p);
        b0.valid = true;
        return b0;
    }

    pick -= w.coat;
    if (pick < w.metal + w.spec)
    {
        bool isMetal = pick < w.metal;
        float p = (isMetal ? w.metal : w.spec) / w.total;
        float3 H = PtOpenPBRSampleHalf(m.N, m.T, m.V, m.specAlpha, aniso, uDir);
        float3 L = reflect(-m.V, H);
        float VoH = saturate(dot(m.V, H));
        if (dot(m.N, L) <= 1e-4 || VoH <= 1e-4)
            return b0;

        float3 F = PtOpenPBRSpecReflectance(m, VoH, m.modulatedEta, isMetal ? 1.0 : 0.0, true);
        float g = PtOpenPBRGGXWeight(m.N, m.T, m.V, L, m.NoV, m.specAlpha, aniso);
        float scale = isMetal ? (m.metallic / p) : (dielecWeight / p);
        b0.origin = m.origin;
        b0.dir = L;
        b0.weight = m.substrateThrough * scale * F * g;
        b0.valid = true;
        return b0;
    }

    pick -= (w.metal + w.spec);
    if (pick < w.trans)
    {
        float p = w.trans / w.total;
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

    return PtOpenPBRPlanDiffuse(m, uDir, uLobe.y, w.diff / w.total);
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
        guide.F0 = lerp(saturate(f * f * m.specColor), guide.albedo, m.metallic) * m.specWeight;
        guide.energyCompensation = PtEnergyCompensation(m.NoV, guide.roughness, guide.F0);
        guide.transmission = m.transmissionWeight;
        guide.emission = m.emission;
        guide.coverage = m.coverage;
        guide.exiting = m.exiting;
        PtSurfaceGuides(guide, renderType);
        m.emission = 0.0.xxx;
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
    const bool pureGlass = m.transmissionWeight >= 0.999 &&
                           m.metallic <= 1e-4 &&
                           m.coatWeight <= 1e-4 &&
                           m.fuzzWeight <= 1e-4;

    if (m.exiting)
    {
        if (parent.depth < 3u)
            b0 = PtOpenPBRPlanBounce(m, pairIndex + 1u, pureGlass);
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
        shadowPlan = PtOpenPBRPlanDirect(m, useReservoir, pairIndex, splitCoverage ? 1.0 : coverage);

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
