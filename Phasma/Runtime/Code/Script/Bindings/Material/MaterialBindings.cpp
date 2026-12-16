#include "Script/Bindings/Material/MaterialBindings.h"
#include "Script/ScriptSystem.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "Render/SceneRendererHost.h"
#include "Scene/Material.h"
#include "Scene/OpenPBRMaterial.h"
#include "Scene/ModelAsset.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Scene/SceneNode.h"
#include "Scene/SceneNodeHandle.h"
#include <climits>
#include <cmath>

namespace pe
{
    static MaterialParamValue OpenPBRLuaValue(const OpenPBRInput &input,
                                              const sol::object &value,
                                              sol::state_view lua)
    {
        const bool number = value.get_type() == sol::type::number;
        if (input.type == "float" && number)
            return value.as<float>();
        if (input.type == "float2" && value.is<vec2>())
            return value.as<vec2>();
        if (input.type == "float3" && value.is<vec3>())
            return value.as<vec3>();
        if (input.type == "float4" && value.is<vec4>())
            return value.as<vec4>();
        if (input.type == "bool" && value.get_type() == sol::type::boolean)
            return value.as<bool>() ? 1u : 0u;

        if ((input.type == "int" || input.type == "uint") && number)
        {
            const double integer = value.as<double>();
            const double minimum = input.type == "int" ? double(INT32_MIN) : 0.0;
            const double maximum = input.type == "int" ? double(INT32_MAX) : double(UINT32_MAX);
            const bool exact = std::isfinite(integer) && std::floor(integer) == integer;
            const bool inRange = integer >= minimum && integer <= maximum;
            if (exact && inRange)
            {
                if (input.type == "int")
                    return static_cast<int32_t>(integer);

                return static_cast<uint32_t>(integer);
            }
        }

        const std::string expected = input.type.starts_with("float") && input.type.size() == 6
                                         ? "vec" + input.type.substr(5)
                                     : input.type == "bool"  ? "boolean"
                                     : input.type == "float" ? "number"
                                                             : "integer";
        luaL_error(lua, "material.set_openpbr: '%s' expects %s", input.identity.c_str(), expected.c_str());
        return 0.0f;
    }

    static const std::unordered_map<std::string_view, TextureType> s_texSlots = {
        {"base_color", TextureType::BaseColor},
        {"basecolor", TextureType::BaseColor},
        {"albedo", TextureType::BaseColor},
        {"diffuse", TextureType::BaseColor},
        {"metallic_roughness", TextureType::MetallicRoughness},
        {"metallicRoughness", TextureType::MetallicRoughness},
        {"roughness", TextureType::MetallicRoughness},
        {"normal", TextureType::Normal},
        {"occlusion", TextureType::Occlusion},
        {"ao", TextureType::Occlusion},
        {"emissive", TextureType::Emissive}};

    static Scene *GetScene()
    {
        return GetActiveScene();
    }

    static int ResolveMeshIdx(Scene *s, const SceneNodeHandle &h, int slot = 0);

    static std::filesystem::path U8Path(const std::string &utf8)
    {
        return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
    }

    static std::filesystem::path ResolveTexturePath(const std::string &path)
    {
        std::filesystem::path p = U8Path(path);
        if (p.is_absolute())
            return p;

        const std::filesystem::path assets = U8Path(Path::Assets);
        std::array<std::filesystem::path, 4> candidates = {
            assets / p,
            assets / "Textures" / p,
            assets / "Objects" / p,
            p};

        for (const auto &candidate : candidates)
        {
            if (AssetFileExists(candidate))
                return candidate;
        }

        return candidates[0];
    }

    static ResourceHandle<Image> LoadTextureForLua(const std::string &path)
    {
        const std::filesystem::path resolvedPath = ResolveTexturePath(path);

        // Cache fast-path: a resident texture must not pay the submit+wait
        // below — that full main-queue sync cost 5-12ms per set_texture call
        // under FIFO backpressure
        std::error_code ec;
        std::filesystem::path normalized = std::filesystem::weakly_canonical(resolvedPath, ec);
        if (ec)
            normalized = resolvedPath;
        const auto normalizedU8 = normalized.u8string();
        const std::string normalizedStr(normalizedU8.begin(), normalizedU8.end());
        if (ResourceHandle<Image> cached = ResourceManager::Get().Find<Image>(normalizedStr))
            return cached;

        Queue *queue = RHII.GetMainQueue();
        if (!queue)
            return ResourceHandle<Image>();

        if (!AssetFileExists(resolvedPath))
        {
            PE_WARN("[Lua] texture file not found: %s", path.c_str());
            return ResourceHandle<Image>();
        }

        CommandBuffer *cmd = queue->AcquireCommandBuffer();
        cmd->Begin();
        ModelAsset loader;
        ResourceHandle<Image> image = loader.LoadTexture(cmd, resolvedPath);
        cmd->End();
        queue->Submit(1, &cmd, nullptr, nullptr);
        cmd->Wait();
        queue->ReturnCommandBuffer(cmd);
        return image;
    }

    static int PreloadTexturesForLua(sol::table paths)
    {
        Scene *scene = GetScene();
        Queue *queue = RHII.GetMainQueue();
        if (!scene || !queue)
            return 0;

        std::vector<std::filesystem::path> missingPaths;
        std::vector<ResourceHandle<Image>> images;
        std::unordered_set<std::string> seen;
        for (size_t i = 1; i <= paths.size(); ++i)
        {
            const auto path = paths.raw_get<sol::optional<std::string>>(i);
            if (!path)
                continue;

            const std::filesystem::path resolvedPath = ResolveTexturePath(*path);
            std::error_code ec;
            std::filesystem::path normalized = std::filesystem::weakly_canonical(resolvedPath, ec);
            if (ec)
                normalized = resolvedPath;
            const auto normalizedU8 = normalized.u8string();
            const std::string normalizedStr(normalizedU8.begin(), normalizedU8.end());
            if (!seen.insert(normalizedStr).second)
                continue;

            if (ResourceHandle<Image> cached = ResourceManager::Get().Find<Image>(normalizedStr))
                images.push_back(cached);
            else if (AssetFileExists(resolvedPath))
                missingPaths.push_back(resolvedPath);
            else
                PE_WARN("[Lua] texture file not found: %s", path->c_str());
        }

        if (!missingPaths.empty())
        {
            CommandBuffer *cmd = queue->AcquireCommandBuffer();
            cmd->Begin();
            ModelAsset loader;
            for (const auto &path : missingPaths)
            {
                if (ResourceHandle<Image> image = loader.LoadTexture(cmd, path))
                    images.push_back(image);
            }
            cmd->End();
            queue->Submit(1, &cmd, nullptr, nullptr);
            cmd->Wait();
            queue->ReturnCommandBuffer(cmd);
        }

        auto &imageStore = scene->GetImageStore();
        int added = 0;
        for (const ResourceHandle<Image> &image : images)
        {
            if (std::find_if(imageStore.begin(), imageStore.end(),
                             [&](const ResourceHandle<Image> &resident)
                             { return resident.get() == image.get(); }) != imageStore.end())
                continue;
            imageStore.push_back(image);
            ++added;
        }
        if (added > 0)
            scene->SetTexturesDirty();
        return added;
    }

    static MaterialInstance *EnsureInstance(Scene *s, Mesh &mesh)
    {
        if (mesh.materialInstance)
            return mesh.materialInstance;
        return s->CreateMaterialInstance(mesh);
    }

    static bool ApplyTexture(Scene *s, NodeId *nodeId, int meshIdx, TextureType slot, ResourceHandle<Image> image)
    {
        if (!s || !s->IsNodeAlive(nodeId) || !image || !s->IsValidMeshIndex(meshIdx))
            return false;

        Mesh &mesh = s->GetMesh(meshIdx);
        if (!mesh.material)
            return false;

        // Re-binding the identical image is a no-op: skip the instance fork
        // and the textures/material/node dirty cascade (per-spawn re-dress).
        MaterialInstance *existing = mesh.materialInstance;
        if (existing && existing->GetTexture(static_cast<int>(slot)) == image.get() &&
            (existing->GetTextureMask() & TextureBit(slot)) != 0)
            return true;

        MaterialInstance *inst = EnsureInstance(s, mesh);
        if (!inst)
            return false;

        inst->SetTexture(slot, image);
        inst->SetTextureMask(inst->GetTextureMask() | TextureBit(slot));
        if (!s->TryBindCachedTexture(meshIdx, static_cast<int>(slot), image))
            s->SetTexturesDirty();
        s->SetMaterialDirty();
        s->MarkNodeDirty(nodeId);
        return true;
    }

    static bool ClearTexture(Scene *s, NodeId *nodeId, int meshIdx, TextureType slot)
    {
        if (!s || !s->IsNodeAlive(nodeId) || !s->IsValidMeshIndex(meshIdx))
            return false;

        Mesh &mesh = s->GetMesh(meshIdx);
        if (!mesh.material)
            return false;

        MaterialInstance *inst = EnsureInstance(s, mesh);
        if (!inst)
            return false;

        ResourceHandle<Image> image = ModelAsset::DefaultTextureForSlot(slot);
        inst->SetTexture(slot, image);
        inst->SetTextureMask(inst->GetTextureMask() & ~TextureBit(slot));
        if (!s->TryBindCachedTexture(meshIdx, static_cast<int>(slot), image))
            s->SetTexturesDirty();
        s->SetMaterialDirty();
        s->MarkNodeDirty(nodeId);
        return true;
    }

    static bool SetNodeTexture(SceneNodeHandle &h, int slotIndex, const std::string &type, const std::string &path)
    {
        Scene *s = GetScene();
        auto slotIt = s_texSlots.find(std::string_view(type));
        if (!s || !h.IsValid(*s) || slotIt == s_texSlots.end())
            return false;

        ResourceHandle<Image> image = LoadTextureForLua(path);
        if (!image)
            return false;

        return ApplyTexture(s, h.nodeId, ResolveMeshIdx(s, h, slotIndex), slotIt->second, image);
    }

    static void SetNodeRenderType(Scene *s, NodeId *nodeId, int meshIdx, RenderType renderType)
    {
        if (!s || !s->IsNodeAlive(nodeId) || !s->IsValidMeshIndex(meshIdx))
            return;

        Mesh &mesh = s->GetMesh(meshIdx);
        MaterialInstance *inst = mesh.materialInstance;
        if (mesh.renderType == renderType && (!inst || inst->GetRenderType() == renderType))
            return;

        const bool routingChanged = mesh.renderType != renderType;
        mesh.renderType = renderType;
        if (mesh.material)
        {
            inst = EnsureInstance(s, mesh);
            if (inst)
                inst->SetRenderType(renderType);
        }
        if (routingChanged)
            s->SetInstancesDirty();
        s->SetMaterialDirty();
        s->MarkNodeDirty(nodeId);
    }

    static bool GetNodeDoubleSided(Scene *s, int meshIdx)
    {
        if (!s || !s->IsValidMeshIndex(meshIdx))
            return false;

        const Mesh &mesh = s->GetMeshes()[meshIdx];
        return mesh.material && mesh.material->doubleSided;
    }

    // NOTE: doubleSided lives on the SHARED Material — it drives cull / indirect-batch
    // routing, not a per-draw shader uniform, so there is no per-mesh MaterialInstance
    // fork like the vec3/vec4/float setters use. This therefore flips double-sidedness
    // for EVERY mesh that shares this material (same shared-state caveat as the
    // night_emissive setter below). Callers that need it on one mesh only must give
    // that mesh a unique material first.
    static void SetNodeDoubleSided(Scene *s, NodeId *nodeId, int meshIdx, bool doubleSided)
    {
        if (!s || !s->IsNodeAlive(nodeId) || !s->IsValidMeshIndex(meshIdx))
            return;

        Mesh &mesh = s->GetMesh(meshIdx);
        if (!mesh.material || mesh.material->doubleSided == doubleSided)
            return;

        mesh.material->doubleSided = doubleSided;
        mesh.material->dirty = true;
        s->SetInstancesDirty();
        s->SetMaterialDirty();
        s->MarkNodeDirty(nodeId);
    }

    static bool ParseRenderType(std::string_view type, RenderType &out)
    {
        if (type == "opaque")
            out = RenderType::Opaque;
        else if (type == "alpha_cut" || type == "cut" || type == "masked")
            out = RenderType::AlphaCut;
        else if (type == "alpha_blend" || type == "blend")
            out = RenderType::AlphaBlend;
        else if (type == "transmission")
            out = RenderType::Transmission;
        else if (type == "lines")
            out = RenderType::Lines;
        else if (type == "sprite_outline")
            out = RenderType::SpriteOutline;
        else if (type == "additive")
            out = RenderType::Additive;
        else if (type == "unlit_alpha")
            out = RenderType::UnlitAlpha;
        else
            return false;
        return true;
    }

    bool SetNodeRenderTypeByName(Scene *s, NodeId *nodeId, int meshIdx, std::string_view type)
    {
        RenderType rt;
        if (!s || !s->IsNodeAlive(nodeId) || meshIdx < 0 || !ParseRenderType(type, rt))
            return false;
        SetNodeRenderType(s, nodeId, meshIdx, rt);
        return true;
    }

    bool SetNodeTextureByName(Scene *s, NodeId *nodeId, int meshIdx, std::string_view type, const std::string &path)
    {
        const auto slot = s_texSlots.find(type);
        if (!s || !s->IsNodeAlive(nodeId) || !s->IsValidMeshIndex(meshIdx) || slot == s_texSlots.end() || path.empty())
            return false;
        ResourceHandle<Image> image = LoadTextureForLua(path);
        return image && ApplyTexture(s, nodeId, meshIdx, slot->second, image);
    }

    bool SetNodeDoubleSidedFlag(Scene *s, NodeId *nodeId, int meshIdx, bool doubleSided)
    {
        if (!s || !s->IsNodeAlive(nodeId) || !s->IsValidMeshIndex(meshIdx) || !s->GetMesh(meshIdx).material)
            return false;
        SetNodeDoubleSided(s, nodeId, meshIdx, doubleSided);
        return true;
    }

    // On the shared Material, as double-sidedness above: every mesh using it stops or starts casting.
    bool SetNodeCastShadows(Scene *s, NodeId *nodeId, int meshIdx, bool castShadows)
    {
        if (!s || !s->IsNodeAlive(nodeId) || !s->IsValidMeshIndex(meshIdx) || !s->GetMesh(meshIdx).material)
            return false;
        Material *material = s->GetMesh(meshIdx).material;
        if (material->castShadows == castShadows)
            return true;
        material->castShadows = castShadows;
        material->dirty = true;
        s->SetInstancesDirty();
        s->SetMaterialDirty();
        s->MarkNodeDirty(nodeId);
        return true;
    }

    bool SetNodeCutaway(Scene *s, NodeId *nodeId, bool cutaway)
    {
        if (!s || !s->IsNodeAlive(nodeId))
            return false;

        bool found = false;
        for (int meshIdx : s->GetNodeCache(nodeId).meshRefs->meshRefs)
        {
            Material *material = s->IsValidMeshIndex(meshIdx) ? s->GetMesh(meshIdx).material : nullptr;
            if (!material)
                continue;

            found = true;
            if (material->cutaway == cutaway)
                continue;

            material->cutaway = cutaway;
            material->dirty = true;
            s->SetInstancesDirty();
            s->SetMaterialDirty();
            s->MarkNodeDirty(nodeId);
        }

        for (NodeId *child : s->GetChildren(nodeId))
            found |= SetNodeCutaway(s, child, cutaway);

        return found;
    }

    bool SetNodeAlphaCutoff(Scene *s, NodeId *nodeId, int meshIdx, float cutoff)
    {
        if (!s || !s->IsNodeAlive(nodeId) || !s->IsValidMeshIndex(meshIdx) || !std::isfinite(cutoff))
            return false;
        Mesh &mesh = s->GetMesh(meshIdx);
        MaterialInstance *inst = mesh.material ? EnsureInstance(s, mesh) : nullptr;
        if (!inst)
            return false;
        if (inst->SetAlphaCutoff(cutoff))
            s->SetMaterialDirty();
        return true;
    }

    static int ResolveMeshIdx(Scene *s, const SceneNodeHandle &h, int slot)
    {
        if (!s || !h.IsValid(*s))
            return -1;
        const auto &refs = s->GetNodeCache(h.nodeId).meshRefs->meshRefs;
        if (slot < 0 || slot >= static_cast<int>(refs.size()))
            return -1;
        return refs[slot];
    }

    static struct MaterialBindings
    {
        MaterialBindings()
        {
            ScriptSystem::AddBindings([](sol::state &lua)
                                      {
                sol::table mat = lua.create_named_table("material");

                mat.set_function("openpbr_building", []
                                 {
                    const SceneRendererHost *host = GetActiveSceneRendererHost();
                    return host && host->GetOpenPBRBuildProgress().Busy(); });

                auto buildMaterialTable = [](Scene *s, int meshIdx, sol::state_view &lua) -> sol::object {
                    if (meshIdx < 0) return sol::make_object(lua, sol::nil);
                    const Mesh &mesh = s->GetMeshes()[meshIdx];
                    if (!mesh.material) return sol::make_object(lua, sol::nil);
                    // Read from instance if present, otherwise shared material
                    MaterialInstance *inst = mesh.materialInstance;
                    sol::table t = lua.create_table();
                    t["instanced"] = inst != nullptr;
                    t["base_color"] = inst ? inst->GetBaseColorFactor() : mesh.material->baseColorFactor;
                    t["emissive"] = inst ? inst->GetEmissiveFactor() : mesh.material->emissiveFactor;
                    t["transmission"] = inst ? inst->GetTransmissionFactor() : mesh.material->transmissionFactor;
                    t["metallic"] = inst ? inst->GetMetallic() : mesh.material->metallic;
                    t["roughness"] = inst ? inst->GetRoughness() : mesh.material->roughness;
                    t["alpha_cutoff"] = inst ? inst->GetAlphaCutoff() : mesh.material->alphaCutoff;
                    t["occlusion_strength"] = inst ? inst->GetOcclusionStrength() : mesh.material->occlusionStrength;
                    t["normal_scale"] = inst ? inst->GetNormalScale() : mesh.material->normalScale;
                    t["displacement_scale"] = inst ? inst->GetDisplacementScale() : mesh.material->displacementScale;
                    t["wpo_amplitude"] = inst ? inst->GetWpoAmplitude() : mesh.material->wpoAmplitude;
                    t["wpo_frequency"] = inst ? inst->GetWpoFrequency() : mesh.material->wpoFrequency;
                    t["wpo_speed"] = inst ? inst->GetWpoSpeed() : mesh.material->wpoSpeed;
                    t["wpo_mode"] = inst ? inst->GetWpoMode() : mesh.material->wpoMode;
                    t["ior"] = inst ? inst->GetIor() : mesh.material->ior;
                    t["thickness_factor"] = inst ? inst->GetThicknessFactor() : mesh.material->thicknessFactor;
                    t["attenuation_distance"] = inst ? inst->GetAttenuationDistance() : mesh.material->attenuationDistance;
                    return sol::make_object(lua, t);
                };

                mat.set_function("get", sol::overload(
                    [buildMaterialTable](SceneNodeHandle &h, sol::this_state ts) -> sol::object {
                        sol::state_view lua(ts);
                        Scene *s = GetScene();
                        return buildMaterialTable(s, ResolveMeshIdx(s, h), lua);
                    },
                    [buildMaterialTable](SceneNodeHandle &h, int slot, sol::this_state ts) -> sol::object {
                        sol::state_view lua(ts);
                        Scene *s = GetScene();
                        return buildMaterialTable(s, ResolveMeshIdx(s, h, slot), lua);
                    }));

                // Ensure per-mesh instance exists, return it
                auto ensureInstance = [](Scene *s, Mesh &mesh) -> MaterialInstance * {
                    if (mesh.materialInstance) return mesh.materialInstance;
                    return s->CreateMaterialInstance(mesh);
                };

                auto setVec4 = [ensureInstance](Scene *s, NodeId * /*nodeId*/, int meshIdx, const std::string &prop, vec4 value) {
                    if (meshIdx < 0) return;
                    Mesh &mesh = s->GetMesh(meshIdx);
                    if (!mesh.material) return;
                    MaterialInstance *inst = ensureInstance(s, mesh);
                    if (!inst) return;
                    // Color/emissive live in the material buffer — no MarkNodeDirty
                    bool changed = false;
                    if (prop == "base_color")
                        changed = inst->SetBaseColorFactor(value);
                    if (changed)
                        s->SetMaterialDirty();
                };
                auto setVec3 = [ensureInstance](Scene *s, NodeId * /*nodeId*/, int meshIdx, const std::string &prop, vec3 value) {
                    if (meshIdx < 0) return;
                    Mesh &mesh = s->GetMesh(meshIdx);
                    if (!mesh.material) return;
                    MaterialInstance *inst = ensureInstance(s, mesh);
                    if (!inst) return;
                    bool changed = false;
                    if (prop == "base_color")
                        changed = inst->SetBaseColorFactor(vec4(value, 1.f));
                    else if (prop == "emissive")
                        changed = inst->SetEmissiveFactor(value);
                    if (changed)
                        s->SetMaterialDirty();
                };
                auto setFloat = [ensureInstance](Scene *s, NodeId * /*nodeId*/, int meshIdx, const std::string &prop, float value) {
                    if (meshIdx < 0) return;
                    Mesh &mesh = s->GetMesh(meshIdx);
                    if (!mesh.material) return;
                    MaterialInstance *inst = ensureInstance(s, mesh);
                    if (!inst) return;
                    bool changed = false;
                    if (prop == "transmission")
                        changed = inst->SetTransmissionFactor(value);
                    else if (prop == "metallic")
                        changed = inst->SetMetallic(value);
                    else if (prop == "roughness")
                        changed = inst->SetRoughness(value);
                    else if (prop == "alpha_cutoff")
                        changed = inst->SetAlphaCutoff(value);
                    else if (prop == "occlusion_strength")
                        changed = inst->SetOcclusionStrength(value);
                    else if (prop == "normal_scale")
                        changed = inst->SetNormalScale(value);
                    else if (prop == "displacement_scale")
                        changed = inst->SetDisplacementScale(value);
                    else if (prop == "wpo_amplitude")
                        changed = inst->SetWpoAmplitude(value);
                    else if (prop == "wpo_frequency")
                        changed = inst->SetWpoFrequency(value);
                    else if (prop == "wpo_speed")
                        changed = inst->SetWpoSpeed(value);
                    else if (prop == "wpo_mode")
                    {
                        const uint32_t mode =
                            std::isfinite(value)
                                ? static_cast<uint32_t>(std::clamp(static_cast<double>(value),
                                                                   0.0,
                                                                   static_cast<double>(UINT32_MAX)))
                                : 0u;
                        changed = inst->SetWpoMode(mode);
                    }
                    else if (prop == "ior")
                        changed = inst->SetIor(value);
                    else if (prop == "thickness_factor")
                        changed = inst->SetThicknessFactor(value);
                    else if (prop == "attenuation_distance")
                        changed = inst->SetAttenuationDistance(value);
                    // No instance override: night emissive is a property of the material
                    // itself (a shared material is night-emissive for every user).
                    else if (prop == "night_emissive")
                    {
                        if (mesh.material->nightEmissive == value)
                            return;
                        mesh.material->nightEmissive = value;
                        changed = true;
                    }
                    else
                        return;
                    if (changed)
                        s->SetMaterialDirty();
                };

                mat.set_function("set", sol::overload(
                    [setVec4](SceneNodeHandle &h, const std::string &prop, vec4 value) {
                        Scene *s = GetScene();
                        setVec4(s, h.nodeId, ResolveMeshIdx(s, h), prop, value);
                    },
                    [setVec4](SceneNodeHandle &h, int slot, const std::string &prop, vec4 value) {
                        Scene *s = GetScene();
                        setVec4(s, h.nodeId, ResolveMeshIdx(s, h, slot), prop, value);
                    },
                    [setVec3](SceneNodeHandle &h, const std::string &prop, vec3 value) {
                        Scene *s = GetScene();
                        setVec3(s, h.nodeId, ResolveMeshIdx(s, h), prop, value);
                    },
                    [setVec3](SceneNodeHandle &h, int slot, const std::string &prop, vec3 value) {
                        Scene *s = GetScene();
                        setVec3(s, h.nodeId, ResolveMeshIdx(s, h, slot), prop, value);
                    },
                    [setFloat](SceneNodeHandle &h, const std::string &prop, float value) {
                        Scene *s = GetScene();
                        setFloat(s, h.nodeId, ResolveMeshIdx(s, h), prop, value);
                    },
                    [setFloat](SceneNodeHandle &h, int slot, const std::string &prop, float value) {
                        Scene *s = GetScene();
                        setFloat(s, h.nodeId, ResolveMeshIdx(s, h, slot), prop, value);
                    }));

                auto setWpoImpl = [ensureInstance](Scene *s,
                                                   int meshIdx,
                                                   float amplitude,
                                                   sol::optional<float> frequencyOpt,
                                                   sol::optional<float> speedOpt,
                                                   sol::optional<uint32_t> modeOpt) {
                    if (meshIdx < 0) return;
                    Mesh &mesh = s->GetMesh(meshIdx);
                    if (!mesh.material) return;
                    MaterialInstance *inst = ensureInstance(s, mesh);
                    if (!inst) return;
                    const float freq = frequencyOpt.value_or(inst->GetWpoFrequency());
                    const float speed = speedOpt.value_or(inst->GetWpoSpeed());
                    const uint32_t mode = modeOpt.value_or(std::abs(amplitude) > 1e-6f ? 1u : 0u);
                    if (inst->SetWpo(amplitude, freq, speed, mode))
                        s->SetMaterialDirty();
                };

                auto parseWpoSlot = [](sol::object obj, const char *ctx) -> int
                {
                    if (obj.get_type() != sol::type::number)
                        throw std::runtime_error(std::string(ctx) + ": expected integer slot");

                    const double slotVal = obj.as<double>();
                    if (!std::isfinite(slotVal) || std::floor(slotVal) != slotVal ||
                        slotVal < static_cast<double>(INT_MIN) || slotVal > static_cast<double>(INT_MAX))
                    {
                        throw std::runtime_error(std::string(ctx) + ": invalid integer slot");
                    }

                    return static_cast<int>(slotVal);
                };

                auto parseWpoFloat = [](sol::object obj, const char *ctx, const char *name) -> float
                {
                    if (obj.get_type() != sol::type::number)
                        throw std::runtime_error(std::string(ctx) + ": expected numeric " + name);

                    return obj.as<float>();
                };

                auto parseWpoOptFloat = [parseWpoFloat](sol::object obj, const char *ctx, const char *name)
                    -> sol::optional<float>
                {
                    if (!obj.valid() || obj.get_type() == sol::type::nil)
                        return sol::nullopt;

                    return parseWpoFloat(obj, ctx, name);
                };

                auto parseWpoOptUint = [](sol::object obj, const char *ctx, const char *name)
                    -> sol::optional<uint32_t>
                {
                    if (!obj.valid() || obj.get_type() == sol::type::nil)
                        return sol::nullopt;

                    if (obj.get_type() != sol::type::number)
                        throw std::runtime_error(std::string(ctx) + ": expected integer " + name);

                    const double val = obj.as<double>();
                    if (!std::isfinite(val) || std::floor(val) != val || val < 0.0 ||
                        val > static_cast<double>(UINT32_MAX))
                    {
                        throw std::runtime_error(std::string(ctx) + ": invalid integer " + name);
                    }

                    return static_cast<uint32_t>(val);
                };

                mat.set_function(
                    "set_wpo",
                    [setWpoImpl, parseWpoSlot, parseWpoFloat, parseWpoOptFloat, parseWpoOptUint](
                        SceneNodeHandle &h, sol::variadic_args va)
                    {
                        Scene *s = GetScene();
                        if (va.size() == 5)
                        {
                            constexpr const char *kCtx = "material.set_wpo(node, slot, amplitude, freq, speed, mode)";
                            const int slot = parseWpoSlot(va[0], kCtx);
                            const float amplitude = parseWpoFloat(va[1], kCtx, "amplitude");
                            setWpoImpl(s,
                                       ResolveMeshIdx(s, h, slot),
                                       amplitude,
                                       parseWpoOptFloat(va[2], kCtx, "freq"),
                                       parseWpoOptFloat(va[3], kCtx, "speed"),
                                       parseWpoOptUint(va[4], kCtx, "mode"));
                            return;
                        }

                        if (va.size() < 1 || va.size() > 4)
                        {
                            throw std::runtime_error(
                                "material.set_wpo expects (node, amplitude[, freq[, speed[, mode]]]) "
                                "or 6-arg legacy (node, slot, amplitude, freq, speed, mode)");
                        }

                        constexpr const char *kCtx = "material.set_wpo";
                        const float amplitude = parseWpoFloat(va[0], kCtx, "amplitude");
                        setWpoImpl(s,
                                   ResolveMeshIdx(s, h),
                                   amplitude,
                                   va.size() >= 2 ? parseWpoOptFloat(va[1], kCtx, "freq") : sol::nullopt,
                                   va.size() >= 3 ? parseWpoOptFloat(va[2], kCtx, "speed") : sol::nullopt,
                                   va.size() >= 4 ? parseWpoOptUint(va[3], kCtx, "mode") : sol::nullopt);
                    });

                mat.set_function(
                    "set_slot_wpo",
                    [setWpoImpl, parseWpoSlot, parseWpoFloat, parseWpoOptFloat, parseWpoOptUint](
                        SceneNodeHandle &h, sol::variadic_args va)
                    {
                        if (va.size() < 2 || va.size() > 5)
                        {
                            throw std::runtime_error(
                                "material.set_slot_wpo expects (node, slot, amplitude[, freq[, speed[, mode]]])");
                        }

                        constexpr const char *kCtx = "material.set_slot_wpo";
                        Scene *s = GetScene();
                        const int slot = parseWpoSlot(va[0], kCtx);
                        const float amplitude = parseWpoFloat(va[1], kCtx, "amplitude");
                        setWpoImpl(s,
                                   ResolveMeshIdx(s, h, slot),
                                   amplitude,
                                   va.size() >= 3 ? parseWpoOptFloat(va[2], kCtx, "freq") : sol::nullopt,
                                   va.size() >= 4 ? parseWpoOptFloat(va[3], kCtx, "speed") : sol::nullopt,
                                   va.size() >= 5 ? parseWpoOptUint(va[4], kCtx, "mode") : sol::nullopt);
                    });

                // OpenPBR via MaterialX (desktop, setting openpbr): a per-mesh switch to the default module, use_mtlx for a
                // .mtlx material, and inputs by qualified or bare OpenPBR name.
                auto useOpenPBR = [](Scene *s, int meshIdx, bool enabled, sol::state_view lua)
                {
                    if (meshIdx < 0)
                        return;

                    Mesh &mesh = s->GetMesh(meshIdx);
                    if (!mesh.material)
                        return;

                    const auto source = GetOpenPBRDefaultSource();
                    const bool assignedDefault = mesh.materialInstance &&
                                                 &GetOpenPBRSource(*mesh.materialInstance) == source.get();
                    std::string error;
                    const bool success = enabled && !assignedDefault
                                             ? AssignOpenPBRMaterial(*s, mesh, source, error)
                                             : SetOpenPBREnabled(*s, mesh, enabled, error);
                    if (!success)
                        luaL_error(lua, "material.use_openpbr: %s", error.c_str());
                };

                mat.set_function("use_mtlx", [](SceneNodeHandle &h,
                                                 const std::string &path,
                                                 const std::string &material,
                                                 sol::this_state ts)
                {
                    Scene *s = GetScene();
                    const int meshIdx = ResolveMeshIdx(s, h);
                    if (meshIdx < 0)
                        return;

                    Mesh &mesh = s->GetMesh(meshIdx);
                    if (!mesh.material)
                        return;

                    std::string error;
                    const auto source = LoadOpenPBRMaterial(path, material, error);
                    if (!source || !AssignOpenPBRMaterial(*s, mesh, source, error))
                        luaL_error(ts, "%s", error.c_str());
                });

                // LuaJIT propagates C++ exceptions as a generic error; preserve diagnostics with Lua errors.
                auto openpbrInput = [](const MaterialInstance &instance,
                                       sol::state_view lua,
                                       const char *fn,
                                       const std::string &name) -> const OpenPBRInput &
                {
                    const OpenPBRLayout &layout = GetOpenPBRSource(instance).layout;
                    if (!layout.valid)
                        luaL_error(lua, "material.%s: the OpenPBR layout is unavailable (see the log)", fn);

                    const OpenPBRInput *input = layout.Find(name);
                    if (!input)
                        luaL_error(lua, "material.%s: unknown OpenPBR input '%s'", fn, name.c_str());

                    return *input;
                };

                auto setOpenPBR = [ensureInstance, openpbrInput](Scene *s,
                                                               int meshIdx,
                                                               const std::string &name,
                                                               const sol::object &value,
                                                               sol::state_view lua)
                {
                    if (meshIdx < 0)
                        return;

                    Mesh &mesh = s->GetMesh(meshIdx);
                    if (!mesh.material)
                        return;

                    MaterialInstance *inst = ensureInstance(s, mesh);
                    if (!inst)
                        return;

                    const OpenPBRInput &input = openpbrInput(*inst, lua, "set_openpbr", name);
                    if (input.type == "SamplerTexture2D")
                    {
                        luaL_error(lua, "material.set_openpbr: '%s' is a texture; assigning textures from Lua is not supported yet",
                                   name.c_str());
                        return;
                    }

                    std::string error;
                    if (!SetOpenPBRInput(*s, *inst, input.identity, OpenPBRLuaValue(input, value, lua), error))
                        luaL_error(lua, "material.set_openpbr: %s", error.c_str());
                };

                auto getOpenPBR = [openpbrInput](Scene *s,
                                               int meshIdx,
                                               const std::string &name,
                                               sol::state_view lua) -> sol::object
                {
                    if (meshIdx < 0)
                        return sol::make_object(lua, sol::nil);

                    Mesh &mesh = s->GetMesh(meshIdx);
                    if (!mesh.materialInstance)
                        return sol::make_object(lua, sol::nil);

                    const OpenPBRInput &input = openpbrInput(*mesh.materialInstance, lua, "get_openpbr", name);
                    if (input.type == "SamplerTexture2D")
                    {
                        const auto &source = GetOpenPBRSource(*mesh.materialInstance);
                        return sol::make_object(lua, source.textures.at(input.identity).file);
                    }

                    const MaterialParamValue value = ResolveOpenPBRInput(*mesh.materialInstance, input);
                    if (input.type == "bool")
                        return sol::make_object(lua, std::get<uint32_t>(value) != 0u);

                    return std::visit([&](const auto &v) { return sol::make_object(lua, v); }, value);
                };

                mat.set_function("use_openpbr", sol::overload(
                    [useOpenPBR](SceneNodeHandle &h, bool enabled, sol::this_state ts)
                    {
                        Scene *s = GetScene();
                        useOpenPBR(s, ResolveMeshIdx(s, h), enabled, sol::state_view(ts));
                    },
                    [useOpenPBR](SceneNodeHandle &h, int slot, bool enabled, sol::this_state ts)
                    {
                        Scene *s = GetScene();
                        useOpenPBR(s, ResolveMeshIdx(s, h, slot), enabled, sol::state_view(ts));
                    }));

                mat.set_function("set_openpbr", sol::overload(
                    [setOpenPBR](SceneNodeHandle &h, const std::string &name, sol::object value, sol::this_state ts)
                    {
                        Scene *s = GetScene();
                        setOpenPBR(s, ResolveMeshIdx(s, h), name, value, sol::state_view(ts));
                    },
                    [setOpenPBR](SceneNodeHandle &h, int slot, const std::string &name,
                                 sol::object value, sol::this_state ts)
                    {
                        Scene *s = GetScene();
                        setOpenPBR(s, ResolveMeshIdx(s, h, slot), name, value, sol::state_view(ts));
                    }));

                mat.set_function("get_openpbr", sol::overload(
                    [getOpenPBR](SceneNodeHandle &h, const std::string &name, sol::this_state ts) -> sol::object
                    {
                        Scene *s = GetScene();
                        return getOpenPBR(s, ResolveMeshIdx(s, h), name, sol::state_view(ts));
                    },
                    [getOpenPBR](SceneNodeHandle &h, int slot, const std::string &name,
                                 sol::this_state ts) -> sol::object
                    {
                        Scene *s = GetScene();
                        return getOpenPBR(s, ResolveMeshIdx(s, h, slot), name, sol::state_view(ts));
                    }));

                // Batched emissive writes (mesh slot 0): one crossing for N nodes.
                // `t` is a flat interleaved scratch array {node, r, g, b, ...}, `count` the
                // number of node entries; stale tail beyond count*4 is ignored. Invalid
                // handles are skipped. SetMaterialDirty fires once for the whole batch.
                mat.set_function("set_emissives", [ensureInstance](sol::table t, int count) {
                    Scene *s = GetScene();
                    if (!s) return;
                    bool anyChanged = false;
                    for (int i = 0; i < count; i++)
                    {
                        int base = i * 4;
                        auto h = t.raw_get<sol::optional<SceneNodeHandle>>(base + 1);
                        auto r = t.raw_get<sol::optional<float>>(base + 2);
                        auto g = t.raw_get<sol::optional<float>>(base + 3);
                        auto b = t.raw_get<sol::optional<float>>(base + 4);
                        if (!h || !r || !g || !b)
                            continue;
                        int meshIdx = ResolveMeshIdx(s, *h, 0);
                        if (meshIdx < 0)
                            continue;
                        Mesh &mesh = s->GetMesh(meshIdx);
                        if (!mesh.material)
                            continue;
                        MaterialInstance *inst = ensureInstance(s, mesh);
                        if (inst && inst->SetEmissiveFactor(vec3(*r, *g, *b)))
                            anyChanged = true;
                    }
                    if (anyChanged)
                        s->SetMaterialDirty();
                });

                auto getRenderTypeStr = [](Scene *s, int meshIdx) -> std::string {
                    if (meshIdx < 0) return "opaque";
                    switch (s->GetMeshes()[meshIdx].renderType)
                    {
                    case RenderType::Opaque: return "opaque";
                    case RenderType::AlphaCut: return "alpha_cut";
                    case RenderType::AlphaBlend: return "alpha_blend";
                    case RenderType::Transmission: return "transmission";
                    case RenderType::Lines: return "lines";
                    case RenderType::SpriteOutline: return "sprite_outline";
                    case RenderType::Additive: return "additive";
                    case RenderType::UnlitAlpha: return "unlit_alpha";
                    default: return "opaque";
                    }
                };

                mat.set_function("get_render_type", sol::overload(
                    [getRenderTypeStr](SceneNodeHandle &h) -> std::string {
                        Scene *s = GetScene();
                        return getRenderTypeStr(s, ResolveMeshIdx(s, h));
                    },
                    [getRenderTypeStr](SceneNodeHandle &h, int slot) -> std::string {
                        Scene *s = GetScene();
                        return getRenderTypeStr(s, ResolveMeshIdx(s, h, slot));
                    }));

                auto setRenderTypeImpl = [](Scene *s, NodeId *nodeId, int meshIdx, const std::string &type) {
                    SetNodeRenderTypeByName(s, nodeId, meshIdx, type);
                };

                mat.set_function("set_render_type", sol::overload(
                    [setRenderTypeImpl](SceneNodeHandle &h, const std::string &type) {
                        Scene *s = GetScene();
                        setRenderTypeImpl(s, h.nodeId, ResolveMeshIdx(s, h), type);
                    },
                    [setRenderTypeImpl](SceneNodeHandle &h, int slot, const std::string &type) {
                        Scene *s = GetScene();
                        setRenderTypeImpl(s, h.nodeId, ResolveMeshIdx(s, h, slot), type);
                    }));

                auto getDoubleSided = [](Scene *s, int meshIdx) -> bool {
                    return GetNodeDoubleSided(s, meshIdx);
                };

                mat.set_function("is_double_sided", sol::overload(
                    [getDoubleSided](SceneNodeHandle &h) -> bool {
                        Scene *s = GetScene();
                        return getDoubleSided(s, ResolveMeshIdx(s, h));
                    },
                    [getDoubleSided](SceneNodeHandle &h, int slot) -> bool {
                        Scene *s = GetScene();
                        return getDoubleSided(s, ResolveMeshIdx(s, h, slot));
                    }));

                auto setDoubleSided = [](Scene *s, NodeId *nodeId, int meshIdx, bool doubleSided) {
                    SetNodeDoubleSided(s, nodeId, meshIdx, doubleSided);
                };

                mat.set_function("set_double_sided", sol::overload(
                    [setDoubleSided](SceneNodeHandle &h, bool doubleSided) {
                        Scene *s = GetScene();
                        setDoubleSided(s, h.nodeId, ResolveMeshIdx(s, h), doubleSided);
                    },
                    [setDoubleSided](SceneNodeHandle &h, int slot, bool doubleSided) {
                        Scene *s = GetScene();
                        setDoubleSided(s, h.nodeId, ResolveMeshIdx(s, h, slot), doubleSided);
                    }));

                // material.set_cutaway(node, on): whether the cutaway (render_graph.set_cutaway) opens the meshes of
                // the node and of every descendant. Runtime only.
                mat.set_function("set_cutaway", [](SceneNodeHandle &h, bool cutaway) {
                    Scene *s = GetScene();
                    return s && h.IsValid(*s) && SetNodeCutaway(s, h.nodeId, cutaway);
                });

                auto getTexMask = [](Scene *s, int meshIdx) -> uint32_t {
                    if (meshIdx < 0) return 0u;
                    const Mesh &mesh = s->GetMeshes()[meshIdx];
                    if (mesh.materialInstance) return mesh.materialInstance->GetTextureMask();
                    return mesh.material ? mesh.material->textureMask : 0u;
                };

                mat.set_function("get_texture_mask", sol::overload(
                    [getTexMask](SceneNodeHandle &h) -> uint32_t {
                        Scene *s = GetScene();
                        return getTexMask(s, ResolveMeshIdx(s, h));
                    },
                    [getTexMask](SceneNodeHandle &h, int slot) -> uint32_t {
                        Scene *s = GetScene();
                        return getTexMask(s, ResolveMeshIdx(s, h, slot));
                    }));

                mat.set_function("has_texture", sol::overload(
                    [getTexMask](SceneNodeHandle &h, const std::string &type) -> bool {
                        Scene *s = GetScene();
                        int meshIdx = ResolveMeshIdx(s, h);
                        uint32_t mask = getTexMask(s, meshIdx);
                        auto it = s_texSlots.find(std::string_view(type));
                        if (it == s_texSlots.end()) return false;
                        return (mask & TextureBit(it->second)) != 0;
                    },
                    [getTexMask](SceneNodeHandle &h, int slot, const std::string &type) -> bool {
                        Scene *s = GetScene();
                        int meshIdx = ResolveMeshIdx(s, h, slot);
                        uint32_t mask = getTexMask(s, meshIdx);
                        auto it = s_texSlots.find(std::string_view(type));
                        if (it == s_texSlots.end()) return false;
                        return (mask & TextureBit(it->second)) != 0;
                    }));

                mat.set_function("preload_textures", &PreloadTexturesForLua);

                mat.set_function("set_texture", sol::overload(
                    [](SceneNodeHandle &h, const std::string &path) -> bool {
                        return SetNodeTexture(h, 0, "base_color", path);
                    },
                    [](SceneNodeHandle &h, const std::string &type, const std::string &path) -> bool {
                        return SetNodeTexture(h, 0, type, path);
                    },
                    [](SceneNodeHandle &h, int slot, const std::string &type, const std::string &path) -> bool {
                        return SetNodeTexture(h, slot, type, path);
                    }));

                mat.set_function("remove_texture", sol::overload(
                    [](SceneNodeHandle &h, const std::string &type) -> bool {
                        Scene *s = GetScene();
                        auto slotIt = s_texSlots.find(std::string_view(type));
                        return s && h.IsValid(*s) && slotIt != s_texSlots.end() &&
                               ClearTexture(s, h.nodeId, ResolveMeshIdx(s, h), slotIt->second);
                    },
                    [](SceneNodeHandle &h, int slot, const std::string &type) -> bool {
                        Scene *s = GetScene();
                        auto slotIt = s_texSlots.find(std::string_view(type));
                        return s && h.IsValid(*s) && slotIt != s_texSlots.end() &&
                               ClearTexture(s, h.nodeId, ResolveMeshIdx(s, h, slot), slotIt->second);
                    })); });
        }
    } s_materialBindings;
} // namespace pe
