#include "ShadowPass.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Camera/Camera.h"
#include "GbufferPass.h"
#include "LightPass.h"
#include "PassInfoUtils.h"
#include "RayTracingPass.h"
#include "ReflectionPass.h"
#include "Scene/HingeField.h"
#include "Scene/Scene.h"
#include "Render/SceneRenderTargets.h"
#include "Scene/SceneAccess.h"
#include <limits>

namespace pe
{
    namespace
    {
        // Generated-mask casters need bindless material textures and counted draws, which the web profile has neither
        // of: there alpha-cut casters cast as opaque. ponytail: per-slot mask draws are the upgrade.
        bool ShadowMasksEnabled()
        {
            return SceneUsesOpenPBR() && !SceneUsesWebProfile();
        }

        uint32_t DesiredShadowCascadeCount(std::optional<uint32_t> pendingCascadeCount)
        {
            const uint32_t raw = pendingCascadeCount.value_or(Settings::Get<SceneSettings>().num_cascades);
            uint32_t maxCascades = kWebMaxShadowCascades;
            if (RHII.GetImpl() && SceneUsesWebProfile())
            {
                const uint32_t sampled = RHII.GetGpuLimits().maxSampledTexturesPerShaderStage;
                const uint32_t webCascades = sampled > 12u ? (sampled - 10u) / 2u : 1u;
                maxCascades = std::min(webCascades, kWebMaxShadowCascades);
            }

            return std::clamp(raw, 1u, maxCascades);
        }

        uint32_t MaxSupportedShadowMapSize()
        {
            constexpr uint32_t kMaxDesktopShadowMapSize = 8192u;
            uint32_t max2D = kMaxDesktopShadowMapSize;
            if (RHII.GetImpl() && RHII.GetGpuLimits().maxTextureDimension2D > 0u)
                max2D = std::min(max2D, RHII.GetGpuLimits().maxTextureDimension2D);

            return std::max(1u, max2D);
        }

        uint32_t DesiredShadowMapSize()
        {
            const uint32_t max2D = MaxSupportedShadowMapSize();
            const uint32_t raw = std::clamp(Settings::Get<SceneSettings>().shadow_map_size, 1u, max2D);
            if (!SceneUsesWebProfile())
                return raw;

            uint32_t snapped = std::min(kWebShadowMapSizes.front(), max2D);
            for (uint32_t size : kWebShadowMapSizes)
            {
                if (size <= raw)
                    snapped = size;
            }

            return std::max(1u, snapped);
        }

        constexpr uint32_t kLocalTile = 512;
        constexpr uint32_t kLocalColumns = 7;
        constexpr uint32_t kLocalWidth = kLocalColumns * kLocalTile;
        constexpr uint32_t kLocalHeight = 4 * kLocalTile;

        void SetShadowTile(CommandBuffer *cmd, uint32_t tile, uint32_t size)
        {
            const int x = static_cast<int>((tile % kLocalColumns) * size);
            const int y = static_cast<int>((tile / kLocalColumns) * size);
            const float extent = static_cast<float>(size);
            cmd->SetViewport(static_cast<float>(x), static_cast<float>(y), extent, extent);
            cmd->SetScissor(x, y, size, size);
        }

        Image *CreateShadowDepthTexture(uint32_t index, uint32_t mapSize, bool local = false)
        {
            ImageDesc desc{};
            desc.format = RHII.GetDepthFormat();
            desc.width = mapSize;
            desc.height = local ? kLocalHeight : mapSize;
            desc.usage = PE_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT |
                         PE_IMAGE_USAGE_SAMPLED |
                         PE_IMAGE_USAGE_TRANSFER_DST;
            desc.clearColor = vec4(0.0f, Color::Stencil, 0.0f, 1.0f);
            desc.name = local ? "LocalShadowAtlas" : "ShadowMap_" + std::to_string(index);

            Image *texture = Image::Create(desc);
            if (!texture)
                throw std::bad_alloc();

            try
            {
                texture->SetClearColor(desc.clearColor);
                texture->CreateRTV();
                texture->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
                if (local && (!texture->GetRTV() || !texture->GetSRV()))
                    throw std::bad_alloc();
            }
            catch (...)
            {
                Image::Destroy(texture);
                throw;
            }

            return texture;
        }

        Image *CreateShadowTintTexture(uint32_t index, uint32_t mapSize, bool local = false)
        {
            ImageDesc desc{};
            desc.format = PE_FORMAT_R16G16B16A16_SFLOAT;
            desc.width = local ? kLocalWidth : std::max(1u, mapSize / 2u);
            desc.height = local ? kLocalHeight : desc.width;
            desc.usage = PE_IMAGE_USAGE_COLOR_ATTACHMENT | PE_IMAGE_USAGE_SAMPLED;
            desc.clearColor = vec4(1.0f, 1.0f, 1.0f, 0.0f);
            desc.name = local ? "LocalShadowTint" : "ShadowTint_" + std::to_string(index);

            Image *tint = Image::Create(desc);
            if (!tint)
                throw std::bad_alloc();

            try
            {
                tint->SetClearColor(desc.clearColor);
                tint->CreateRTV();
                tint->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
                if (local && (!tint->GetRTV() || !tint->GetSRV()))
                    throw std::bad_alloc();
            }
            catch (...)
            {
                Image::Destroy(tint);
                throw;
            }

            return tint;
        }

        Sampler *CreateShadowSampler()
        {
            SamplerDesc samplerInfo = Sampler::CreateInfoInit();
            samplerInfo.addressModeU = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            samplerInfo.addressModeV = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            samplerInfo.addressModeW = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            samplerInfo.maxAnisotropy = 1.f;
            samplerInfo.borderColor = PE_SAMPLER_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
            samplerInfo.compareEnable = true;
            samplerInfo.compareOp = PE_COMPARE_OP_GREATER_OR_EQUAL;
            return Sampler::Create(samplerInfo, "Sampler_ClampToEdge_GE_FOW");
        }

        Buffer *CreateShadowUniformBuffer(size_t uniformSize)
        {
            Buffer *uniform = Buffer::Create({
                .size = uniformSize,
                .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = "Shadows_uniform_buffer",
            });
            if (!uniform)
                throw std::bad_alloc();

            try
            {
                uniform->Map();
                uniform->Zero();
                uniform->Flush();
            }
            catch (...)
            {
                Buffer::Destroy(uniform);
                throw;
            }

            return uniform;
        }

        void DestroyShadowResourceVectors(std::vector<Image *> &textures,
                                          std::vector<Image *> &tints,
                                          std::vector<Buffer *> &uniforms)
        {
            for (Image *&texture : textures)
                Image::Destroy(texture);
            textures.clear();

            for (Image *&tint : tints)
                Image::Destroy(tint);
            tints.clear();

            for (Buffer *&uniform : uniforms)
                Buffer::Destroy(uniform);
            uniforms.clear();
        }

        bool HasShadowResourceSet(uint32_t cascadeCount,
                                  uint32_t mapSize,
                                  const Sampler *sampler,
                                  const std::vector<Image *> &textures,
                                  const std::vector<Image *> &tints,
                                  const std::vector<Buffer *> &uniforms)
        {
            if (cascadeCount == 0u ||
                mapSize == 0u ||
                !sampler ||
                textures.size() < cascadeCount ||
                tints.size() < cascadeCount ||
                uniforms.size() < RHII.GetFrameSlotCount())
            {
                return false;
            }

            for (uint32_t i = 0; i < cascadeCount; ++i)
            {
                if (!textures[i] || !tints[i])
                    return false;
            }

            for (const Buffer *uniform : uniforms)
            {
                if (!uniform)
                    return false;
            }

            return true;
        }

        template <class PassT>
        void RefreshShadowConsumerDescriptors(const char *passLabel, PassT *pass)
        {
            if (!pass)
                return;

            try
            {
                pass->UpdateDescriptorSets();
            }
            catch (const std::exception &e)
            {
                PE_WARN("[%s] Failed to refresh shadow descriptors after commit: %s", passLabel, e.what());
            }
            catch (...)
            {
                PE_WARN("[%s] Failed to refresh shadow descriptors after commit", passLabel);
            }
        }

        // A lighting pass whose shaders are compiled for one cascade count and map size.
        template <class PassT, class StageT>
        struct ShadowConsumer
        {
            const char *label;
            PassT *pass = GetGlobalComponent<PassT>();
            bool needsRebuild = false;
            StageT staged{};

            bool IsReady() const { return pass && pass->IsInitialized(); }

            bool CheckRebuild(uint32_t cascades, uint32_t mapSize)
            {
                needsRebuild = IsReady() && pass->NeedsShadowVariantRebuild(cascades, mapSize);
                return needsRebuild;
            }

            // Fills whichever of the two is still unknown (zero) from what the pass was built with.
            void PickBuiltConfig(uint32_t &cascades, uint32_t &mapSize) const
            {
                if (!IsReady())
                    return;

                if (cascades == 0u)
                    cascades = pass->GetBuiltShadowCascades();

                if (mapSize == 0u)
                    mapSize = pass->GetBuiltShadowMapSize();
            }

            bool Prepare(uint32_t cascades, uint32_t mapSize, const ShadowPass::ShadowResourceView &view)
            {
                return !needsRebuild || pass->PrepareShadowVariant(cascades, mapSize, staged, &view);
            }

            void Commit(bool shadowRebuilt)
            {
                if (!IsReady())
                    return;

                if (staged.active)
                    pass->CommitShadowVariant(staged);
                else if (shadowRebuilt)
                    RefreshShadowConsumerDescriptors(label, pass);
            }
        };

        struct ShadowConsumers
        {
            ShadowConsumer<LightOpaquePass, StagedLightingShadowVariant> opaque{"LightOpaquePass"};
            ShadowConsumer<LightTransparentPass, StagedLightingShadowVariant> transparent{"LightTransparentPass"};
            ShadowConsumer<MaterialShadePass, MaterialShadePass::StagedShadowVariant> shade{"MaterialShadePass"};
            ShadowConsumer<OpenPBRForwardPass, MaterialShadePass::StagedShadowVariant> forward{"OpenPBRForwardPass"};

            bool CheckRebuild(uint32_t cascades, uint32_t mapSize)
            {
                const bool opaqueNeeds = opaque.CheckRebuild(cascades, mapSize);
                const bool transparentNeeds = transparent.CheckRebuild(cascades, mapSize);
                const bool shadeNeeds = shade.CheckRebuild(cascades, mapSize);
                const bool forwardNeeds = forward.CheckRebuild(cascades, mapSize);
                return opaqueNeeds || transparentNeeds || shadeNeeds || forwardNeeds;
            }

            void PickBuiltConfig(uint32_t &cascades, uint32_t &mapSize) const
            {
                opaque.PickBuiltConfig(cascades, mapSize);
                transparent.PickBuiltConfig(cascades, mapSize);
                shade.PickBuiltConfig(cascades, mapSize);
                forward.PickBuiltConfig(cascades, mapSize);
            }

            bool Prepare(uint32_t cascades, uint32_t mapSize, const ShadowPass::ShadowResourceView &view)
            {
                return opaque.Prepare(cascades, mapSize, view) &&
                       transparent.Prepare(cascades, mapSize, view) &&
                       shade.Prepare(cascades, mapSize, view) &&
                       forward.Prepare(cascades, mapSize, view);
            }

            void Commit(bool shadowRebuilt)
            {
                opaque.Commit(shadowRebuilt);
                transparent.Commit(shadowRebuilt);
                shade.Commit(shadowRebuilt);
                forward.Commit(shadowRebuilt);

                if (shadowRebuilt)
                {
                    RefreshShadowConsumerDescriptors("RayTracingPass", GetGlobalComponent<RayTracingPass>());
                    RefreshShadowConsumerDescriptors("ReflectionPass", GetGlobalComponent<ReflectionPass>());
                }
            }
        };

        // World-space corners of the camera's view volume: near plane first, then the far plane in the same order.
        // Uses the camera's own projection aspect: the display target can be render-scaled (truncated) or replaced by the
        // swapchain, and the editor's aspect modes letterbox it.
        std::array<vec3, 8> ViewVolumeCorners(Camera &camera, float nearClip, float farClip)
        {
            const float aspect = camera.GetAspect();
            const vec3 position = camera.GetPosition();

            mat4 projection;
            if (camera.IsOrthographic())
            {
                const float halfHeight = std::max(0.001f, camera.GetOrthographicSize()) * 0.5f;
                const float halfWidth = halfHeight * aspect;
                projection = ortho(-halfWidth, halfWidth, -halfHeight, halfHeight, farClip, nearClip);
            }
            else
            {
                projection = perspective(camera.Fovy(), aspect, farClip, nearClip);
            }

            const mat4 view = lookAt(position, position + camera.GetFront(), camera.WorldUp());
            const mat4 invViewProjection = inverse(projection * view);

            std::array<vec3, 8> corners = {
                vec3(-1.0f, +1.0f, 1.0f),
                vec3(+1.0f, +1.0f, 1.0f),
                vec3(+1.0f, -1.0f, 1.0f),
                vec3(-1.0f, -1.0f, 1.0f),
                vec3(-1.0f, +1.0f, 0.0f),
                vec3(+1.0f, +1.0f, 0.0f),
                vec3(+1.0f, -1.0f, 0.0f),
                vec3(-1.0f, -1.0f, 0.0f),
            };
            for (vec3 &corner : corners)
            {
                const vec4 world = invViewProjection * vec4(corner, 1.0f);
                corner = world / world.w;
            }

            return corners;
        }

        struct BoundingSphere
        {
            vec3 center;
            float radius;
        };

        // Whole sixteenths of a unit keep the radius, and with it the texel size, steady while the camera turns.
        float RoundUpRadius(float radius)
        {
            return std::ceil(radius * 16.0f) / 16.0f;
        }

        // Lighting.hlsl CalculateShadows fades into a cascade over this view distance before the cascade starts.
        constexpr float kCascadeBlendDistance = 1.0f;

        // Bounds the part of the view volume between two split distances (0 = near plane, 1 = far plane),
        // including the receivers that already blend into it from blendSplit on.
        BoundingSphere BoundViewSlice(const std::array<vec3, 8> &viewCorners,
                                      float blendSplit,
                                      float startSplit,
                                      float endSplit)
        {
            std::array<vec3, 8> corners;
            for (size_t i = 0; i < 4; ++i)
            {
                const vec3 edge = viewCorners[i + 4] - viewCorners[i];
                corners[i + 4] = viewCorners[i] + (edge * endSplit);
                corners[i] = viewCorners[i] + (edge * startSplit);
            }

            vec3 center = vec3(0.0f);
            for (const vec3 &corner : corners)
                center += corner;
            center /= 8.0f;

            float radius = 0.0f;
            for (const vec3 &corner : corners)
                radius = max(radius, length(corner - center));

            // Only a narrow or orthographic view reaches past the far corners here, so other views keep their texel size.
            for (size_t i = 0; i < 4; ++i)
            {
                const vec3 blendCorner = viewCorners[i] + ((viewCorners[i + 4] - viewCorners[i]) * blendSplit);
                radius = max(radius, length(blendCorner - center));
            }

            return {center, RoundUpRadius(radius)};
        }

        // Blends logarithmic and uniform splits (GPU Gems 3, chapter 10). Returns fractions of [nearClip, farClip].
        std::array<float, 4> CascadeSplits(uint32_t cascades, float nearClip, float farClip, float lambda)
        {
            // Receivers clamp forward distance to zero. Keep the negative slab in cascade 0,
            // but distribute the splits over the nonnegative distances the shaders select.
            const float minZ = std::max(nearClip, 0.0f);
            const float clipRange = farClip - nearClip;
            const float maxZ = nearClip + clipRange;
            const float range = maxZ - minZ;
            // At zero, interpolate log(1 + z) instead of taking log(0).
            const float ratio = minZ > 0.0f ? maxZ / minZ : 1.0f + maxZ;

            std::array<float, 4> splits{};
            for (uint32_t i = 0; i < cascades; ++i)
            {
                const float p = (i + 1) / static_cast<float>(cascades);
                const float scale = std::pow(ratio, p);
                const float logarithmic = minZ > 0.0f ? minZ * scale : scale - 1.0f;
                const float uniform = minZ + range * p;
                const float distance = lambda * (logarithmic - uniform) + uniform;
                splits[i] = (distance - nearClip) / clipRange;
            }

            return splits;
        }

        struct SunBasis
        {
            vec3 direction;
            vec3 up;
        };

        SunBasis GetSunBasis(Scene &scene, Camera &camera)
        {
            vec3 direction = vec3(0.0f, -1.0f, 0.0f);
            const auto &sunLights = scene.GetDirectionalLights();
            if (!sunLights.empty())
            {
                const auto &rotation = sunLights[0].rotation;
                direction = glm::quat(rotation.w, rotation.x, rotation.y, rotation.z) * vec3(0.0f, 0.0f, -1.0f);
            }

            direction = glm::normalize(direction);

            constexpr float kNearlyParallel = 0.95f;
            vec3 up = camera.WorldUp();
            if (std::abs(glm::dot(direction, glm::normalize(up))) > kNearlyParallel)
                up = camera.WorldFront();

            return {direction, up};
        }

        // Snaps in a rotation-only light view: its origin is world-fixed, so the texel grid ignores camera motion.
        vec3 SnapToTexelGrid(const vec3 &center, const SunBasis &sun, float texelSizeWorld)
        {
            const mat4 lightRotation = lookAt(vec3(0.0f), sun.direction, sun.up);
            vec4 centerLightSpace = lightRotation * vec4(center, 1.0f);
            centerLightSpace.x = std::floor(centerLightSpace.x / texelSizeWorld) * texelSizeWorld;
            centerLightSpace.y = std::floor(centerLightSpace.y / texelSizeWorld) * texelSizeWorld;
            return vec3(inverse(lightRotation) * centerLightSpace);
        }

        // Maps the sphere to the full shadow map. Casters up to casterRange toward the sun are kept.
        mat4 SunViewProjection(const BoundingSphere &receivers, const SunBasis &sun, float casterRange)
        {
            const float radius = receivers.radius;
            const vec3 eye = receivers.center - (sun.direction * radius);
            const mat4 view = lookAt(eye, receivers.center, sun.up);
            return ortho(-radius, radius, -radius, radius, radius + radius, -casterRange) * view;
        }

        // Fixed bounds: one shadow map over a world-space sphere (cascade 0; the rest are not drawn or sampled).
        bool UsesFixedBounds(const SceneSettings &settings)
        {
            return settings.shadow_fixed_bounds && settings.shadow_bounds_radius > 0.0f;
        }
    } // namespace

    void ShadowPass::Init()
    {
        auto &gs = Settings::Get<SceneSettings>();
        if (m_pendingCascadeCount.has_value())
        {
            gs.num_cascades = std::clamp(*m_pendingCascadeCount, 1u, kWebMaxShadowCascades);
            m_pendingCascadeCount.reset();
        }

        ApplyWebProfileSettings();

        const uint32_t desiredCascades = DesiredShadowCascadeCount(std::nullopt);
        const uint32_t desiredMapSize = DesiredShadowMapSize();
        gs.num_cascades = desiredCascades;
        gs.shadow_map_size = desiredMapSize;

        m_cascadeCount = desiredCascades;
        m_shadowMapSize = desiredMapSize;

        m_textures.resize(m_cascadeCount);
        for (uint32_t i = 0; i < m_cascadeCount; ++i)
            m_textures[i] = CreateShadowDepthTexture(i, m_shadowMapSize);

        // Cleared to full transmittance (rgb 1) and no caster (depth 0, reverse-Z far).
        m_tints.resize(m_textures.size());
        for (uint32_t c = 0; c < static_cast<uint32_t>(m_tints.size()); ++c)
            m_tints[c] = CreateShadowTintTexture(c, m_shadowMapSize);

        m_cascades.assign(m_cascadeCount, mat4(1.0f));
        m_cascadePlanes.resize(m_cascadeCount);

        m_tintAttachment = {};
        m_tintAttachment.loadOp = PE_LOAD_OP_CLEAR;
        m_tintAttachment.storeOp = PE_STORE_OP_STORE;

        m_sampler = CreateShadowSampler();

        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].loadOp = PE_LOAD_OP_CLEAR;
        m_attachments[0].storeOp = PE_STORE_OP_STORE;

        m_uniforms.resize(RHII.GetFrameSlotCount());
    }

    void ShadowPass::UpdatePassInfo()
    {
        const bool web = SceneUsesWebProfile();
        const std::string shadowsVsPath = Path::RuntimeAssets + "Shaders/Shadows/ShadowsVS.hlsl";
        m_maskEnabled = ShadowMasksEnabled();

        std::vector<Define> casterDefines;
        if (m_maskEnabled)
            casterDefines.push_back({"PE_GENERATED_MASK", "1"});

        ConfigureShadowRasterPassInfo(m_passInfo, "shadows_pipeline", shadowsVsPath, casterDefines);

        // The voxel VS unpacks position from the packed voxel stream; ShadowsVS expects PositionUvVertex.
        ConfigureShadowRasterPassInfo(m_voxelPassInfo,
                                      "shadows_voxel_pipeline",
                                      Path::RuntimeAssets + "Shaders/Voxel/VoxelShadowVS.hlsl");

        std::vector<Define> cullDefines;
        if (!web)
            cullDefines.push_back({"VSM_ALPHA_CUT", "1"});

        ConfigureComputePassInfo(m_cullPassInfo,
                                 "shadow_cull_pipeline",
                                 Path::RuntimeAssets + "Shaders/Compute/ShadowCullCS.hlsl",
                                 cullDefines);

        if (web)
            RetireDesktopPassInfos();
        else
            UpdateDesktopPassInfos(casterDefines);

        UpdateTintPassInfo();
        m_masks.Rebuild();
    }

    void ShadowPass::UpdateDesktopPassInfos(const std::vector<Define> &casterDefines)
    {
        std::vector<Define> pullDefines = casterDefines;
        pullDefines.push_back({"PE_CLUSTER_VERTEX_PULL", "1"});
        ConfigureShadowRasterPassInfo(m_clusterPullPassInfo,
                                      "shadows_cluster_pull_pipeline",
                                      Path::RuntimeAssets + "Shaders/Shadows/ShadowsVS.hlsl",
                                      pullDefines);
        ConfigureAlphaCutShadow(m_alphaCutPassInfo, "shadows_alpha_cut", m_maskEnabled, false);
        ConfigureAlphaCutShadow(m_alphaCutPullPassInfo, "shadows_alpha_cut_pull", m_maskEnabled, true);
        ConfigureShadowRasterPassInfo(m_hingePassInfo,
                                      "shadows_hinge_pipeline",
                                      Path::RuntimeAssets + "Shaders/Field/HingeShadowVS.hlsl");
        ConfigureComputePassInfo(m_clusterTraversePassInfo,
                                 "shadow_cluster_bvh_traverse_pipeline",
                                 Path::RuntimeAssets + "Shaders/Compute/ClusterBvhTraverseCS.hlsl");
        ConfigureComputePassInfo(m_clusterEmitPassInfo,
                                 "shadow_cluster_emit_pipeline",
                                 Path::RuntimeAssets + "Shaders/Compute/ClusterEmitCS.hlsl",
                                 {{"SHADOW", "1"}, {"VSM_ALPHA_CUT", "1"}});
    }

    void ShadowPass::RetireDesktopPassInfos()
    {
        RetirePassInfo(m_clusterPullPassInfo);
        RetirePassInfo(m_alphaCutPassInfo);
        RetirePassInfo(m_alphaCutPullPassInfo);
        RetirePassInfo(m_hingePassInfo);
        RetirePassInfo(m_clusterTraversePassInfo);
        RetirePassInfo(m_clusterEmitPassInfo);
    }

    void ShadowPass::UpdateTintPassInfo()
    {
        EnsurePassInfo(m_tintPassInfo);

        // rgb: dst * (1 - src) with src = 1 - transmittance, the product of every surface; alpha: the nearest depth.
        const BlendState tintBlend(true,
                                   PE_BLEND_FACTOR_ZERO,
                                   PE_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
                                   PE_BLEND_OP_ADD,
                                   PE_BLEND_FACTOR_ONE,
                                   PE_BLEND_FACTOR_ONE,
                                   PE_BLEND_OP_MAX,
                                   PE_COLOR_COMPONENT_RGBA);

        const std::vector<Define> defines{{"PE_SHADOW_TINT", "1"}};
        PassInfo &info = *m_tintPassInfo;
        info.name = "shadows_tint_pipeline";
        info.pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Shadows/ShadowsVS.hlsl",
                                           .entryPoint = "mainVS",
                                           .stage = PE_SHADER_STAGE_VERTEX,
                                           .defines = defines});
        info.pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Shadows/ShadowsVS.hlsl",
                                           .entryPoint = "mainTintPS",
                                           .stage = PE_SHADER_STAGE_FRAGMENT,
                                           .defines = defines});
        info.dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        info.cullMode = PE_CULL_MODE_NONE;
        info.blendEnable = true;
        info.colorBlendAttachments = {tintBlend};
        info.colorFormats = {PE_FORMAT_R16G16B16A16_SFLOAT};
        info.depthTestEnable = false;
        info.depthWriteEnable = false;
        info.Update();
    }

    void ShadowPass::BindScene(PassInfo &info, Scene &scene)
    {
        Descriptor *set = GetFrameSet(info);
        if (!set)
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        Buffer *geometry = scene.GetBuffer();
        Buffer *clusterPositions = scene.GetClusterPositionBuffer();
        Buffer *clusterAttributes = scene.GetClusterAttributeBuffer();

        set->SetBuffer(0, scene.GetUniforms(frame));
        set->SetBuffer(1, scene.GetMeshConstants());
        SetBufferIfBound(*set, 2, scene.GetIndirectAll());
        SetBufferIfBound(*set, 3, scene.GetOpenPBRSkinningBinding(frame));
        SetBufferIfBound(*set, 4, scene.GetMaterialTable());
        SetBufferIfBound(*set, 5, geometry);
        SetBufferIfBound(*set, 6, clusterPositions ? clusterPositions : geometry);
        SetBufferIfBound(*set, 7, clusterAttributes ? clusterAttributes : geometry);
        if (set->HasBinding(8))
        {
            if (Buffer *lodUbo = scene.UpdateLodUniforms(frame))
                set->SetBuffer(8, lodUbo);
        }
        set->Update();

        if (Descriptor *materialSet = GetFrameSet(info, 1))
        {
            materialSet->SetBuffer(0, scene.GetMeshConstants());
            materialSet->SetSampler(1, scene.GetDefaultSampler());
            materialSet->Update();
        }
    }

    bool ShadowPass::RequestCascadeCount(uint32_t cascadeCount)
    {
        cascadeCount = std::clamp(cascadeCount, 1u, kWebMaxShadowCascades);

        ShadowPass *shadows = GetGlobalComponent<ShadowPass>();
        const auto *lightOpaque = GetGlobalComponent<LightOpaquePass>();
        const auto *lightTransparent = GetGlobalComponent<LightTransparentPass>();
        const auto *materialShade = GetGlobalComponent<MaterialShadePass>();
        const auto *openpbrForward = GetGlobalComponent<OpenPBRForwardPass>();

        const bool hasLiveConsumers =
            (shadows && (shadows->HasLiveResources() || !shadows->m_textures.empty() || !shadows->m_uniforms.empty())) ||
            (lightOpaque && lightOpaque->IsInitialized()) ||
            (lightTransparent && lightTransparent->IsInitialized()) ||
            (materialShade && materialShade->IsInitialized()) ||
            (openpbrForward && openpbrForward->IsInitialized());

        if (!shadows || !hasLiveConsumers)
        {
            if (shadows)
                shadows->m_pendingCascadeCount.reset();

            return false;
        }

        shadows->m_pendingCascadeCount = cascadeCount;
        return true;
    }

    std::optional<uint32_t> ShadowPass::GetRequestedCascadeCount()
    {
        if (const ShadowPass *shadows = GetGlobalComponent<ShadowPass>())
            return shadows->m_pendingCascadeCount;

        return std::nullopt;
    }

    void ShadowPass::RestoreRequestedCascadeCount(std::optional<uint32_t> cascadeCount)
    {
        if (ShadowPass *shadows = GetGlobalComponent<ShadowPass>())
            shadows->m_pendingCascadeCount = cascadeCount;
    }

    void ShadowPass::DiscardStagedResources(StagedResources &staged)
    {
        DestroyShadowResourceVectors(staged.textures, staged.tints, staged.uniforms);
        if (staged.ownsSampler)
            Sampler::Destroy(staged.sampler);

        staged = {};
    }

    bool ShadowPass::PrepareResources(uint32_t desiredCascades, uint32_t desiredMapSize, StagedResources &out)
    {
        out = {};

        const uint32_t cascades = std::clamp(desiredCascades, 1u, kWebMaxShadowCascades);
        const uint32_t mapSize = std::clamp(desiredMapSize, 1u, MaxSupportedShadowMapSize());
        out.sampler = m_sampler;

        try
        {
            out.textures.reserve(cascades);
            for (uint32_t i = 0; i < cascades; ++i)
                out.textures.push_back(CreateShadowDepthTexture(i, mapSize));

            out.tints.reserve(cascades);
            for (uint32_t c = 0; c < cascades; ++c)
                out.tints.push_back(CreateShadowTintTexture(c, mapSize));

            if (!out.sampler)
            {
                out.sampler = CreateShadowSampler();
                out.ownsSampler = true;
            }

            const uint32_t swapCount = RHII.GetFrameSlotCount();
            const size_t uniformSize = RHII.AlignUniform(std::max(1u, cascades) * sizeof(mat4));
            out.uniforms.reserve(swapCount);
            for (uint32_t i = 0; i < swapCount; ++i)
                out.uniforms.push_back(CreateShadowUniformBuffer(uniformSize));
        }
        catch (const std::exception &e)
        {
            DiscardStagedResources(out);
            PE_WARN("[ShadowPass] Failed to rebuild shadow resources (%ux%u, %u cascades): %s",
                    mapSize,
                    mapSize,
                    cascades,
                    e.what());
            return false;
        }
        catch (...)
        {
            DiscardStagedResources(out);
            PE_WARN("[ShadowPass] Failed to rebuild shadow resources (%ux%u, %u cascades)",
                    mapSize,
                    mapSize,
                    cascades);
            return false;
        }

        out.cascades = cascades;
        out.mapSize = mapSize;
        out.active = true;
        return true;
    }

    void ShadowPass::CommitResources(StagedResources &staged, StagedResources &oldOut)
    {
        CommandBuffer::ClearFramebufferCache();

        oldOut = {};
        oldOut.textures = std::move(m_textures);
        oldOut.tints = std::move(m_tints);
        oldOut.uniforms = std::move(m_uniforms);

        m_textures = std::move(staged.textures);
        m_tints = std::move(staged.tints);
        m_uniforms = std::move(staged.uniforms);
        m_sampler = staged.sampler;

        m_cascadeCount = staged.cascades;
        m_shadowMapSize = staged.mapSize;
        m_cascades.assign(m_cascadeCount, mat4(1.0f));
        m_cascadePlanes.resize(m_cascadeCount);
        m_viewZ = vec4(0.0f);
        m_texelSizeWorld = vec4(0.0f);

        m_tintAttachment = {};
        m_tintAttachment.loadOp = PE_LOAD_OP_CLEAR;
        m_tintAttachment.storeOp = PE_STORE_OP_STORE;

        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].loadOp = PE_LOAD_OP_CLEAR;
        m_attachments[0].storeOp = PE_STORE_OP_STORE;

        staged = {};
    }

    bool ShadowPass::RebuildResources(uint32_t desiredCascades, uint32_t desiredMapSize)
    {
        StagedResources staged;
        if (!PrepareResources(desiredCascades, desiredMapSize, staged))
            return false;

        RHII.WaitDeviceIdle();

        StagedResources oldResources;
        CommitResources(staged, oldResources);
        DiscardStagedResources(oldResources);
        return true;
    }

    void ShadowPass::SyncShadowSettings()
    {
        auto &gs = Settings::Get<SceneSettings>();
        const uint32_t desiredCascades = DesiredShadowCascadeCount(m_pendingCascadeCount);
        const uint32_t desiredMapSize = DesiredShadowMapSize();

        const bool hasShadowResources =
            m_cascadeCount > 0u || !m_textures.empty() || !m_tints.empty() || !m_uniforms.empty();
        const bool shadowNeedsRebuild =
            hasShadowResources && (m_cascadeCount != desiredCascades || m_shadowMapSize != desiredMapSize);

        ShadowConsumers consumers;
        const bool consumersNeedRebuild = consumers.CheckRebuild(desiredCascades, desiredMapSize);
        if (!shadowNeedsRebuild && !consumersNeedRebuild)
        {
            gs.num_cascades = desiredCascades;
            gs.shadow_map_size = desiredMapSize;
            m_pendingCascadeCount.reset();
            return;
        }

        uint32_t restoreCascades = m_cascadeCount;
        uint32_t restoreMapSize = m_shadowMapSize;
        consumers.PickBuiltConfig(restoreCascades, restoreMapSize);

        const auto restoreSettings = [&]()
        {
            if (restoreCascades > 0u)
                gs.num_cascades = restoreCascades;
            if (restoreMapSize > 0u)
                gs.shadow_map_size = restoreMapSize;
            m_pendingCascadeCount.reset();
        };

        StagedResources stagedShadow;
        if (shadowNeedsRebuild && !PrepareResources(desiredCascades, desiredMapSize, stagedShadow))
        {
            restoreSettings();
            return;
        }

        if (!consumers.Prepare(desiredCascades, desiredMapSize, MakeResourceView(&stagedShadow)))
        {
            DiscardStagedResources(stagedShadow);
            restoreSettings();
            return;
        }

        RHII.WaitDeviceIdle();

        StagedResources oldShadow;
        struct StagedResourcesGuard
        {
            StagedResources &resources;
            ~StagedResourcesGuard() { DiscardStagedResources(resources); }
        } oldShadowGuard{oldShadow};

        if (stagedShadow.active)
            CommitResources(stagedShadow, oldShadow);

        gs.num_cascades = desiredCascades;
        gs.shadow_map_size = desiredMapSize;
        if (SceneUsesWebProfile())
            ApplyWebProfileSettings();
        m_pendingCascadeCount.reset();

        consumers.Commit(shadowNeedsRebuild);
    }

    void ShadowPass::SyncMaskModules(Scene &scene, bool enabled)
    {
        SyncShadowSettings();

        if (!enabled)
        {
            m_masks.Clear();
            return;
        }

        // Shadow resize can keep its images while the effective generated route changes.
        if (m_maskEnabled != ShadowMasksEnabled())
        {
            for (PassInfo *info : GetPassInfos())
            {
                if (info)
                {
                    CommandBuffer::RetirePipelines(*info);
                    info->DestroyShaders();
                }
            }

            UpdatePassInfo();
        }

        m_masks.Sync(scene, true);
    }

    void ShadowPass::CreateUniforms(CommandBuffer *cmd)
    {
        (void)cmd;
        const size_t uniformSize = RHII.AlignUniform(std::max(1u, m_cascadeCount) * sizeof(mat4));
        for (auto &uniform : m_uniforms)
            uniform = CreateShadowUniformBuffer(uniformSize);
    }

    void ShadowPass::UpdateDescriptorSets()
    {
    }

    bool ShadowPass::HasLiveResources() const
    {
        return HasShadowResourceSet(m_cascadeCount,
                                    m_shadowMapSize,
                                    m_sampler,
                                    m_textures,
                                    m_tints,
                                    m_uniforms);
    }

    ShadowPass::ShadowResourceView ShadowPass::GetResourceView() const
    {
        return {
            .textures = &m_textures,
            .tints = &m_tints,
            .uniforms = &m_uniforms,
            .sampler = m_sampler,
            .cascadeCount = m_cascadeCount,
            .hasLiveResources = HasLiveResources(),
        };
    }

    ShadowPass::ShadowResourceView ShadowPass::MakeResourceView(const StagedResources *staged) const
    {
        if (!staged || !staged->active)
            return GetResourceView();

        return {
            .textures = &staged->textures,
            .tints = &staged->tints,
            .uniforms = &staged->uniforms,
            .sampler = staged->sampler,
            .cascadeCount = staged->cascades,
            .hasLiveResources = HasShadowResourceSet(staged->cascades,
                                                     staged->mapSize,
                                                     staged->sampler,
                                                     staged->textures,
                                                     staged->tints,
                                                     staged->uniforms),
        };
    }

    std::vector<Image *> ShadowPass::GetTextures() const
    {
        std::vector<Image *> textures = m_textures;
        textures.insert(textures.end(), m_tints.begin(), m_tints.end());
        return textures;
    }

    std::vector<ImageView *> ShadowPass::GetTextureViews(const ShadowResourceView &view)
    {
        if (!view.textures || !view.tints)
            return {};

        const size_t cascadeCount =
            std::min<size_t>(view.cascadeCount, std::min(view.textures->size(), view.tints->size()));
        std::vector<ImageView *> views(cascadeCount * 2, nullptr);
        for (size_t i = 0; i < cascadeCount; i++)
        {
            Image *texture = (*view.textures)[i];
            Image *tint = (*view.tints)[i];
            views[i] = texture ? texture->GetSRV() : nullptr;
            views[cascadeCount + i] = tint ? tint->GetSRV() : nullptr;
        }

        return views;
    }

    std::vector<ImageView *> ShadowPass::GetTextureViews() const
    {
        return GetTextureViews(GetResourceView());
    }

    Buffer *ShadowPass::GetUniform(uint32_t frame) const
    {
        return frame < m_uniforms.size() ? m_uniforms[frame] : nullptr;
    }

    float ShadowPass::GetCascadeViewZ(uint32_t cascade) const
    {
        return cascade < 4 ? m_viewZ[cascade] : 0.0f;
    }

    float ShadowPass::GetCascadeTexelSizeWorld(uint32_t cascade) const
    {
        return cascade < 4 ? m_texelSizeWorld[cascade] : 0.0f;
    }

    Buffer *ShadowPass::GetLocalUniform(uint32_t frame) const
    {
        return frame < m_localUniforms.size() ? m_localUniforms[frame] : nullptr;
    }

    void ShadowPass::DestroyLocalTargets()
    {
        Image::Destroy(m_localAtlas);
        Image::Destroy(m_localTint);
        for (auto *buffer : m_localUniforms)
            Buffer::Destroy(buffer);

        m_localUniforms.clear();
    }

    void ShadowPass::SyncLocalTargets(bool enabled)
    {
        Scene *scene = GetActiveScene();
        const bool desktop = !SceneUsesWebProfile() && RHII.GetApi() != PE_GRAPHICS_API_WEBGPU;
        const bool supported = enabled && scene && HasLiveResources() && desktop;
        m_localViews = {};
        if (supported && scene->GetActiveCamera())
            BuildLocalShadowViews(*scene, scene->GetActiveCamera(), m_localViews);

        const uint32_t frames = RHII.GetFrameSlotCount();
        const bool active = HasLocalViews() && frames && MaxSupportedShadowMapSize() >= kLocalWidth;
        const bool tint = active && scene->HasTransparentMeshes() && scene->GetMeshCount();
        if (!active || tint != m_failedTintRequest)
            m_localAllocationFailed = false;
        if (m_localAllocationFailed)
            return;

        if (m_localAtlas && (!active || frames != m_localUniforms.size() || tint != (m_localTint != nullptr)))
        {
            RHII.WaitDeviceIdle();
            CommandBuffer::ClearFramebufferCache();
            if (!active || frames != m_localUniforms.size())
            {
                DestroyLocalTargets();
            }
            else if (!tint)
                Image::Destroy(m_localTint);
        }

        if (!active || (m_localAtlas && (!tint || m_localTint)))
            return;

        CreateLocalTargets(frames, tint);
    }

    void ShadowPass::CreateLocalTargets(uint32_t frames, bool tint)
    {
        try
        {
            if (!m_localAtlas)
            {
                m_localAtlas = CreateShadowDepthTexture(0, kLocalWidth, true);
                m_localUniforms.reserve(frames);
                for (uint32_t frame = 0; frame < frames; ++frame)
                    m_localUniforms.push_back(CreateShadowUniformBuffer(RHII.AlignUniform(sizeof(VsmUniforms))));
            }

            if (tint)
                m_localTint = CreateShadowTintTexture(0, kLocalWidth, true);
        }
        catch (...)
        {
            DestroyLocalTargets();
            m_localAllocationFailed = true;
            m_failedTintRequest = tint;
            PE_WARN("[ShadowPass] Local atlas allocation failed; keeping directional shadows only");
        }
    }

    void ShadowPass::Update()
    {
        if (!Settings::Get<SceneSettings>().shadows || !HasLiveResources())
            return;

        Scene &scene = *GetActiveScene();
        CalculateCascades(scene.GetActiveCamera());
        UploadViews();
        m_masks.Update(scene);

        if (scene.GetMeshCount() == 0)
            return;

        for (PassInfo *info : {m_passInfo.get(),
                               m_clusterPullPassInfo.get(),
                               m_voxelPassInfo.get(),
                               m_alphaCutPassInfo.get(),
                               m_alphaCutPullPassInfo.get(),
                               m_tintPassInfo.get()})
        {
            if (info && info->pVertShader)
                BindScene(*info, scene);
        }
    }

    void ShadowPass::UploadViews()
    {
        const uint32_t frame = RHII.GetFrameIndex();
        if (Buffer *local = GetLocalUniform(frame))
        {
            BufferRange range{};
            range.data = &m_localViews;
            range.size = sizeof(m_localViews);
            local->Copy(1, &range, false);
        }

        Buffer *uniform = GetUniform(frame);
        const size_t cascades = std::min<size_t>(m_cascadeCount, m_cascades.size());
        if (uniform && cascades > 0)
        {
            BufferRange range{};
            range.data = m_cascades.data();
            range.size = cascades * sizeof(mat4);
            uniform->Copy(1, &range, false);
        }
    }

    void ShadowPass::DeclareInputs(RGBuilder &builder)
    {
        if (Scene *scene = GetActiveScene())
            builder.ReadBuffer(scene->GetOpenPBRSkinningBuffer(RHII.GetFrameIndex()));
    }

    void ShadowPass::DeclareOutputs(RGBuilder &builder)
    {
        if (m_localAtlas)
            builder.OutputDepth(m_localAtlas);
        if (m_localTint)
            builder.OutputColor(m_localTint);

        for (Image *texture : m_textures)
        {
            if (texture)
                builder.OutputDepth(texture);
        }

        for (Image *tint : m_tints)
        {
            if (tint)
                builder.OutputColor(tint);
        }
    }

    void ShadowPass::CalculateCascades(Camera *camera)
    {
        m_viewZ = vec4(0.0f);
        m_texelSizeWorld = vec4(0.0f);

        const uint32_t cascades = std::min<uint32_t>(m_cascadeCount, 4u);
        if (cascades == 0u || !camera)
            return;

        m_cascades.resize(cascades);
        m_cascadePlanes.resize(cascades);

        const auto &settings = Settings::Get<SceneSettings>();
        const bool fixedBounds = UsesFixedBounds(settings);
        const float nearClip = camera->GetNearPlane();
        const float farClip = std::max(settings.shadow_distance, std::max(nearClip, 0.0f) + 1.0f);
        const float clipRange = farClip - nearClip;
        const float lambda = std::clamp(settings.shadow_cascade_lambda, 0.0f, 1.0f);
        const std::array<float, 4> splits = CascadeSplits(cascades, nearClip, farClip, lambda);
        const std::array<vec3, 8> viewCorners = ViewVolumeCorners(*camera, nearClip, farClip);
        const SunBasis sun = GetSunBasis(*GetActiveScene(), *camera);

        for (uint32_t i = 0; i < cascades; ++i)
        {
            BoundingSphere receivers{};
            if (fixedBounds)
            {
                receivers.center = vec3(settings.shadow_bounds_x, settings.shadow_bounds_y, settings.shadow_bounds_z);
                receivers.radius = RoundUpRadius(settings.shadow_bounds_radius);
            }
            else
            {
                const float startSplit = i == 0 ? 0.0f : splits[i - 1];
                const float blendSplit = std::max(startSplit - kCascadeBlendDistance / clipRange, 0.0f);
                receivers = BoundViewSlice(viewCorners, blendSplit, startSplit, splits[i]);
            }

            const float texelSizeWorld = (receivers.radius * 2.0f) / static_cast<float>(std::max(1u, m_shadowMapSize));
            receivers.center = SnapToTexelGrid(receivers.center, sun, texelSizeWorld);

            const float casterRange = fixedBounds ? std::max(clipRange, 2.0f * receivers.radius) : clipRange;
            m_cascades[i] = SunViewProjection(receivers, sun, casterRange);
            m_cascadePlanes[i] = ExtractFrustumPlanes(m_cascades[i]);
            m_texelSizeWorld[i] = texelSizeWorld;

            // Fixed bounds: every receiver takes cascade 0 (and never blends into the next).
            const float fixedViewZ = i == 0 ? 1e30f : 0.0f;
            m_viewZ[i] = fixedBounds ? fixedViewZ : nearClip + splits[i] * clipRange;
        }
    }

    void ShadowPass::ClearDepths(CommandBuffer *cmd)
    {
        if (!m_textures.empty())
            cmd->ClearDepthStencils(m_textures);
    }

    uint32_t ShadowPass::LocalTile(uint32_t index) const
    {
        const uint32_t spots = m_localViews.vsmSpotCount;
        return index < spots ? index : kVsmMaxSpotLights + index - spots;
    }

    const mat4 &ShadowPass::LocalMatrix(uint32_t tile) const
    {
        if (tile < kVsmMaxSpotLights)
            return m_localViews.vsmSpotViewProj[tile];

        return m_localViews.vsmPointFaceViewProj[tile - kVsmMaxSpotLights];
    }

    float ShadowPass::LocalTexelSize(uint32_t tile) const
    {
        // Match VSM's mid-range footprint. Row length removes the rigid light-view rotation.
        if (tile < kVsmMaxSpotLights)
        {
            const mat4 &vp = LocalMatrix(tile);
            const float scale = glm::length(vec3(vp[0][1], vp[1][1], vp[2][1]));
            return m_localViews.vsmSpotParams[tile].y / (kLocalTile * scale);
        }

        const uint32_t light = (tile - kVsmMaxSpotLights) / kVsmPointFacesPerLight;
        return m_localViews.vsmPointPosRange[light].w / kLocalTile;
    }

    void ShadowPass::ExecutePass(CommandBuffer *cmd)
    {
        PE_ERROR_IF(m_scene == nullptr, "Scene was not set");

        cmd->BeginDebugRegion("ShadowPass");

        if (HasLiveResources())
        {
            if (!m_localAtlas && m_scene->GetMeshCount() == 0)
                ClearDepths(cmd);
            else
                RenderViews(cmd);
        }

        cmd->EndDebugRegion();
        m_scene = nullptr;
    }

    void ShadowPass::RenderViews(CommandBuffer *cmd)
    {
        const CasterSet casters = GatherCasters();
        if (casters.masks)
            m_masks.Prepare(cmd, *m_scene);

        const uint32_t sunViews = SunViewCount();
        for (uint32_t i = 0; i < sunViews; ++i)
            RenderView(cmd, MakeSunView(i), casters);

        if (!m_localAtlas)
            return;

        const uint32_t pointFaces = m_localViews.vsmPointLightCount * kVsmPointFacesPerLight;
        const uint32_t localViews = m_localViews.vsmSpotCount + pointFaces;
        for (uint32_t i = 0; i < localViews; ++i)
            RenderView(cmd, MakeLocalView(i), casters);
    }

    ShadowPass::CasterSet ShadowPass::GatherCasters() const
    {
        CasterSet casters{};
        casters.web = SceneUsesWebProfile();
        casters.meshCount = m_scene->GetMeshCount();
        casters.regularCount = casters.meshCount;

        const bool hasVoxels = m_scene->HasArenaVoxels() &&
                               m_scene->GetVoxelVertexBuffer() &&
                               m_scene->GetVoxelIndexBuffer();
        if (hasVoxels && casters.web)
        {
            // The web cull writes every slot, voxel sections included, into the regular list (Scene::DrawWebVoxels).
            casters.webVoxels = true;
        }
        else if (hasVoxels)
        {
            casters.regularCount = m_scene->GetArenaSlotBase();
            casters.voxelCount = casters.meshCount - casters.regularCount;
        }

        if (casters.web)
            return casters;

        casters.masks = casters.regularCount > 0 && m_scene->MayHaveAlphaCutCasters();

        const ClusterCullPipelines clusterPipelines{m_clusterTraversePassInfo.get(), m_clusterEmitPassInfo.get()};
        const bool streamedVertices = m_scene->HasClusterStreamedVertices();
        const bool verticesReadable = !streamedVertices ||
                                      (m_scene->GetClusterPositionBuffer() && m_scene->GetClusterAttributeBuffer());
        casters.clusters = casters.meshCount > 0 &&
                           Settings::Get<SceneSettings>().shadow_lod_bias > 0.0f &&
                           m_scene->IsClusterTraversalActive(RHII.GetFrameIndex(), clusterPipelines) &&
                           verticesReadable;
        casters.clusterPull = casters.clusters && streamedVertices;
        return casters;
    }

    uint32_t ShadowPass::SunViewCount() const
    {
        const size_t cascades = std::min({static_cast<size_t>(m_cascadeCount),
                                          m_textures.size(),
                                          m_tints.size(),
                                          m_cascades.size(),
                                          m_cascadePlanes.size()});
        const size_t drawn = UsesFixedBounds(Settings::Get<SceneSettings>()) ? std::min<size_t>(cascades, 1) : cascades;
        return static_cast<uint32_t>(drawn);
    }

    ShadowPass::ShadowView ShadowPass::MakeSunView(uint32_t cascade) const
    {
        ShadowView view{};
        view.viewProj = m_cascades[cascade];
        view.planes = m_cascadePlanes[cascade];
        view.texelSizeWorld = GetCascadeTexelSizeWorld(cascade);
        view.depth = m_textures[cascade];
        view.tint = m_tints[cascade];
        view.depthTileSize = view.depth->GetWidth();
        view.tintTileSize = view.tint->GetWidth();
        view.clear = true;
        view.name = "Cascade_" + std::to_string(cascade);
        return view;
    }

    ShadowPass::ShadowView ShadowPass::MakeLocalView(uint32_t index) const
    {
        ShadowView view{};
        view.tile = LocalTile(index);
        view.viewProj = LocalMatrix(view.tile);
        view.planes = ExtractFrustumPlanes(view.viewProj);
        view.texelSizeWorld = LocalTexelSize(view.tile);
        view.depth = m_localAtlas;
        view.tint = m_localTint;
        view.depthTileSize = kLocalTile;
        view.tintTileSize = kLocalTile;
        view.clear = index == 0; // the first tile clears the whole atlas
        view.name = "LocalShadow_" + std::to_string(view.tile);
        return view;
    }

    void ShadowPass::RenderView(CommandBuffer *cmd, const ShadowView &view, const CasterSet &casters)
    {
        const bool useClusters = casters.clusters && view.texelSizeWorld > 0.0f;
        const bool clusterPull = useClusters && casters.clusterPull;
        if (casters.meshCount > 0)
            CullCasters(cmd, view, useClusters);

        Attachment attachment = m_attachments[0];
        attachment.image = view.depth;
        attachment.loadOp = view.clear ? PE_LOAD_OP_CLEAR : PE_LOAD_OP_LOAD;
        cmd->BeginPass(1, &attachment, view.name);
        SetShadowTile(cmd, view.tile, view.depthTileSize);

        if (casters.meshCount > 0)
        {
            cmd->BindPipeline(clusterPull ? *m_clusterPullPassInfo : *m_passInfo);
            SetShadowDepthBias(cmd);
            PushView(cmd, view.viewProj);
            DrawSolidCasters(cmd, casters, clusterPull);
        }

        if (casters.webVoxels || casters.voxelCount > 0)
        {
            cmd->BindPipeline(*m_voxelPassInfo);
            SetShadowDepthBias(cmd);
            PushView(cmd, view.viewProj);
            DrawVoxelCasters(cmd, casters);
        }

        DrawHingeCasters(cmd, view);
        if (casters.masks)
            DrawMaskedCasters(cmd, view, clusterPull);

        cmd->EndPass();

        // Lighting reads the tint maps only on frames they were drawn (PushConstants_Lighting::shadow_tint).
        if (view.tint && m_scene->HasTransparentMeshes() && casters.regularCount > 0)
            DrawTints(cmd, view, casters);
    }

    void ShadowPass::PushView(CommandBuffer *cmd, const mat4 &viewProj) const
    {
        PushConstants_Shadows constants{};
        constants.vp = viewProj;
        constants.jointsCount = static_cast<uint32_t>(m_scene->GetMaxJointCount());
        cmd->SetConstants(constants);
        cmd->PushConstants();
    }

    void ShadowPass::CullCasters(CommandBuffer *cmd, const ShadowView &view, bool useClusters)
    {
        // The cull also drops set_visible(false) casters, so it runs with frustum culling off too, against planes
        // that keep everything (n = 0, d = 1).
        std::array<vec4, 6> planes = view.planes;
        if (!Settings::Get<SceneSettings>().frustum_culling)
            planes.fill(vec4(0.0f, 0.0f, 0.0f, 1.0f));

        ClusterCullPipelines clusterPipelines{};
        if (useClusters)
            clusterPipelines = {m_clusterTraversePassInfo.get(), m_clusterEmitPassInfo.get()};

        m_scene->DispatchShadowCull(cmd,
                                    m_cullPassInfo.get(),
                                    planes.data(),
                                    m_maskEnabled,
                                    view.texelSizeWorld,
                                    clusterPipelines);
    }

    void ShadowPass::DrawSolidCasters(CommandBuffer *cmd, const CasterSet &casters, bool clusterPull)
    {
        cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
        if (!clusterPull)
            cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());

        m_scene->BindDrawIdBuffer(cmd);
        if (casters.web)
        {
            m_scene->DrawWebShadowCasters(cmd, false);
            return;
        }

        if (casters.regularCount == 0)
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        cmd->DrawIndexedIndirectCount(m_scene->GetShadowIndirectRegular(frame),
                                      0,
                                      m_scene->GetShadowCullCounters(frame),
                                      kShadowRegularCounter * sizeof(uint32_t),
                                      m_scene->GetIndirectCapacity());
    }

    void ShadowPass::DrawVoxelCasters(CommandBuffer *cmd, const CasterSet &casters)
    {
        const uint32_t frame = RHII.GetFrameIndex();
        cmd->BindIndexBuffer(m_scene->GetVoxelIndexBuffer(), 0, PE_INDEX_TYPE_UINT16);
        cmd->BindVertexBuffer(m_scene->GetVoxelVertexBuffer(), 0);
        if (casters.webVoxels)
        {
            m_scene->DrawWebVoxels(cmd, m_scene->GetShadowIndirectRegular(frame));
            return;
        }

        cmd->DrawIndexedIndirectCount(m_scene->GetShadowIndirectVoxels(frame),
                                      0,
                                      m_scene->GetShadowCullCounters(frame),
                                      kShadowVoxelCounter * sizeof(uint32_t),
                                      casters.voxelCount);
    }

    void ShadowPass::DrawHingeCasters(CommandBuffer *cmd, const ShadowView &view)
    {
        HingeField *hinges = m_scene->GetHingeField();
        if (!hinges || !hinges->Ready() || !hinges->CastsShadows() || !m_hingePassInfo)
            return;

        Descriptor *set = GetFrameSet(*m_hingePassInfo);
        set->SetBuffer(0, hinges->GetBuffer());
        set->Update();

        PushConstants_HingeShadow constants{};
        constants.vp = view.viewProj;
        constants.time = hinges->GetClock();
        constants.generation = hinges->GetGeneration();

        cmd->BindPipeline(*m_hingePassInfo);
        SetShadowDepthBias(cmd);

        const auto drawRange = [&](uint32_t first, uint32_t count, uint32_t)
        {
            constants.base = first;
            cmd->SetConstants(constants);
            cmd->PushConstants();
            cmd->Draw(HingeField::kNearVertices, count, 0, 0);
        };
        hinges->ForEachVisible(view.planes, GetActiveScene()->GetActiveCamera()->GetPosition(), drawRange);
    }

    void ShadowPass::DrawMaskedCasters(CommandBuffer *cmd, const ShadowView &view, bool clusterPull)
    {
        const uint32_t frame = RHII.GetFrameIndex();
        const uint32_t capacity = m_scene->GetIndirectCapacity();
        Buffer *indirect = m_scene->GetShadowIndirectMask(frame);
        Buffer *counters = m_scene->GetShadowCullCounters(frame);

        cmd->BindPipeline(clusterPull ? *m_alphaCutPullPassInfo : *m_alphaCutPassInfo);
        SetShadowDepthBias(cmd);
        cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
        if (!clusterPull)
            cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());

        m_scene->BindDrawIdBuffer(cmd);
        PushView(cmd, view.viewProj);
        cmd->DrawIndexedIndirectCount(indirect, 0, counters, kShadowAlphaCutCounter * sizeof(uint32_t), capacity);

        m_masks.Draw(cmd, *m_scene, indirect, counters, kShadowAlphaCutCounter, capacity, true, &view.viewProj);
    }

    void ShadowPass::DrawTints(CommandBuffer *cmd, const ShadowView &view, const CasterSet &casters)
    {
        Attachment attachment = m_tintAttachment;
        attachment.image = view.tint;
        attachment.loadOp = view.clear ? PE_LOAD_OP_CLEAR : PE_LOAD_OP_LOAD;
        cmd->BeginPass(1, &attachment, "Tint_" + std::to_string(view.tile));
        SetShadowTile(cmd, view.tile, view.tintTileSize);

        cmd->BindPipeline(*m_tintPassInfo);
        PushView(cmd, view.viewProj);
        cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
        cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
        m_scene->BindDrawIdBuffer(cmd);

        if (casters.web)
        {
            m_scene->DrawWebShadowCasters(cmd, true);
        }
        else
        {
            const uint32_t frame = RHII.GetFrameIndex();
            cmd->DrawIndexedIndirectCount(m_scene->GetShadowIndirectTint(frame),
                                          0,
                                          m_scene->GetShadowCullCounters(frame),
                                          kShadowTintCounter * sizeof(uint32_t),
                                          casters.regularCount);
        }

        cmd->EndPass();
    }

    void ShadowPass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;

        const uint32_t targetCascades =
            m_cascadeCount > 0u ? m_cascadeCount : DesiredShadowCascadeCount(m_pendingCascadeCount);
        const uint32_t targetMapSize = m_shadowMapSize > 0u ? m_shadowMapSize : DesiredShadowMapSize();

        if (m_cascadeCount == targetCascades &&
            m_shadowMapSize == targetMapSize &&
            HasLiveResources() &&
            m_uniforms.size() == RHII.GetFrameSlotCount())
        {
            return;
        }

        if (!RebuildResources(targetCascades, targetMapSize))
            return;

        if (m_cascadeCount > 0u && m_shadowMapSize > 0u)
        {
            auto &gs = Settings::Get<SceneSettings>();
            if (gs.num_cascades == 0u)
                gs.num_cascades = m_cascadeCount;
            if (gs.shadow_map_size == 0u)
                gs.shadow_map_size = m_shadowMapSize;
        }
    }

    void ShadowPass::DestroyResources()
    {
        m_masks.Clear();
        CommandBuffer::ClearFramebufferCache();

        DestroyShadowResourceVectors(m_textures, m_tints, m_uniforms);

        Sampler::Destroy(m_sampler);
        m_sampler = nullptr;

        m_cascades.clear();
        m_cascadePlanes.clear();
        m_viewZ = vec4(0.0f);
        m_texelSizeWorld = vec4(0.0f);
        m_cascadeCount = 0;
        m_shadowMapSize = 0;
        m_attachments.clear();
        m_scene = nullptr;
    }

    void ShadowPass::Destroy()
    {
        DestroyResources();
        DestroyLocalTargets();
        m_localAllocationFailed = false;
        RetireDesktopPassInfos();
    }
} // namespace pe
