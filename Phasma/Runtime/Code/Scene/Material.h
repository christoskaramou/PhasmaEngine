#pragma once

#include "Scene/MaterialReflection.h"

namespace pe
{
    class Image;
    class Sampler;
    class PassInfoAsset;
    struct StructMemberInfo;
    struct OpenPBRMaterialSource;

    // GPU-side material data — uploaded to a StructuredBuffer for shader access.
    // Must match the HLSL MaterialGpuData struct in Structures.hlsl exactly.
    struct MaterialGpuData
    {
        vec4 baseColorFactor;      // rgba
        vec4 emissiveTransmission; // xyz = emissive, w = transmissionFactor
        vec4 pbrParams;            // x = metallic, y = roughness, z = alphaCutoff, w = occlusionStrength
        vec4 transmissionVolume;   // x = thicknessFactor, y = attenuationDistance, z = ior, w = raw uint OpenPBR module index (runtime byte record only)
        vec4 attenuationColor;     // xyz = attenuationColor, w = nightEmissive
        vec4 shadowTransmittance;  // xyz = light a sun shadow keeps through one surface of a Transmission mesh, w = displacementScale
    };

    // Identifies which VS/PS shaders a material uses per render pass.
    // nullptr in Material::shaderAsset means StandardPBR (existing GBufferVS/GBufferPS).
    // Future custom materials will set this to a non-default ShaderAsset.
    struct ShaderAsset
    {
        std::string name;
        // Per-pass shader file paths (relative to Assets/Shaders/).
        // Empty string = use the pass's default shader for that stage.
        std::string gBufferVS;
        std::string gBufferPS;
        std::string depthVS;
        std::string depthPS;
    };

    // Variant type for shader-driven material parameters
    using MaterialParamValue = std::variant<float, vec2, vec3, vec4, int32_t, uint32_t>;

    // Shader fields exclude the SIMD padding of an aligned vec3.
    inline uint32_t GetParamValueSize(const MaterialParamValue &v)
    {
        return std::visit([](const auto &val) -> uint32_t
                          {
                              if constexpr (std::is_same_v<std::decay_t<decltype(val)>, vec3>)
                                  return 3u * sizeof(float);
                              else
                                  return sizeof(val); },
                          v);
    }

    // Write a MaterialParamValue into a byte buffer at the given offset
    inline void WriteParamValue(std::vector<uint8_t> &buffer, uint32_t offset, const MaterialParamValue &v)
    {
        const uint32_t size = GetParamValueSize(v);
        if (offset > buffer.size() || size > buffer.size() - offset)
            return;
        std::visit([&](const auto &val)
                   { memcpy(buffer.data() + offset, &val, size); },
                   v);
    }

    // First-class material asset. Stores named PBR parameters and texture slots.
    // Multiple meshes can reference the same Material for sharing.
    // Use MaterialInstance for per-mesh overrides of a shared parent.
    class Material
    {
    public:
        Material();
        ~Material() = default;

        // --- PBR parameters ---
        vec4 baseColorFactor = vec4(1.f);
        vec3 emissiveFactor = vec3(0.f);
        float metallic = 0.f;
        float roughness = 1.f;
        float alphaCutoff = 0.5f;
        float occlusionStrength = 1.f;
        float normalScale = 1.f;
        float transmissionFactor = 0.f;

        // --- Transmission / volume ---
        float thicknessFactor = 0.f;
        float attenuationDistance = std::numeric_limits<float>::infinity();
        float ior = 1.5f;
        vec3 attenuationColor = vec3(1.f);

        // Opaque-only: when > 0, emissive shows only where direct lighting is
        // dim (city lights fading across a planet's day side).
        float nightEmissive = 0.f;

        // Micro-polygon heightmap displacement amplitude (world/object scale). 0 = disabled.
        float displacementScale = 0.f;

        // World-Position-Offset (WPO) vertex animation parameters.
        float wpoAmplitude = 0.0f; // max world-space offset in metres; <= 0 = disabled
        float wpoFrequency = 2.0f; // spatial frequency
        float wpoSpeed = 1.5f;     // temporal speed
        uint32_t wpoMode = 0u;     // 0 = None, 1 = FoliageWind

        // --- Render state ---
        RenderType renderType = RenderType::Opaque;
        bool doubleSided = false;
        // false: its meshes stay out of the shadow maps (editorFlags bit 0x100, ShadowsVS). Runtime only, not saved.
        bool castShadows = true;
        // true: the cutaway opens its meshes (editorFlags bit 0x200, Common/Cutaway.hlsl). Runtime only, not saved.
        bool cutaway = false;

        // Terrain surface: routes draws to the dedicated triplanar-splat GBuffer pipeline
        // (editorFlags bit 0x10, TerrainGBufferPS).
        bool terrain = false;

        // --- Textures ---
        ResourceHandle<Image> textures[5];
        Sampler *samplers[5]{nullptr};
        uint32_t textureMask = 0;

        // --- Identity ---
        std::string name;
        std::filesystem::path filePath; // .mat file path if saved

        // Imported document shared by instances; per-instance edits stay on MaterialInstance.
        std::shared_ptr<const OpenPBRMaterialSource> openpbrSource;

        // --- Legacy serialization bridge ---
        // Pack parameters into the materialFactors[2] mat4 layout for scene file persistence.
        void PackLegacyFactors(mat4 factors[2]) const;

        // --- Deduplication ---
        // Compute a hash for dedup (based on params, textures, render type).
        size_t ComputeHash() const;

        // Value equality for dedup (all params, textures, render type).
        bool Equals(const Material &other) const;

        // Unpack legacy materialFactors into named fields.
        void UnpackLegacyFactors(const mat4 factors[2], uint32_t mask);

        // Build GPU-side material data for the material table.
        MaterialGpuData BuildGpuData() const;

        // GPU material table index (assigned by Scene::CreateMaterialTable).
        uint32_t gpuIndex = 0xFFFFFFFF;

        // Dirty flag — set when scalar/texture parameters change via UI.
        // Scene::UpdateDirtyMaterials() uses this for incremental GPU updates.
        bool dirty = false;

        // Shader override — nullptr means StandardPBR (pass uses its default VS/PS).
        ShaderAsset *shaderAsset = nullptr;

        // --- Shader-driven material (used when passInfoAsset is set) ---
        ResourceHandle<PassInfoAsset> passInfoAsset; // replaces shaderAsset for new materials

        // Key-value parameter storage — keys match reflected struct member names
        std::unordered_map<std::string, MaterialParamValue> params;

        // Texture assignments by binding name (e.g. "pe_tex_baseColor")
        std::unordered_map<std::string, ResourceHandle<Image>> namedTextures;

        // Bindless image view indices for named textures (populated by UpdateImageViews)
        std::unordered_map<std::string, uint32_t> namedTextureIndices;

        // Populate params map from legacy PBR fields.
        // Call after loading a material to bridge legacy fields to the shader-driven system.
        void SyncParamsFromLegacy();

        // Write params map back to legacy PBR fields.
        // Call after the material editor changes params so legacy consumers stay in sync.
        void SyncLegacyFromParams();

        // Build raw byte buffer for ByteAddressBuffer upload.
        // totalByteSize: if non-zero, overrides the computed buffer size (use raw struct size).
        std::vector<uint8_t> BuildByteAddressData(
            const std::vector<StructMemberInfo> &layout,
            const std::vector<MaterialTextureSlot> &textureSlots = {},
            uint32_t totalByteSize = 0) const;

        // Total byte size of this material's GPU data (from reflected struct size)
        uint32_t gpuByteSize = 0;

        // Byte offset in the scene's ByteAddressBuffer (assigned by scene)
        uint32_t gpuByteOffset = 0xFFFFFFFF;

        // Cached reflected layout — populated by CreateMaterialTable or MaterialEditorWidget
        MaterialLayout cachedLayout;
    };

    // Per-mesh overrides of a shared parent Material.
    // Only overridden fields are stored; everything else falls through to parent.
    class MaterialInstance
    {
    public:
        explicit MaterialInstance(Material *parent);
        ~MaterialInstance() = default;

        Material *GetParent() const { return m_parent; }

        // Override setters — return true when the stored value actually changed.
        bool SetBaseColorFactor(const vec4 &v);
        bool SetMetallic(float v);
        bool SetRoughness(float v);
        bool SetAlphaCutoff(float v);
        bool SetEmissiveFactor(const vec3 &v);
        bool SetOcclusionStrength(float v);
        bool SetNormalScale(float v);
        bool SetTransmissionFactor(float v);
        bool SetThicknessFactor(float v);
        bool SetAttenuationDistance(float v);
        bool SetIor(float v);
        bool SetAttenuationColor(const vec3 &v);
        bool SetDisplacementScale(float v);
        bool SetWpoAmplitude(float v);
        bool SetWpoFrequency(float v);
        bool SetWpoSpeed(float v);
        bool SetWpoMode(uint32_t v);
        bool SetWpo(float amplitude, float frequency, float speed, uint32_t mode);
        void SetRenderType(RenderType type);
        void SetTexture(TextureType slot, ResourceHandle<Image> img);
        void SetTextureMask(uint32_t mask);

        // Toggle shading without replacing the assigned source or its overrides.
        void SetOpenPBR(bool enabled);
        bool GetOpenPBR() const { return m_openpbr; }
        void SetOpenPBRMaterialSource(std::shared_ptr<const OpenPBRMaterialSource> source);
        const std::shared_ptr<const OpenPBRMaterialSource> &GetOpenPBRMaterialSource() const { return m_openpbrSource; }

        // Clear a specific override so it falls through to parent
        void ClearBaseColorOverride();
        void ClearMetallicOverride();
        void ClearRoughnessOverride();
        void ClearTextureOverride(TextureType slot);

        // Scalar getters — return override if set, otherwise fall through to parent (no Material copy)
        RenderType GetRenderType() const { return m_renderTypeOverride.value_or(m_parent->renderType); }
        float GetAlphaCutoff() const { return m_alphaCutoffOverride.value_or(m_parent->alphaCutoff); }
        vec4 GetBaseColorFactor() const { return m_baseColorOverride.value_or(m_parent->baseColorFactor); }
        float GetMetallic() const { return m_metallicOverride.value_or(m_parent->metallic); }
        float GetRoughness() const { return m_roughnessOverride.value_or(m_parent->roughness); }
        vec3 GetEmissiveFactor() const { return m_emissiveOverride.value_or(m_parent->emissiveFactor); }
        float GetOcclusionStrength() const { return m_occlusionStrengthOverride.value_or(m_parent->occlusionStrength); }
        float GetNormalScale() const { return m_normalScaleOverride.value_or(m_parent->normalScale); }
        float GetTransmissionFactor() const { return m_transmissionFactorOverride.value_or(m_parent->transmissionFactor); }
        float GetThicknessFactor() const { return m_thicknessFactorOverride.value_or(m_parent->thicknessFactor); }
        float GetAttenuationDistance() const { return m_attenuationDistanceOverride.value_or(m_parent->attenuationDistance); }
        float GetIor() const { return m_iorOverride.value_or(m_parent->ior); }
        vec3 GetAttenuationColor() const { return m_attenuationColorOverride.value_or(m_parent->attenuationColor); }
        float GetDisplacementScale() const { return m_displacementScaleOverride.value_or(m_parent->displacementScale); }
        float GetWpoAmplitude() const { return m_wpoAmplitudeOverride.value_or(m_parent->wpoAmplitude); }
        float GetWpoFrequency() const { return m_wpoFrequencyOverride.value_or(m_parent->wpoFrequency); }
        float GetWpoSpeed() const { return m_wpoSpeedOverride.value_or(m_parent->wpoSpeed); }
        uint32_t GetWpoMode() const { return m_wpoModeOverride.value_or(m_parent->wpoMode); }
        uint32_t GetTextureMask() const { return m_textureMaskOverride.value_or(m_parent->textureMask); }

        // Build GPU data without a full Material copy
        MaterialGpuData BuildGpuData() const;

        // Get texture for a slot (override or parent), without copying
        Image *GetTexture(int slot) const;

        // Check if any overrides exist
        bool HasOverrides() const;

        // Restore resolved values against the current instance, including pre-existing overrides.
        void ApplyDiffFromResolved(const Material &resolved);

        // Resolve: build a complete Material by merging parent + overrides.
        // The result is a temporary — caller should not store it long-term.
        Material Resolve() const;

        // --- Key-value param overrides (for shader-driven materials) ---
        void SetParam(const std::string &name, const MaterialParamValue &value);
        void ClearParam(const std::string &name);
        bool HasParamOverride(const std::string &name) const;
        MaterialParamValue GetParam(const std::string &name) const;

        void SetNamedTexture(const std::string &name, ResourceHandle<Image> img);
        void ClearNamedTexture(const std::string &name);
        Image *GetNamedTexture(const std::string &name) const;

        std::vector<uint8_t> BuildByteAddressData(
            const std::vector<StructMemberInfo> &layout,
            const std::vector<MaterialTextureSlot> &textureSlots = {},
            uint32_t totalByteSize = 0) const;

        // Check if any named texture overrides exist
        bool HasNamedTextureOverrides() const { return !m_namedTextureOverrides.empty(); }

        // Access named texture overrides (for UpdateImageViews)
        const std::unordered_map<std::string, ResourceHandle<Image>> &GetNamedTextureOverrides() const { return m_namedTextureOverrides; }

        // GPU byte offset in the scene's ByteAddressBuffer (per-instance, separate from parent)
        uint32_t gpuByteOffset = 0xFFFFFFFF;
        uint32_t gpuByteSize = 0;

        uint32_t gpuOpenPBRModule = UINT32_MAX; // module whose immutable layout owns the uploaded record

        // Dirty flag for incremental GPU updates
        bool dirty = false;

        // Bindless image view indices for instance texture overrides (populated by UpdateImageViews)
        std::unordered_map<std::string, uint32_t> namedTextureIndices;

    private:
        // Centralized dual-write: keeps the legacy std::optional override and the
        // shader-driven m_paramOverrides map in sync, and flips dirty in one place.
        // Returns false when the override already holds an equal value (no dirty).
        template <typename T, typename U>
        bool SetScalarOverride(std::optional<T> &opt, const std::string &paramKey, const U &value);
        template <typename T>
        void ClearScalarOverride(std::optional<T> &opt, const std::string &paramKey);
        // Resets the legacy optional that mirrors paramKey, if any. Called from
        // ClearParam so the byte-address reset path also drops the legacy override.
        void ResetOptionalForParamKey(const std::string &paramKey);
        // Mirror of ResetOptionalForParamKey for SetParam: writes the variant value
        // into the matching legacy optional when the type matches the expected one.
        void SetOptionalForParamKey(const std::string &paramKey, const MaterialParamValue &value);

        Material *m_parent;

        std::optional<vec4> m_baseColorOverride;
        std::optional<float> m_metallicOverride;
        std::optional<float> m_roughnessOverride;
        std::optional<float> m_alphaCutoffOverride;
        std::optional<vec3> m_emissiveOverride;
        std::optional<float> m_occlusionStrengthOverride;
        std::optional<float> m_normalScaleOverride;
        std::optional<float> m_transmissionFactorOverride;
        std::optional<float> m_thicknessFactorOverride;
        std::optional<float> m_attenuationDistanceOverride;
        std::optional<float> m_iorOverride;
        std::optional<vec3> m_attenuationColorOverride;
        std::optional<float> m_displacementScaleOverride;
        std::optional<float> m_wpoAmplitudeOverride;
        std::optional<float> m_wpoFrequencyOverride;
        std::optional<float> m_wpoSpeedOverride;
        std::optional<uint32_t> m_wpoModeOverride;
        std::optional<RenderType> m_renderTypeOverride;
        std::optional<uint32_t> m_textureMaskOverride;
        bool m_openpbr = false;
        std::shared_ptr<const OpenPBRMaterialSource> m_openpbrSource;

        ResourceHandle<Image> m_textureOverrides[5];
        bool m_hasTextureOverride[5] = {};

        // Key-value overrides (for shader-driven materials)
        std::unordered_map<std::string, MaterialParamValue> m_paramOverrides;
        std::unordered_map<std::string, ResourceHandle<Image>> m_namedTextureOverrides;
    };
} // namespace pe
