#include "Material.h"
#include "Scene/OpenPBRMaterial.h"
#include "API/Reflection.h"
#include "Scene/PassInfoAsset.h"

namespace pe
{
    namespace
    {
        void WriteEffectiveAlphaCutoff(std::vector<uint8_t> &buffer,
                                       const std::vector<StructMemberInfo> &layout,
                                       RenderType renderType,
                                       float alphaCutoff)
        {
            for (const auto &member : layout)
            {
                if (member.name != "alphaCutoff")
                    continue;
                if (member.offset + sizeof(float) > buffer.size())
                    return;

                float effectiveAlphaCutoff = (renderType == RenderType::AlphaCut) ? alphaCutoff : 0.0f;
                WriteParamValue(buffer, member.offset, effectiveAlphaCutoff);
                return;
            }
        }

        void WriteDisplacementScale(std::vector<uint8_t> &buffer,
                                    const std::vector<StructMemberInfo> &layout,
                                    float displacementScale)
        {
            if (buffer.size() < sizeof(MaterialGpuData))
                return;

            bool matchesMaterialGpuData = false;
            for (const auto &member : layout)
            {
                if (member.name == "nightEmissive" &&
                    member.offset == offsetof(MaterialGpuData, attenuationColor) + 3u * sizeof(float))
                {
                    matchesMaterialGpuData = true;
                    break;
                }
            }
            if (!matchesMaterialGpuData)
                return;

            const uint32_t offset = static_cast<uint32_t>(offsetof(MaterialGpuData, shadowTransmittance) + 3u * sizeof(float));
            WriteParamValue(buffer, offset, displacementScale);
        }

        // glTF transmission (KHR_materials_transmission): the uncovered share passes, and the covered share's
        // non-metallic transmitted part is tinted by the base colour.
        // ponytail: constant factors only, as authored (no base colour texture, no linear_color decode); sample the
        // texture in the shadow passes if textured glass needs it.
        vec4 LegacyShadowTransmittance(const vec4 &baseColor, float metallic, float transmission)
        {
            const float coverage = std::clamp(baseColor.a, 0.0f, 1.0f);
            const float transmitted = std::clamp((1.0f - metallic) * transmission, 0.0f, 1.0f);
            const vec3 tint = glm::clamp(vec3(baseColor), vec3(0.0f), vec3(1.0f));
            return vec4(vec3(1.0f - coverage) + coverage * transmitted * tint, 0.0f);
        }
    } // namespace

    Material::Material() = default;

    void Material::PackLegacyFactors(mat4 factors[2]) const
    {
        factors[0] = mat4(1.f);
        factors[1] = mat4(1.f);

        // factors[0] layout:
        // [0] = baseColor rgba
        factors[0][0][0] = baseColorFactor.r;
        factors[0][0][1] = baseColorFactor.g;
        factors[0][0][2] = baseColorFactor.b;
        factors[0][0][3] = baseColorFactor.a;

        // [1] = emissive rgb + transmissionFactor
        factors[0][1][0] = emissiveFactor.r;
        factors[0][1][1] = emissiveFactor.g;
        factors[0][1][2] = emissiveFactor.b;
        factors[0][1][3] = transmissionFactor;

        // [2] = metallic, roughness, alphaCutoff, occlusionStrength
        factors[0][2][0] = metallic;
        factors[0][2][1] = roughness;
        factors[0][2][2] = alphaCutoff;
        factors[0][2][3] = occlusionStrength;

        // [3] = unused, normalScale, displacementScale, unused
        factors[0][3][1] = normalScale;
        factors[0][3][2] = displacementScale;

        // factors[1] layout:
        // [0] = thicknessFactor, attenuationDistance, ior
        factors[1][0][0] = thicknessFactor;
        factors[1][0][1] = attenuationDistance;
        factors[1][0][2] = ior;

        // [1] = attenuationColor rgb + nightEmissive
        factors[1][1][0] = attenuationColor.r;
        factors[1][1][1] = attenuationColor.g;
        factors[1][1][2] = attenuationColor.b;
        factors[1][1][3] = nightEmissive;
    }

    void Material::UnpackLegacyFactors(const mat4 factors[2], uint32_t mask)
    {
        baseColorFactor.r = factors[0][0][0];
        baseColorFactor.g = factors[0][0][1];
        baseColorFactor.b = factors[0][0][2];
        baseColorFactor.a = factors[0][0][3];

        emissiveFactor.r = factors[0][1][0];
        emissiveFactor.g = factors[0][1][1];
        emissiveFactor.b = factors[0][1][2];
        transmissionFactor = factors[0][1][3];

        metallic = factors[0][2][0];
        roughness = factors[0][2][1];
        alphaCutoff = factors[0][2][2];
        occlusionStrength = factors[0][2][3];

        normalScale = factors[0][3][1];
        displacementScale = factors[0][3][2];

        thicknessFactor = factors[1][0][0];
        attenuationDistance = factors[1][0][1];
        ior = factors[1][0][2];

        attenuationColor.r = factors[1][1][0];
        attenuationColor.g = factors[1][1][1];
        attenuationColor.b = factors[1][1][2];
        nightEmissive = factors[1][1][3];

        textureMask = mask;

        if (!passInfoAsset)
            passInfoAsset = ResourceManager::Get().Load<PassInfoAsset>(Path::RuntimeAssets + "PassInfo/standard_pbr.pass");
        SyncParamsFromLegacy();
    }

    size_t Material::ComputeHash() const
    {
        size_t h = 0;
        auto combine = [&h](size_t val)
        {
            h ^= val + 0x9e3779b9 + (h << 6) + (h >> 2);
        };

        combine(std::hash<float>{}(baseColorFactor.r));
        combine(std::hash<float>{}(baseColorFactor.g));
        combine(std::hash<float>{}(baseColorFactor.b));
        combine(std::hash<float>{}(baseColorFactor.a));
        combine(std::hash<float>{}(metallic));
        combine(std::hash<float>{}(roughness));
        combine(std::hash<float>{}(alphaCutoff));
        combine(std::hash<float>{}(emissiveFactor.r));
        combine(std::hash<float>{}(emissiveFactor.g));
        combine(std::hash<float>{}(emissiveFactor.b));
        combine(std::hash<float>{}(transmissionFactor));
        combine(std::hash<float>{}(occlusionStrength));
        combine(std::hash<float>{}(normalScale));
        combine(std::hash<float>{}(displacementScale));
        combine(std::hash<float>{}(wpoAmplitude));
        combine(std::hash<float>{}(wpoFrequency));
        combine(std::hash<float>{}(wpoSpeed));
        combine(static_cast<size_t>(wpoMode));
        combine(std::hash<float>{}(thicknessFactor));
        combine(std::hash<float>{}(ior));
        combine(static_cast<size_t>(renderType));
        combine(static_cast<size_t>(textureMask));
        combine(static_cast<size_t>(doubleSided));
        combine(std::hash<const void *>{}(openpbrSource.get()));

        for (int i = 0; i < 5; i++)
            combine(std::hash<void *>{}(static_cast<void *>(textures[i].get())));

        return h;
    }

    bool Material::Equals(const Material &other) const
    {
        if (openpbrSource != other.openpbrSource)
            return false;

        if (renderType != other.renderType)
            return false;
        if (textureMask != other.textureMask)
            return false;
        if (doubleSided != other.doubleSided)
            return false;

        if (baseColorFactor != other.baseColorFactor)
            return false;
        if (metallic != other.metallic)
            return false;
        if (roughness != other.roughness)
            return false;
        if (alphaCutoff != other.alphaCutoff)
            return false;
        if (emissiveFactor != other.emissiveFactor)
            return false;
        if (occlusionStrength != other.occlusionStrength)
            return false;
        if (normalScale != other.normalScale)
            return false;
        if (displacementScale != other.displacementScale)
            return false;
        if (wpoAmplitude != other.wpoAmplitude)
            return false;
        if (wpoFrequency != other.wpoFrequency)
            return false;
        if (wpoSpeed != other.wpoSpeed)
            return false;
        if (wpoMode != other.wpoMode)
            return false;
        if (transmissionFactor != other.transmissionFactor)
            return false;
        if (thicknessFactor != other.thicknessFactor)
            return false;
        if (ior != other.ior)
            return false;
        if (attenuationDistance != other.attenuationDistance)
            return false;
        if (attenuationColor != other.attenuationColor)
            return false;
        if (nightEmissive != other.nightEmissive)
            return false;

        for (int i = 0; i < 5; i++)
        {
            if (textures[i].get() != other.textures[i].get())
                return false;
        }

        return true;
    }

    void Material::SyncParamsFromLegacy()
    {
        params["baseColorFactor"] = baseColorFactor;
        params["emissiveFactor"] = emissiveFactor;
        params["transmissionFactor"] = transmissionFactor;
        params["metallic"] = metallic;
        params["roughness"] = roughness;
        params["alphaCutoff"] = (renderType == RenderType::AlphaCut) ? alphaCutoff : 0.0f;
        params["occlusionStrength"] = occlusionStrength;
        params["thicknessFactor"] = thicknessFactor;
        params["attenuationDistance"] = attenuationDistance;
        params["ior"] = ior;
        params["attenuationColor"] = attenuationColor;
        params["nightEmissive"] = nightEmissive;
        params["displacementScale"] = displacementScale;
        params["wpoAmplitude"] = wpoAmplitude;
        params["wpoFrequency"] = wpoFrequency;
        params["wpoSpeed"] = wpoSpeed;
        params["wpoMode"] = wpoMode;
    }

    void Material::SyncLegacyFromParams()
    {
        auto getFloat = [&](const std::string &name, float fallback) -> float
        {
            auto it = params.find(name);
            if (it == params.end())
                return fallback;
            if (auto *f = std::get_if<float>(&it->second))
                return *f;
            return fallback;
        };
        auto getVec3 = [&](const std::string &name, const vec3 &fallback) -> vec3
        {
            auto it = params.find(name);
            if (it == params.end())
                return fallback;
            if (auto *v = std::get_if<vec3>(&it->second))
                return *v;
            return fallback;
        };
        auto getVec4 = [&](const std::string &name, const vec4 &fallback) -> vec4
        {
            auto it = params.find(name);
            if (it == params.end())
                return fallback;
            if (auto *v = std::get_if<vec4>(&it->second))
                return *v;
            return fallback;
        };

        auto getUint = [&](const std::string &name, uint32_t fallback) -> uint32_t
        {
            auto it = params.find(name);
            if (it == params.end())
                return fallback;
            if (auto *u = std::get_if<uint32_t>(&it->second))
                return *u;
            return fallback;
        };

        baseColorFactor = getVec4("baseColorFactor", baseColorFactor);
        emissiveFactor = getVec3("emissiveFactor", emissiveFactor);
        transmissionFactor = getFloat("transmissionFactor", transmissionFactor);
        metallic = getFloat("metallic", metallic);
        roughness = getFloat("roughness", roughness);
        alphaCutoff = getFloat("alphaCutoff", alphaCutoff);
        occlusionStrength = getFloat("occlusionStrength", occlusionStrength);
        thicknessFactor = getFloat("thicknessFactor", thicknessFactor);
        attenuationDistance = getFloat("attenuationDistance", attenuationDistance);
        ior = getFloat("ior", ior);
        attenuationColor = getVec3("attenuationColor", attenuationColor);
        nightEmissive = getFloat("nightEmissive", nightEmissive);
        displacementScale = getFloat("displacementScale", displacementScale);
        wpoAmplitude = getFloat("wpoAmplitude", wpoAmplitude);
        wpoFrequency = getFloat("wpoFrequency", wpoFrequency);
        wpoSpeed = getFloat("wpoSpeed", wpoSpeed);
        wpoMode = getUint("wpoMode", wpoMode);
    }

    MaterialGpuData Material::BuildGpuData() const
    {
        MaterialGpuData data{};
        data.baseColorFactor = baseColorFactor;
        data.emissiveTransmission = vec4(emissiveFactor, transmissionFactor);
        float effectiveAlphaCutoff = (renderType == RenderType::AlphaCut) ? alphaCutoff : 0.0f;
        data.pbrParams = vec4(metallic, roughness, effectiveAlphaCutoff, occlusionStrength);
        data.transmissionVolume = vec4(thicknessFactor, attenuationDistance, ior, 0.f);
        data.attenuationColor = vec4(attenuationColor, nightEmissive);
        data.shadowTransmittance = LegacyShadowTransmittance(baseColorFactor, metallic, transmissionFactor);
        data.shadowTransmittance.w = displacementScale;
        return data;
    }

    // --- MaterialInstance ---

    MaterialInstance::MaterialInstance(Material *parent)
        : m_parent(parent)
    {
        if (parent && parent->openpbrSource)
        {
            // An absent scene OpenPBR state stays legacy; scene enrollment or explicit assignment enables the source.
            m_openpbrSource = parent->openpbrSource;
            MirrorOpenPBRToLegacy(*this);
        }
    }

    template <typename T, typename U>
    bool MaterialInstance::SetScalarOverride(std::optional<T> &opt, const std::string &paramKey, const U &value)
    {
        const T typed = static_cast<T>(value);
        if (opt.has_value() && *opt == typed)
            return false;
        opt = typed;
        m_paramOverrides[paramKey] = typed;
        dirty = true;
        return true;
    }

    template <typename T>
    void MaterialInstance::ClearScalarOverride(std::optional<T> &opt, const std::string &paramKey)
    {
        opt.reset();
        m_paramOverrides.erase(paramKey);
        dirty = true;
    }

    void MaterialInstance::ResetOptionalForParamKey(const std::string &paramKey)
    {
        if (paramKey == "baseColorFactor")
            m_baseColorOverride.reset();
        else if (paramKey == "metallic")
            m_metallicOverride.reset();
        else if (paramKey == "roughness")
            m_roughnessOverride.reset();
        else if (paramKey == "alphaCutoff")
            m_alphaCutoffOverride.reset();
        else if (paramKey == "emissiveFactor")
            m_emissiveOverride.reset();
        else if (paramKey == "occlusionStrength")
            m_occlusionStrengthOverride.reset();
        else if (paramKey == "transmissionFactor")
            m_transmissionFactorOverride.reset();
        else if (paramKey == "thicknessFactor")
            m_thicknessFactorOverride.reset();
        else if (paramKey == "attenuationDistance")
            m_attenuationDistanceOverride.reset();
        else if (paramKey == "ior")
            m_iorOverride.reset();
        else if (paramKey == "attenuationColor")
            m_attenuationColorOverride.reset();
        else if (paramKey == "displacementScale")
            m_displacementScaleOverride.reset();
        else if (paramKey == "wpoAmplitude")
            m_wpoAmplitudeOverride.reset();
        else if (paramKey == "wpoFrequency")
            m_wpoFrequencyOverride.reset();
        else if (paramKey == "wpoSpeed")
            m_wpoSpeedOverride.reset();
        else if (paramKey == "wpoMode")
            m_wpoModeOverride.reset();
    }

    void MaterialInstance::SetOptionalForParamKey(const std::string &paramKey, const MaterialParamValue &value)
    {
        if (auto *vp = std::get_if<vec4>(&value))
        {
            if (paramKey == "baseColorFactor")
                m_baseColorOverride = *vp;
        }
        else if (auto *vp = std::get_if<vec3>(&value))
        {
            if (paramKey == "emissiveFactor")
                m_emissiveOverride = *vp;
            else if (paramKey == "attenuationColor")
                m_attenuationColorOverride = *vp;
        }
        else if (auto *fp = std::get_if<float>(&value))
        {
            if (paramKey == "metallic")
                m_metallicOverride = *fp;
            else if (paramKey == "roughness")
                m_roughnessOverride = *fp;
            else if (paramKey == "alphaCutoff")
                m_alphaCutoffOverride = *fp;
            else if (paramKey == "occlusionStrength")
                m_occlusionStrengthOverride = *fp;
            else if (paramKey == "transmissionFactor")
                m_transmissionFactorOverride = *fp;
            else if (paramKey == "thicknessFactor")
                m_thicknessFactorOverride = *fp;
            else if (paramKey == "attenuationDistance")
                m_attenuationDistanceOverride = *fp;
            else if (paramKey == "ior")
                m_iorOverride = *fp;
            else if (paramKey == "displacementScale")
                m_displacementScaleOverride = *fp;
            else if (paramKey == "wpoAmplitude")
                m_wpoAmplitudeOverride = *fp;
            else if (paramKey == "wpoFrequency")
                m_wpoFrequencyOverride = *fp;
            else if (paramKey == "wpoSpeed")
                m_wpoSpeedOverride = *fp;
        }
        else if (auto *up = std::get_if<uint32_t>(&value))
        {
            if (paramKey == "wpoMode")
                m_wpoModeOverride = *up;
        }
    }

    bool MaterialInstance::SetBaseColorFactor(const vec4 &v)
    {
        return SetScalarOverride(m_baseColorOverride, "baseColorFactor", v);
    }
    bool MaterialInstance::SetMetallic(float v)
    {
        return SetScalarOverride(m_metallicOverride, "metallic", v);
    }
    bool MaterialInstance::SetRoughness(float v)
    {
        return SetScalarOverride(m_roughnessOverride, "roughness", v);
    }
    bool MaterialInstance::SetAlphaCutoff(float v)
    {
        return SetScalarOverride(m_alphaCutoffOverride, "alphaCutoff", v);
    }
    bool MaterialInstance::SetEmissiveFactor(const vec3 &v)
    {
        return SetScalarOverride(m_emissiveOverride, "emissiveFactor", v);
    }
    bool MaterialInstance::SetOcclusionStrength(float v)
    {
        return SetScalarOverride(m_occlusionStrengthOverride, "occlusionStrength", v);
    }
    bool MaterialInstance::SetTransmissionFactor(float v)
    {
        return SetScalarOverride(m_transmissionFactorOverride, "transmissionFactor", v);
    }
    bool MaterialInstance::SetThicknessFactor(float v)
    {
        return SetScalarOverride(m_thicknessFactorOverride, "thicknessFactor", v);
    }
    bool MaterialInstance::SetAttenuationDistance(float v)
    {
        return SetScalarOverride(m_attenuationDistanceOverride, "attenuationDistance", v);
    }
    bool MaterialInstance::SetIor(float v)
    {
        return SetScalarOverride(m_iorOverride, "ior", v);
    }
    bool MaterialInstance::SetAttenuationColor(const vec3 &v)
    {
        return SetScalarOverride(m_attenuationColorOverride, "attenuationColor", v);
    }
    bool MaterialInstance::SetDisplacementScale(float v)
    {
        return SetScalarOverride(m_displacementScaleOverride, "displacementScale", v);
    }
    bool MaterialInstance::SetWpoAmplitude(float v)
    {
        return SetScalarOverride(m_wpoAmplitudeOverride, "wpoAmplitude", v);
    }
    bool MaterialInstance::SetWpoFrequency(float v)
    {
        return SetScalarOverride(m_wpoFrequencyOverride, "wpoFrequency", v);
    }
    bool MaterialInstance::SetWpoSpeed(float v)
    {
        return SetScalarOverride(m_wpoSpeedOverride, "wpoSpeed", v);
    }
    bool MaterialInstance::SetWpoMode(uint32_t v)
    {
        return SetScalarOverride(m_wpoModeOverride, "wpoMode", v);
    }
    bool MaterialInstance::SetWpo(float amplitude, float frequency, float speed, uint32_t mode)
    {
        bool changed = false;
        changed |= SetWpoAmplitude(amplitude);
        changed |= SetWpoFrequency(frequency);
        changed |= SetWpoSpeed(speed);
        changed |= SetWpoMode(mode);
        return changed;
    }

    // normalScale is packed into the legacy MaterialGpuData factors matrix
    // (see Material::ToFactors) and is not a top-level scalar in any byte-address
    // shader layout, so it has no m_paramOverrides key.
    bool MaterialInstance::SetNormalScale(float v)
    {
        if (m_normalScaleOverride.has_value() && *m_normalScaleOverride == v)
            return false;
        m_normalScaleOverride = v;
        dirty = true;
        return true;
    }
    // RenderType / TextureMask drive render-path selection and aren't byte-buffer scalars.
    void MaterialInstance::SetRenderType(RenderType type)
    {
        m_renderTypeOverride = type;
        m_paramOverrides["alphaCutoff"] = (type == RenderType::AlphaCut) ? GetAlphaCutoff() : 0.0f;
        dirty = true;
    }
    void MaterialInstance::SetTextureMask(uint32_t mask)
    {
        m_textureMaskOverride = mask;
        dirty = true;
    }

    void MaterialInstance::SetOpenPBR(bool enabled)
    {
        m_openpbr = enabled;
        dirty = true;
    }

    void MaterialInstance::SetOpenPBRMaterialSource(std::shared_ptr<const OpenPBRMaterialSource> source)
    {
        for (const OpenPBRInput &input : GetOpenPBRSource(*this).layout.inputs)
            m_paramOverrides.erase(input.identity);

        m_openpbrSource = std::move(source);
        m_openpbr = true;
        dirty = true;
    }

    void MaterialInstance::SetTexture(TextureType slot, ResourceHandle<Image> img)
    {
        int idx = static_cast<int>(slot);
        if (idx < 0 || idx >= 5)
            return;
        m_textureOverrides[idx] = img;
        m_hasTextureOverride[idx] = true;
        dirty = true;
    }

    void MaterialInstance::ClearBaseColorOverride()
    {
        ClearScalarOverride(m_baseColorOverride, "baseColorFactor");
    }
    void MaterialInstance::ClearMetallicOverride()
    {
        ClearScalarOverride(m_metallicOverride, "metallic");
    }
    void MaterialInstance::ClearRoughnessOverride()
    {
        ClearScalarOverride(m_roughnessOverride, "roughness");
    }

    void MaterialInstance::ClearTextureOverride(TextureType slot)
    {
        int idx = static_cast<int>(slot);
        m_textureOverrides[idx] = ResourceHandle<Image>();
        m_hasTextureOverride[idx] = false;
        dirty = true;
    }

    bool MaterialInstance::HasOverrides() const
    {
        if (m_baseColorOverride || m_metallicOverride || m_roughnessOverride ||
            m_alphaCutoffOverride || m_emissiveOverride || m_occlusionStrengthOverride ||
            m_normalScaleOverride || m_transmissionFactorOverride || m_thicknessFactorOverride ||
            m_attenuationDistanceOverride || m_iorOverride || m_attenuationColorOverride ||
            m_displacementScaleOverride || m_wpoAmplitudeOverride || m_wpoFrequencyOverride ||
            m_wpoSpeedOverride || m_wpoModeOverride || m_renderTypeOverride || m_textureMaskOverride)
            return true;

        for (int i = 0; i < 5; i++)
        {
            if (m_hasTextureOverride[i])
                return true;
        }

        return false;
    }

    Material MaterialInstance::Resolve() const
    {
        Material resolved = *m_parent;

        if (m_baseColorOverride)
            resolved.baseColorFactor = *m_baseColorOverride;
        if (m_metallicOverride)
            resolved.metallic = *m_metallicOverride;
        if (m_roughnessOverride)
            resolved.roughness = *m_roughnessOverride;
        if (m_alphaCutoffOverride)
            resolved.alphaCutoff = *m_alphaCutoffOverride;
        if (m_emissiveOverride)
            resolved.emissiveFactor = *m_emissiveOverride;
        if (m_occlusionStrengthOverride)
            resolved.occlusionStrength = *m_occlusionStrengthOverride;
        if (m_normalScaleOverride)
            resolved.normalScale = *m_normalScaleOverride;
        if (m_transmissionFactorOverride)
            resolved.transmissionFactor = *m_transmissionFactorOverride;
        if (m_thicknessFactorOverride)
            resolved.thicknessFactor = *m_thicknessFactorOverride;
        if (m_attenuationDistanceOverride)
            resolved.attenuationDistance = *m_attenuationDistanceOverride;
        if (m_iorOverride)
            resolved.ior = *m_iorOverride;
        if (m_attenuationColorOverride)
            resolved.attenuationColor = *m_attenuationColorOverride;
        if (m_displacementScaleOverride)
            resolved.displacementScale = *m_displacementScaleOverride;
        if (m_wpoAmplitudeOverride)
            resolved.wpoAmplitude = *m_wpoAmplitudeOverride;
        if (m_wpoFrequencyOverride)
            resolved.wpoFrequency = *m_wpoFrequencyOverride;
        if (m_wpoSpeedOverride)
            resolved.wpoSpeed = *m_wpoSpeedOverride;
        if (m_wpoModeOverride)
            resolved.wpoMode = *m_wpoModeOverride;
        if (m_renderTypeOverride)
            resolved.renderType = *m_renderTypeOverride;
        if (m_textureMaskOverride)
            resolved.textureMask = *m_textureMaskOverride;

        for (int i = 0; i < 5; i++)
        {
            if (m_hasTextureOverride[i])
                resolved.textures[i] = m_textureOverrides[i];
        }

        return resolved;
    }

    MaterialGpuData MaterialInstance::BuildGpuData() const
    {
        MaterialGpuData data{};
        data.baseColorFactor = GetBaseColorFactor();
        data.emissiveTransmission = vec4(GetEmissiveFactor(), GetTransmissionFactor());
        float effectiveAlphaCutoff = (GetRenderType() == RenderType::AlphaCut) ? GetAlphaCutoff() : 0.0f;
        data.pbrParams = vec4(GetMetallic(), GetRoughness(), effectiveAlphaCutoff, GetOcclusionStrength());
        data.transmissionVolume = vec4(GetThicknessFactor(), GetAttenuationDistance(), GetIor(), 0.f);
        data.attenuationColor = vec4(GetAttenuationColor(), m_parent->nightEmissive);
        if (GetOpenPBR() && m_openpbrSource)
            data.shadowTransmittance = vec4(OpenPBRShadowTransmittance(*this), GetDisplacementScale());
        else
        {
            data.shadowTransmittance = LegacyShadowTransmittance(GetBaseColorFactor(), GetMetallic(), GetTransmissionFactor());
            data.shadowTransmittance.w = GetDisplacementScale();
        }

        return data;
    }

    Image *MaterialInstance::GetTexture(int slot) const
    {
        if (slot < 0 || slot >= 5)
            return nullptr;
        if (m_hasTextureOverride[slot])
            return m_textureOverrides[slot].get();
        return m_parent->textures[slot].get();
    }

    void MaterialInstance::ApplyDiffFromResolved(const Material &resolved)
    {
        // Imported instances may already hold OpenPBR mirrors before saved legacy fields are restored.
        if (resolved.baseColorFactor != GetBaseColorFactor())
            SetBaseColorFactor(resolved.baseColorFactor);
        if (resolved.metallic != GetMetallic())
            SetMetallic(resolved.metallic);
        if (resolved.roughness != GetRoughness())
            SetRoughness(resolved.roughness);
        if (resolved.alphaCutoff != GetAlphaCutoff())
            SetAlphaCutoff(resolved.alphaCutoff);
        if (resolved.emissiveFactor != GetEmissiveFactor())
            SetEmissiveFactor(resolved.emissiveFactor);
        if (resolved.occlusionStrength != GetOcclusionStrength())
            SetOcclusionStrength(resolved.occlusionStrength);
        if (resolved.normalScale != GetNormalScale())
            SetNormalScale(resolved.normalScale);
        if (resolved.transmissionFactor != GetTransmissionFactor())
            SetTransmissionFactor(resolved.transmissionFactor);
        if (resolved.thicknessFactor != GetThicknessFactor())
            SetThicknessFactor(resolved.thicknessFactor);
        if (resolved.attenuationDistance != GetAttenuationDistance())
            SetAttenuationDistance(resolved.attenuationDistance);
        if (resolved.ior != GetIor())
            SetIor(resolved.ior);
        if (resolved.attenuationColor != GetAttenuationColor())
            SetAttenuationColor(resolved.attenuationColor);
        if (resolved.displacementScale != GetDisplacementScale())
            SetDisplacementScale(resolved.displacementScale);
        if (resolved.wpoAmplitude != GetWpoAmplitude())
            SetWpoAmplitude(resolved.wpoAmplitude);
        if (resolved.wpoFrequency != GetWpoFrequency())
            SetWpoFrequency(resolved.wpoFrequency);
        if (resolved.wpoSpeed != GetWpoSpeed())
            SetWpoSpeed(resolved.wpoSpeed);
        if (resolved.wpoMode != GetWpoMode())
            SetWpoMode(resolved.wpoMode);
        if (resolved.renderType != GetRenderType())
            SetRenderType(resolved.renderType);
        if (resolved.textureMask != GetTextureMask())
            SetTextureMask(resolved.textureMask);

        for (int i = 0; i < 5; i++)
        {
            if (resolved.textures[i].get() != GetTexture(i))
                SetTexture(static_cast<TextureType>(i), resolved.textures[i]);
        }
    }

    void MaterialInstance::SetParam(const std::string &name, const MaterialParamValue &value)
    {
        m_paramOverrides[name] = value;
        SetOptionalForParamKey(name, value);
        dirty = true;
    }

    void MaterialInstance::ClearParam(const std::string &name)
    {
        m_paramOverrides.erase(name);
        ResetOptionalForParamKey(name);
        dirty = true;
    }

    bool MaterialInstance::HasParamOverride(const std::string &name) const
    {
        return m_paramOverrides.contains(name);
    }

    MaterialParamValue MaterialInstance::GetParam(const std::string &name) const
    {
        auto it = m_paramOverrides.find(name);
        if (it != m_paramOverrides.end())
            return it->second;

        auto pit = m_parent->params.find(name);
        if (pit != m_parent->params.end())
            return pit->second;

        return float(0.f);
    }

    void MaterialInstance::SetNamedTexture(const std::string &name, ResourceHandle<Image> img)
    {
        m_namedTextureOverrides[name] = img;
        dirty = true;
    }

    void MaterialInstance::ClearNamedTexture(const std::string &name)
    {
        m_namedTextureOverrides.erase(name);
        dirty = true;
    }

    Image *MaterialInstance::GetNamedTexture(const std::string &name) const
    {
        auto it = m_namedTextureOverrides.find(name);
        if (it != m_namedTextureOverrides.end() && it->second)
            return it->second.get();

        auto pit = m_parent->namedTextures.find(name);
        if (pit != m_parent->namedTextures.end() && pit->second)
            return pit->second.get();

        return nullptr;
    }

    std::vector<uint8_t> MaterialInstance::BuildByteAddressData(
        const std::vector<StructMemberInfo> &layout,
        const std::vector<MaterialTextureSlot> &textureSlots,
        uint32_t totalByteSize) const
    {
        std::vector<uint8_t> buffer = m_parent->BuildByteAddressData(layout, textureSlots, totalByteSize);
        if (buffer.empty())
            return buffer;

        // Override scalar params
        for (const auto &member : layout)
        {
            auto it = m_paramOverrides.find(member.name);
            if (it != m_paramOverrides.end())
                WriteParamValue(buffer, member.offset, it->second);
        }
        WriteEffectiveAlphaCutoff(buffer, layout, GetRenderType(), GetAlphaCutoff());
        WriteDisplacementScale(buffer, layout, GetDisplacementScale());

        // Override named texture bindless indices from instance's namedTextureIndices
        for (const auto &slot : textureSlots)
        {
            if (slot.byteOffset == 0xFFFFFFFF)
                continue;
            auto it = namedTextureIndices.find(slot.bindingName);
            if (it != namedTextureIndices.end() && slot.byteOffset + sizeof(uint32_t) <= buffer.size())
                memcpy(buffer.data() + slot.byteOffset, &it->second, sizeof(uint32_t));
        }

        return buffer;
    }

    std::vector<uint8_t> Material::BuildByteAddressData(
        const std::vector<StructMemberInfo> &layout,
        const std::vector<MaterialTextureSlot> &textureSlots,
        uint32_t totalByteSize) const
    {
        if (layout.empty())
            return {};

        uint32_t totalSize = totalByteSize;
        if (totalSize == 0)
        {
            for (const auto &member : layout)
                totalSize = std::max(totalSize, member.offset + member.size);
        }
        totalSize = (totalSize + 3u) & ~3u;

        std::vector<uint8_t> buffer(totalSize, 0);

        for (const auto &member : layout)
        {
            auto it = params.find(member.name);
            if (it != params.end())
            {
                WriteParamValue(buffer, member.offset, it->second);
            }
        }
        WriteEffectiveAlphaCutoff(buffer, layout, renderType, alphaCutoff);
        WriteDisplacementScale(buffer, layout, displacementScale);

        // Write named texture bindless indices
        for (const auto &slot : textureSlots)
        {
            if (slot.byteOffset == 0xFFFFFFFF)
                continue;
            auto it = namedTextureIndices.find(slot.bindingName);
            uint32_t idx = (it != namedTextureIndices.end()) ? it->second : 0xFFFFFFFF;
            if (slot.byteOffset + sizeof(uint32_t) <= buffer.size())
                memcpy(buffer.data() + slot.byteOffset, &idx, sizeof(uint32_t));
        }

        return buffer;
    }

} // namespace pe
