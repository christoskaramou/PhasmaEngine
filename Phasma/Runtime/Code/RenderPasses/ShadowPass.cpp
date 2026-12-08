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

        Image *CreateShadowDepthTexture(uint32_t index, uint32_t mapSize)
        {
            ImageDesc desc{};
            desc.format = RHII.GetDepthFormat();
            desc.width = mapSize;
            desc.height = mapSize;
            desc.usage = PE_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT |
                         PE_IMAGE_USAGE_SAMPLED |
                         PE_IMAGE_USAGE_TRANSFER_DST;
            desc.clearColor = vec4(Color::Depth, Color::Stencil, 0.0f, 1.0f);
            desc.name = "ShadowMap_" + std::to_string(index);

            Image *texture = Image::Create(desc);
            try
            {
                texture->SetClearColor(desc.clearColor);
                texture->CreateRTV();
                texture->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
            }
            catch (...)
            {
                Image::Destroy(texture);
                throw;
            }

            return texture;
        }

        Image *CreateShadowTintTexture(uint32_t index, uint32_t mapSize)
        {
            ImageDesc desc{};
            desc.format = PE_FORMAT_R16G16B16A16_SFLOAT;
            desc.width = std::max(1u, mapSize / 2u);
            desc.height = desc.width;
            desc.usage = PE_IMAGE_USAGE_COLOR_ATTACHMENT | PE_IMAGE_USAGE_SAMPLED;
            desc.clearColor = vec4(1.0f, 1.0f, 1.0f, Color::Depth);
            desc.name = "ShadowTint_" + std::to_string(index);

            Image *tint = Image::Create(desc);
            try
            {
                tint->SetClearColor(desc.clearColor);
                tint->CreateRTV();
                tint->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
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
                uniforms.size() < RHII.GetSwapchainImageCount())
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
        bool PassNeedsShadowRebuild(const PassT *pass, uint32_t cascades, uint32_t shadowMapSize)
        {
            return pass && pass->IsInitialized() && pass->NeedsShadowVariantRebuild(cascades, shadowMapSize);
        }

        template <class PassT>
        void PickPassBuiltShadowConfig(const PassT *pass, uint32_t &cascades, uint32_t &mapSize)
        {
            if (!pass || !pass->IsInitialized())
                return;

            if (cascades == 0u && pass->GetBuiltShadowCascades() > 0u)
                cascades = pass->GetBuiltShadowCascades();

            if (mapSize == 0u && pass->GetBuiltShadowMapSize() > 0u)
                mapSize = pass->GetBuiltShadowMapSize();
        }

        template <class PassT, class StageT>
        bool PreparePassShadowVariant(PassT *pass,
                                      bool needed,
                                      uint32_t cascades,
                                      uint32_t shadowMapSize,
                                      const ShadowPass::ShadowResourceView &shadowView,
                                      StageT &staged)
        {
            if (!needed || !pass || !pass->IsInitialized())
                return true;

            return pass->PrepareShadowVariant(cascades, shadowMapSize, staged, &shadowView);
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

        template <class PassT, class StageT>
        void CommitPassShadowVariant(const char *passLabel, PassT *pass, StageT &staged, bool shadowRebuilt)
        {
            if (!pass || !pass->IsInitialized())
                return;

            if (staged.active)
            {
                pass->CommitShadowVariant(staged);
                return;
            }

            if (shadowRebuilt)
                RefreshShadowConsumerDescriptors(passLabel, pass);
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

        m_uniforms.resize(RHII.GetSwapchainImageCount());
    }

    void ShadowPass::UpdatePassInfo()
    {
        m_maskEnabled = ShadowMasksEnabled();
        const std::vector<Define> defines = m_maskEnabled ? std::vector<Define>{{"PE_GENERATED_MASK", "1"}}
                                                          : std::vector<Define>{};
        m_passInfo->name = "shadows_pipeline";
        m_passInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Shadows/ShadowsVS.hlsl",
                                                  .entryPoint = "mainVS",
                                                  .stage = PE_SHADER_STAGE_VERTEX,
                                                  .defines = defines});
        m_passInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR, PE_DYNAMIC_STATE_DEPTH_BIAS};
        m_passInfo->cullMode = PE_CULL_MODE_NONE;
        m_passInfo->depthFormat = RHII.GetDepthFormat();
        m_passInfo->depthBiasEnable = true;
        m_passInfo->depthBiasConstantFactor = Settings::Get<SceneSettings>().depth_bias[0];
        m_passInfo->depthBiasClamp = Settings::Get<SceneSettings>().depth_bias[1];
        m_passInfo->depthBiasSlopeFactor = Settings::Get<SceneSettings>().depth_bias[2];
        m_passInfo->Update();

        if (!SceneUsesWebProfile())
        {
            if (!m_clusterPullPassInfo)
                m_clusterPullPassInfo = std::make_shared<PassInfo>();
            std::vector<Define> pullDefines = defines;
            pullDefines.push_back(Define{"PE_CLUSTER_VERTEX_PULL", "1"});
            m_clusterPullPassInfo->name = "shadows_cluster_pull_pipeline";
            m_clusterPullPassInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Shadows/ShadowsVS.hlsl",
                                                                 .entryPoint = "mainVS",
                                                                 .stage = PE_SHADER_STAGE_VERTEX,
                                                                 .defines = pullDefines});
            m_clusterPullPassInfo->dynamicStates = m_passInfo->dynamicStates;
            m_clusterPullPassInfo->cullMode = m_passInfo->cullMode;
            m_clusterPullPassInfo->depthFormat = m_passInfo->depthFormat;
            m_clusterPullPassInfo->depthBiasEnable = m_passInfo->depthBiasEnable;
            m_clusterPullPassInfo->depthBiasConstantFactor = m_passInfo->depthBiasConstantFactor;
            m_clusterPullPassInfo->depthBiasClamp = m_passInfo->depthBiasClamp;
            m_clusterPullPassInfo->depthBiasSlopeFactor = m_passInfo->depthBiasSlopeFactor;
            m_clusterPullPassInfo->Update();
        }
        else if (m_clusterPullPassInfo)
        {
            Shader::Destroy(m_clusterPullPassInfo->pVertShader);
            m_clusterPullPassInfo.reset();
        }

        // Packed-voxel shadow caster: same depth-only state, but its VS unpacks position from the
        // packed voxel vertex stream (the stock ShadowsVS expects PositionUvVertex and cannot read it).
        if (!m_voxelPassInfo)
            m_voxelPassInfo = std::make_shared<PassInfo>();
        m_voxelPassInfo->name = "shadows_voxel_pipeline";
        m_voxelPassInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Voxel/VoxelShadowVS.hlsl", .entryPoint = "mainVS", .stage = PE_SHADER_STAGE_VERTEX, .defines = std::vector<Define>{}});
        m_voxelPassInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR, PE_DYNAMIC_STATE_DEPTH_BIAS};
        m_voxelPassInfo->cullMode = PE_CULL_MODE_NONE;
        m_voxelPassInfo->depthFormat = RHII.GetDepthFormat();
        m_voxelPassInfo->depthBiasEnable = true;
        m_voxelPassInfo->depthBiasConstantFactor = Settings::Get<SceneSettings>().depth_bias[0];
        m_voxelPassInfo->depthBiasClamp = Settings::Get<SceneSettings>().depth_bias[1];
        m_voxelPassInfo->depthBiasSlopeFactor = Settings::Get<SceneSettings>().depth_bias[2];
        m_voxelPassInfo->Update();

        if (!SceneUsesWebProfile())
        {
            if (!m_hingePassInfo)
                m_hingePassInfo = std::make_shared<PassInfo>();
            m_hingePassInfo->name = "shadows_hinge_pipeline";
            ShaderDesc hingeVS{};
            hingeVS.sourcePath = Path::RuntimeAssets + "Shaders/Field/HingeShadowVS.hlsl";
            hingeVS.entryPoint = "mainVS";
            hingeVS.stage = PE_SHADER_STAGE_VERTEX;
            m_hingePassInfo->pVertShader = Shader::Create(hingeVS);
            m_hingePassInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT,
                                              PE_DYNAMIC_STATE_SCISSOR,
                                              PE_DYNAMIC_STATE_DEPTH_BIAS};
            m_hingePassInfo->cullMode = PE_CULL_MODE_NONE;
            m_hingePassInfo->depthFormat = RHII.GetDepthFormat();
            m_hingePassInfo->depthBiasEnable = true;
            m_hingePassInfo->depthBiasConstantFactor = Settings::Get<SceneSettings>().depth_bias[0];
            m_hingePassInfo->depthBiasClamp = Settings::Get<SceneSettings>().depth_bias[1];
            m_hingePassInfo->depthBiasSlopeFactor = Settings::Get<SceneSettings>().depth_bias[2];
            m_hingePassInfo->Update();
        }

        if (!m_cullPassInfo)
            m_cullPassInfo = std::make_shared<PassInfo>();
        m_cullPassInfo->name = "shadow_cull_pipeline";
        m_cullPassInfo->pCompShader =
            Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Compute/ShadowCullCS.hlsl",
                            .entryPoint = "mainCS",
                            .stage = PE_SHADER_STAGE_COMPUTE,
                            .defines = std::vector<Define>{}});
        m_cullPassInfo->Update();

        if (!SceneUsesWebProfile())
        {
            if (!m_clusterTraversePassInfo)
                m_clusterTraversePassInfo = std::make_shared<PassInfo>();
            m_clusterTraversePassInfo->name = "shadow_cluster_bvh_traverse_pipeline";
            m_clusterTraversePassInfo->pCompShader =
                Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Compute/ClusterBvhTraverseCS.hlsl",
                                .entryPoint = "mainCS",
                                .stage = PE_SHADER_STAGE_COMPUTE,
                                .defines = std::vector<Define>{}});
            m_clusterTraversePassInfo->Update();

            if (!m_clusterEmitPassInfo)
                m_clusterEmitPassInfo = std::make_shared<PassInfo>();
            m_clusterEmitPassInfo->name = "shadow_cluster_emit_pipeline";
            m_clusterEmitPassInfo->pCompShader =
                Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Compute/ClusterEmitCS.hlsl",
                                .entryPoint = "mainCS",
                                .stage = PE_SHADER_STAGE_COMPUTE,
                                .defines = std::vector<Define>{Define{"SHADOW", "1"}}});
            m_clusterEmitPassInfo->Update();
        }
        else
        {
            if (m_clusterTraversePassInfo)
            {
                Shader::Destroy(m_clusterTraversePassInfo->pCompShader);
                m_clusterTraversePassInfo.reset();
            }
            if (m_clusterEmitPassInfo)
            {
                Shader::Destroy(m_clusterEmitPassInfo->pCompShader);
                m_clusterEmitPassInfo.reset();
            }
        }

        if (m_maskEnabled)
            UpdateFallbackPassInfo();

        UpdateTintPassInfo();
        m_masks.Rebuild();
    }

    void ShadowPass::UpdateTintPassInfo()
    {
        if (!m_tintPassInfo)
            m_tintPassInfo = std::make_shared<PassInfo>();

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

    void ShadowPass::UpdateFallbackPassInfo()
    {
        if (!m_fallbackPassInfo)
            m_fallbackPassInfo = std::make_shared<PassInfo>();

        const std::vector<Define> defines{{"PE_GENERATED_MASK", "1"}, {"PE_MASK_FALLBACK", "1"}, {"VISIBILITY", "1"}};
        PassInfo &info = *m_fallbackPassInfo;
        info.name = "shadows_mask_fallback_pipeline";
        info.pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Shadows/ShadowsVS.hlsl",
                                           .entryPoint = "mainVS",
                                           .stage = PE_SHADER_STAGE_VERTEX,
                                           .defines = defines});
        info.pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Shadows/ShadowsVS.hlsl",
                                           .entryPoint = "mainLegacyPS",
                                           .stage = PE_SHADER_STAGE_FRAGMENT,
                                           .defines = defines});
        info.dynamicStates = m_passInfo->dynamicStates;
        info.cullMode = m_passInfo->cullMode;
        info.depthFormat = m_passInfo->depthFormat;
        info.depthTestEnable = true;
        info.depthWriteEnable = true;
        info.depthBiasEnable = true;
        info.depthBiasConstantFactor = m_passInfo->depthBiasConstantFactor;
        info.depthBiasClamp = m_passInfo->depthBiasClamp;
        info.depthBiasSlopeFactor = m_passInfo->depthBiasSlopeFactor;
        info.Update();
    }

    void ShadowPass::BindScene(PassInfo &info, Scene &scene)
    {
        const uint32_t frame = RHII.GetFrameIndex();
        const auto &sets = info.GetDescriptors(frame);
        if (sets.empty() || !sets[0])
            return;

        Descriptor *set = sets[0];
        set->SetBuffer(0, scene.GetUniforms(frame));
        set->SetBuffer(1, scene.GetMeshConstants());
        if (set->HasBinding(2))
            set->SetBuffer(2, scene.GetIndirectAll());
        if (set->HasBinding(3))
            set->SetBuffer(3, scene.GetOpenPBRSkinningBinding(frame));
        if (set->HasBinding(4))
            set->SetBuffer(4, scene.GetMaterialTable());
        Buffer *fallback = scene.GetBuffer();
        if (set->HasBinding(5))
            set->SetBuffer(5, fallback);
        if (set->HasBinding(6))
            set->SetBuffer(6, scene.GetClusterPositionBuffer() ? scene.GetClusterPositionBuffer() : fallback);
        if (set->HasBinding(7))
            set->SetBuffer(7, scene.GetClusterAttributeBuffer() ? scene.GetClusterAttributeBuffer() : fallback);
        if (set->HasBinding(8))
        {
            if (Buffer *lodUbo = scene.UpdateLodUniforms(frame))
                set->SetBuffer(8, lodUbo);
        }
        set->Update();
    }

    void ShadowPass::DrawTints(CommandBuffer *cmd, uint32_t cascade, const PushConstants_Shadows &pc, bool shadowCull,
                               uint32_t regularCount)
    {
        m_tintAttachment.image = m_tints[cascade];
        cmd->BeginPass(1, &m_tintAttachment, "Tint_" + std::to_string(cascade));
        cmd->SetViewport(0.f, 0.f, m_tints[cascade]->GetWidth_f(), m_tints[cascade]->GetHeight_f());
        cmd->SetScissor(0, 0, m_tints[cascade]->GetWidth(), m_tints[cascade]->GetHeight());
        cmd->BindPipeline(*m_tintPassInfo);
        cmd->SetConstants(pc);
        cmd->PushConstants();
        cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
        cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
        m_scene->BindDrawIdBuffer(cmd);

        // ShadowCullCS lists Transmission casters apart (counter 4); without the cull, the VS drops every other caster.
        if (shadowCull && SceneUsesWebProfile())
        {
            m_scene->DrawWebShadowCasters(cmd, true);
        }
        else if (shadowCull)
        {
            const uint32_t frame = RHII.GetFrameIndex();
            cmd->DrawIndexedIndirectCount(m_scene->GetShadowIndirectTint(frame),
                                          0,
                                          m_scene->GetShadowCullCounters(frame),
                                          4 * sizeof(uint32_t),
                                          regularCount);
        }
        else
        {
            cmd->DrawIndexedIndirect(m_scene->GetIndirectAll(), 0, regularCount);
        }

        cmd->EndPass();
    }

    void ShadowPass::DrawFallback(CommandBuffer *cmd, const PushConstants_Shadows &pc,
                                  Buffer *indirect, Buffer *counters, uint32_t counter, uint32_t capacity)
    {
        if (!SceneUsesOpenPBR() || m_scene->GetOpenPBRMaskModules().empty() || !m_fallbackPassInfo)
            return;

        const auto &settings = Settings::Get<SceneSettings>();
        cmd->BindPipeline(*m_fallbackPassInfo);
        cmd->SetDepthBias(settings.depth_bias[0], settings.depth_bias[1], settings.depth_bias[2]);
        cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
        cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
        m_scene->BindDrawIdBuffer(cmd);
        cmd->SetConstants(pc);
        cmd->PushConstants();
        if (counters)
            cmd->DrawIndexedIndirectCount(indirect, 0, counters, counter * sizeof(uint32_t), capacity);
        else
            cmd->DrawIndexedIndirect(indirect, 0, capacity);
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

            const uint32_t swapCount = RHII.GetSwapchainImageCount();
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

        auto *lightOpaque = GetGlobalComponent<LightOpaquePass>();
        auto *lightTransparent = GetGlobalComponent<LightTransparentPass>();
        auto *materialShade = GetGlobalComponent<MaterialShadePass>();
        auto *openpbrForward = GetGlobalComponent<OpenPBRForwardPass>();

        const bool opaqueNeeds = PassNeedsShadowRebuild(lightOpaque, desiredCascades, desiredMapSize);
        const bool transparentNeeds = PassNeedsShadowRebuild(lightTransparent, desiredCascades, desiredMapSize);
        const bool shadeNeeds = PassNeedsShadowRebuild(materialShade, desiredCascades, desiredMapSize);
        const bool forwardNeeds = PassNeedsShadowRebuild(openpbrForward, desiredCascades, desiredMapSize);

        if (!shadowNeedsRebuild && !opaqueNeeds && !transparentNeeds && !shadeNeeds && !forwardNeeds)
        {
            gs.num_cascades = desiredCascades;
            gs.shadow_map_size = desiredMapSize;
            m_pendingCascadeCount.reset();
            return;
        }

        uint32_t restoreCascades = m_cascadeCount;
        uint32_t restoreMapSize = m_shadowMapSize;
        if (restoreCascades == 0u || restoreMapSize == 0u)
        {
            PickPassBuiltShadowConfig(lightOpaque, restoreCascades, restoreMapSize);
            PickPassBuiltShadowConfig(lightTransparent, restoreCascades, restoreMapSize);
            PickPassBuiltShadowConfig(materialShade, restoreCascades, restoreMapSize);
            PickPassBuiltShadowConfig(openpbrForward, restoreCascades, restoreMapSize);
        }

        auto restoreAndAbort = [&]()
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
            restoreAndAbort();
            return;
        }

        const ShadowResourceView targetShadowView = MakeResourceView(stagedShadow.active ? &stagedShadow : nullptr);

        StagedLightingShadowVariant stagedOpaque;
        StagedLightingShadowVariant stagedTransparent;
        MaterialShadePass::StagedShadowVariant stagedShade;
        MaterialShadePass::StagedShadowVariant stagedForward;

        const bool variantsPrepared =
            PreparePassShadowVariant(lightOpaque,
                                     opaqueNeeds,
                                     desiredCascades,
                                     desiredMapSize,
                                     targetShadowView,
                                     stagedOpaque) &&
            PreparePassShadowVariant(lightTransparent,
                                     transparentNeeds,
                                     desiredCascades,
                                     desiredMapSize,
                                     targetShadowView,
                                     stagedTransparent) &&
            PreparePassShadowVariant(materialShade,
                                     shadeNeeds,
                                     desiredCascades,
                                     desiredMapSize,
                                     targetShadowView,
                                     stagedShade) &&
            PreparePassShadowVariant(openpbrForward,
                                     forwardNeeds,
                                     desiredCascades,
                                     desiredMapSize,
                                     targetShadowView,
                                     stagedForward);

        if (!variantsPrepared)
        {
            DiscardStagedResources(stagedShadow);
            restoreAndAbort();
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

        CommitPassShadowVariant("LightOpaquePass", lightOpaque, stagedOpaque, shadowNeedsRebuild);
        CommitPassShadowVariant("LightTransparentPass", lightTransparent, stagedTransparent, shadowNeedsRebuild);
        CommitPassShadowVariant("MaterialShadePass", materialShade, stagedShade, shadowNeedsRebuild);
        CommitPassShadowVariant("OpenPBRForwardPass", openpbrForward, stagedForward, shadowNeedsRebuild);

        if (shadowNeedsRebuild)
        {
            RefreshShadowConsumerDescriptors("RayTracingPass", GetGlobalComponent<RayTracingPass>());
            RefreshShadowConsumerDescriptors("ReflectionPass", GetGlobalComponent<ReflectionPass>());
        }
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

    void ShadowPass::Update()
    {
        auto &gSettings = Settings::Get<SceneSettings>();
        if (gSettings.shadows && HasLiveResources())
        {
            Camera *camera_main = GetActiveScene()->GetActiveCamera();
            CalculateCascades(camera_main);

            const uint32_t frame = RHII.GetFrameIndex();
            const uint32_t cascadeCount =
                std::min<uint32_t>(m_cascadeCount, static_cast<uint32_t>(m_cascades.size()));
            if (frame < m_uniforms.size() && m_uniforms[frame] && cascadeCount > 0u)
            {
                BufferRange range{};
                range.data = m_cascades.data();
                range.size = cascadeCount * sizeof(mat4);
                range.offset = 0;
                m_uniforms[frame]->Copy(1, &range, false);
            }

            Scene &scene = *GetActiveScene();
            m_masks.Update(scene);
            if (scene.GetMeshCount() > 0)
            {
                for (PassInfo *info : {m_passInfo.get(), m_clusterPullPassInfo.get(), m_voxelPassInfo.get(), m_fallbackPassInfo.get(), m_tintPassInfo.get()})
                {
                    if (info && info->pVertShader)
                        BindScene(*info, scene);
                }
            }
        }
    }

    void ShadowPass::DeclareInputs(RGBuilder &builder)
    {
        if (Scene *scene = GetActiveScene())
            builder.ReadBuffer(scene->GetOpenPBRSkinningBuffer(RHII.GetFrameIndex()));
    }

    void ShadowPass::DeclareOutputs(RGBuilder &builder)
    {
        for (auto *texture : m_textures)
        {
            if (!texture)
                continue;

            builder.OutputDepth(texture);
        }

        for (auto *tint : m_tints)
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

        auto &gSettings = Settings::Get<SceneSettings>();
        m_cascades.resize(cascades);
        m_cascadePlanes.resize(cascades);

        float cascadeSplits[8];

        float nearClip = camera->GetNearPlane();
        float farClip = std::max(gSettings.shadow_distance, nearClip + 1.0f);
        float clipRange = farClip - nearClip;
        // Fixed bounds: one shadow map over a world-space sphere (cascade 0; the rest are not drawn or sampled).
        const bool fixedBounds = gSettings.shadow_fixed_bounds && gSettings.shadow_bounds_radius > 0.0f;

        float minZ = nearClip;
        float maxZ = nearClip + clipRange;

        float range = maxZ - minZ;
        float ratio = maxZ / minZ;

        // Calculate split depths based on view camera frustum
        // Based on method presented in https://developer.nvidia.com/gpugems/GPUGems3/gpugems3_ch10.html
        for (uint32_t i = 0; i < cascades; i++)
        {
            float p = (i + 1) / static_cast<float>(cascades);
            float log = minZ * std::pow(ratio, p);
            float uniform = minZ + range * p;
            float lambda = std::clamp(gSettings.shadow_cascade_lambda, 0.0f, 1.0f);
            float d = lambda * (log - uniform) + uniform;
            cascadeSplits[i] = (d - nearClip) / clipRange;
        }

        // Calculate orthographic projection matrix for each cascade
        float lastSplitDist = 0.0;
        for (uint32_t i = 0; i < cascades; i++)
        {
            float splitDist = cascadeSplits[i];

            vec3 frustumCorners[8] = {
                vec3(-1.0f, +1.0f, 1.0f),
                vec3(+1.0f, +1.0f, 1.0f),
                vec3(+1.0f, -1.0f, 1.0f),
                vec3(-1.0f, -1.0f, 1.0f),
                vec3(-1.0f, +1.0f, 0.0f),
                vec3(+1.0f, +1.0f, 0.0f),
                vec3(+1.0f, -1.0f, 0.0f),
                vec3(-1.0f, -1.0f, 0.0f),
            };

            // Project frustum corners into world space, with the camera's own projection aspect: the display target can be
            // render-scaled (truncated) or replaced by the swapchain, and the editor's aspect modes letterbox it.
            const float aspect = camera->GetAspect();
            const vec3 position = camera->GetPosition();
            mat4 projection;
            if (camera->IsOrthographic())
            {
                const float halfHeight = std::max(0.001f, camera->GetOrthographicSize()) * 0.5f;
                const float halfWidth = halfHeight * aspect;
                projection = ortho(-halfWidth, halfWidth, -halfHeight, halfHeight, nearClip, farClip);
            }
            else
            {
                projection = perspective(camera->Fovy(), aspect, farClip, nearClip);
            }
            mat4 view = lookAt(position, position + camera->GetFront(), camera->WorldUp());
            mat4 invVP = inverse(projection * view);
            for (uint32_t i = 0; i < 8; i++)
            {
                vec4 invCorner = invVP * vec4(frustumCorners[i], 1.0f);
                frustumCorners[i] = invCorner / invCorner.w;
            }

            for (uint32_t i = 0; i < 4; i++)
            {
                vec3 dist = frustumCorners[i + 4] - frustumCorners[i];
                frustumCorners[i + 4] = frustumCorners[i] + (dist * splitDist);
                frustumCorners[i] = frustumCorners[i] + (dist * lastSplitDist);
            }

            // Get frustum center
            vec3 frustumCenter = vec3(0.0f);
            for (uint32_t i = 0; i < 8; i++)
            {
                frustumCenter += frustumCorners[i];
            }
            frustumCenter /= 8.0f;

            float radius = 0.0f;
            for (uint32_t i = 0; i < 8; i++)
            {
                float distance = length(frustumCorners[i] - frustumCenter);
                radius = max(radius, distance);
            }
            radius = std::ceil(radius * 16.0f) / 16.0f;
            if (fixedBounds)
            {
                frustumCenter = vec3(gSettings.shadow_bounds_x, gSettings.shadow_bounds_y, gSettings.shadow_bounds_z);
                radius = std::ceil(gSettings.shadow_bounds_radius * 16.0f) / 16.0f;
            }

            vec3 maxExtents = vec3(radius);
            vec3 minExtents = -maxExtents;

            auto &dirLights = GetActiveScene()->GetDirectionalLights();
            vec3 lightDir = vec3(0, -1, 0); // Default
            if (!dirLights.empty())
            {
                glm::quat rot = glm::quat(dirLights[0].rotation.w, dirLights[0].rotation.x, dirLights[0].rotation.y, dirLights[0].rotation.z);
                lightDir = rot * glm::vec3(0, 0, -1);
            }
            lightDir = glm::normalize(lightDir);
            vec3 lightUp = camera->WorldUp();
            if (std::abs(glm::dot(lightDir, glm::normalize(lightUp))) > 0.95f)
                lightUp = camera->WorldFront();

            const float texelSizeWorld = (radius * 2.0f) / static_cast<float>(std::max(1u, m_shadowMapSize));
            // Snap in a rotation-only light view: its origin is world-fixed, so the texel grid ignores camera motion.
            const mat4 lightRotation = lookAt(vec3(0.0f), lightDir, lightUp);
            vec4 centerLightSpace = lightRotation * vec4(frustumCenter, 1.0f);
            centerLightSpace.x = std::floor(centerLightSpace.x / texelSizeWorld) * texelSizeWorld;
            centerLightSpace.y = std::floor(centerLightSpace.y / texelSizeWorld) * texelSizeWorld;
            frustumCenter = vec3(inverse(lightRotation) * centerLightSpace);

            mat4 lightViewMatrix = lookAt(frustumCenter - (lightDir * radius), frustumCenter, lightUp);
            // Casters up to clipRange toward the light are kept (at least the sphere's diameter in fixed mode).
            const float casterRange = fixedBounds ? std::max(clipRange, 2.0f * radius) : clipRange;
            mat4 lightOrthoMatrix = ortho(minExtents.x, maxExtents.x,
                                          minExtents.y, maxExtents.y,
                                          maxExtents.z - minExtents.z, -casterRange);

            // Store split distance and matrix in cascade
            m_cascades[i] = lightOrthoMatrix * lightViewMatrix;
            m_cascadePlanes[i] = ExtractFrustumPlanes(m_cascades[i]);
            // Fixed bounds: every receiver takes cascade 0 (and never blends into the next).
            m_viewZ[i] = fixedBounds ? (i == 0 ? 1e30f : 0.0f) : camera->GetNearPlane() + splitDist * clipRange;
            m_texelSizeWorld[i] = texelSizeWorld;

            lastSplitDist = cascadeSplits[i];
        }
    }

    void ShadowPass::ClearDepths(CommandBuffer *cmd)
    {
        if (!m_textures.empty())
            cmd->ClearDepthStencils(m_textures);
    }

    void ShadowPass::ExecutePass(CommandBuffer *cmd)
    {
        PE_ERROR_IF(m_scene == nullptr, "Scene was not set");

        cmd->BeginDebugRegion("ShadowPass");

        if (!HasLiveResources())
        {
            cmd->EndDebugRegion();
            m_scene = nullptr;
            return;
        }

        if (m_scene->GetMeshCount() == 0)
        {
            ClearDepths(cmd);
        }
        else
        {
            PushConstants_Shadows pushConstants{};
            pushConstants.jointsCount = static_cast<uint32_t>(m_scene->GetMaxJointCount());

            const uint32_t frame = RHII.GetFrameIndex();
            const auto &gSettings = Settings::Get<SceneSettings>();

            // The cull also drops set_visible(false) casters, so it runs with frustum culling off too, against
            // planes that keep everything (n = 0, d = 1).
            const bool shadowCull = m_cullPassInfo && m_cullPassInfo->pCompShader;
            std::array<vec4, 6> keepAll{};
            keepAll.fill(vec4(0.f, 0.f, 0.f, 1.f));

            const uint32_t arenaBase = m_scene->GetArenaSlotBase();
            const bool web = SceneUsesWebProfile(); // per-slot caster draws (WebGPU RHI spec decision 9)
            const bool voxelsReady = m_scene->HasArenaVoxels() && m_scene->GetVoxelVertexBuffer() &&
                                     m_scene->GetVoxelIndexBuffer() && m_voxelPassInfo &&
                                     m_voxelPassInfo->pVertShader;
            // The web cull writes every slot, voxel sections included, into the regular list (Scene::DrawWebVoxels).
            const bool hasVoxels = !web && voxelsReady;
            const bool webVoxels = web && voxelsReady;
            const uint32_t meshCount = m_scene->GetMeshCount();
            const uint32_t regularCount = hasVoxels ? arenaBase : meshCount;
            const uint32_t voxelCount = hasVoxels ? meshCount - arenaBase : 0u;

            m_masks.Prepare(cmd, *m_scene);

            const bool pullPipelineReady = !web &&
                                           m_clusterPullPassInfo &&
                                           m_clusterPullPassInfo->pVertShader;
            const bool hasStreamedVerts = m_scene->HasClusterStreamedVertices();
            const ClusterCullPipelines shadowClusterPipelines{
                m_clusterTraversePassInfo.get(),
                m_clusterEmitPassInfo.get(),
            };
            const bool canUseClustersBase = shadowCull &&
                                            gSettings.shadow_lod_bias > 0.0f &&
                                            m_scene->IsClusterTraversalActive(RHII.GetFrameIndex(), shadowClusterPipelines) &&
                                            (!hasStreamedVerts || (pullPipelineReady &&
                                                                   m_scene->GetClusterPositionBuffer() &&
                                                                   m_scene->GetClusterAttributeBuffer()));

            const uint32_t cascades = std::min<uint32_t>(
                m_cascadeCount,
                static_cast<uint32_t>(std::min({m_textures.size(), m_tints.size(), m_cascades.size(), m_cascadePlanes.size()})));
            const bool fixedBounds = gSettings.shadow_fixed_bounds && gSettings.shadow_bounds_radius > 0.0f;
            for (uint32_t i = 0; i < cascades; i++)
            {
                if (fixedBounds && i > 0)
                    break; // one map over the fixed bounds; lighting never samples the others

                const float texelSizeWorld = GetCascadeTexelSizeWorld(i);
                const bool clusterTraversalActive = canUseClustersBase && texelSizeWorld > 0.0f;
                const bool useClusterPull = clusterTraversalActive && hasStreamedVerts;

                if (shadowCull)
                {
                    const vec4 *planes = gSettings.frustum_culling ? m_cascadePlanes[i].data() : keepAll.data();
                    const ClusterCullPipelines clusterPipelines =
                        clusterTraversalActive
                            ? ClusterCullPipelines{m_clusterTraversePassInfo.get(), m_clusterEmitPassInfo.get()}
                            : ClusterCullPipelines{};
                    m_scene->DispatchShadowCull(cmd,
                                                m_cullPassInfo.get(),
                                                planes,
                                                m_maskEnabled,
                                                texelSizeWorld,
                                                clusterPipelines);
                }

                pushConstants.vp = m_cascades[i];

                PassInfo &passInfo = useClusterPull ? *m_clusterPullPassInfo : *m_passInfo;
                Attachment &attachment = m_attachments[0];
                attachment.image = m_textures[i];

                cmd->BeginPass(1, m_attachments.data(), "Cascade_" + std::to_string(i));
                cmd->SetViewport(0.f, 0.f, attachment.image->GetWidth_f(), attachment.image->GetHeight_f());
                cmd->SetScissor(0, 0, attachment.image->GetWidth(), attachment.image->GetHeight());
                cmd->BindPipeline(passInfo);
                cmd->SetDepthBias(gSettings.depth_bias[0], gSettings.depth_bias[1], gSettings.depth_bias[2]);
                cmd->SetConstants(pushConstants);
                cmd->PushConstants();

                if (shadowCull)
                {
                    Buffer *regularIndirect = m_scene->GetShadowIndirectRegular(frame);
                    Buffer *voxelIndirect = m_scene->GetShadowIndirectVoxels(frame);
                    Buffer *counters = m_scene->GetShadowCullCounters(frame);

                    cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
                    if (!useClusterPull)
                        cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
                    m_scene->BindDrawIdBuffer(cmd);
                    if (web)
                        m_scene->DrawWebShadowCasters(cmd, false);
                    else if (regularCount > 0)
                        cmd->DrawIndexedIndirectCount(regularIndirect, 0, counters, 0, m_scene->GetIndirectCapacity());

                    if (webVoxels || (hasVoxels && voxelCount > 0))
                    {
                        cmd->BindPipeline(*m_voxelPassInfo);
                        cmd->SetDepthBias(gSettings.depth_bias[0], gSettings.depth_bias[1], gSettings.depth_bias[2]);
                        cmd->SetConstants(pushConstants);
                        cmd->PushConstants();
                        cmd->BindIndexBuffer(m_scene->GetVoxelIndexBuffer(), 0, PE_INDEX_TYPE_UINT16);
                        cmd->BindVertexBuffer(m_scene->GetVoxelVertexBuffer(), 0);
                        if (webVoxels)
                            m_scene->DrawWebVoxels(cmd, regularIndirect);
                        else
                            cmd->DrawIndexedIndirectCount(voxelIndirect, 0, counters, sizeof(uint32_t), voxelCount);

                        cmd->BindPipeline(passInfo);
                        cmd->SetDepthBias(gSettings.depth_bias[0], gSettings.depth_bias[1], gSettings.depth_bias[2]);
                    }
                }
                else
                {
                    cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
                    cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
                    m_scene->BindDrawIdBuffer(cmd);
                    if (regularCount > 0)
                        cmd->DrawIndexedIndirect(m_scene->GetIndirectAll(), 0, regularCount);

                    if (hasVoxels && voxelCount > 0)
                    {
                        cmd->BindPipeline(*m_voxelPassInfo);
                        cmd->SetDepthBias(gSettings.depth_bias[0], gSettings.depth_bias[1], gSettings.depth_bias[2]);
                        cmd->SetConstants(pushConstants);
                        cmd->PushConstants();
                        cmd->BindIndexBuffer(m_scene->GetVoxelIndexBuffer(), 0, PE_INDEX_TYPE_UINT16);
                        cmd->BindVertexBuffer(m_scene->GetVoxelVertexBuffer(), 0);
                        cmd->DrawIndexedIndirect(m_scene->GetIndirectAll(),
                                                 static_cast<size_t>(arenaBase) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE,
                                                 voxelCount);
                        cmd->BindPipeline(passInfo);
                        cmd->SetDepthBias(gSettings.depth_bias[0], gSettings.depth_bias[1], gSettings.depth_bias[2]);
                    }
                }
                HingeField *hinges = m_scene->GetHingeField();
                if (hinges && hinges->Ready() && hinges->CastsShadows() && m_hingePassInfo && m_hingePassInfo->pVertShader)
                {
                    Descriptor *set = m_hingePassInfo->GetDescriptors(frame)[0];
                    set->SetBuffer(0, hinges->GetBuffer());
                    set->Update();

                    PushConstants_HingeShadow hingeConstants{};
                    hingeConstants.vp = m_cascades[i];
                    hingeConstants.time = hinges->GetClock();
                    hingeConstants.generation = hinges->GetGeneration();

                    cmd->BindPipeline(*m_hingePassInfo);
                    cmd->SetDepthBias(gSettings.depth_bias[0], gSettings.depth_bias[1], gSettings.depth_bias[2]);
                    const vec3 eye = GetActiveScene()->GetActiveCamera()->GetPosition();
                    hinges->ForEachVisible(m_cascadePlanes[i], eye, [&](uint32_t first, uint32_t count, uint32_t)
                                           {
                        hingeConstants.base = first;
                        cmd->SetConstants(hingeConstants);
                        cmd->PushConstants();
                        cmd->Draw(HingeField::kNearVertices, count, 0, 0); });
                    cmd->BindPipeline(passInfo);
                    cmd->SetDepthBias(gSettings.depth_bias[0], gSettings.depth_bias[1], gSettings.depth_bias[2]);
                }

                // The cull lists generated-mask casters apart (counter 3); without it the replays walk every caster.
                Buffer *maskIndirect = shadowCull ? m_scene->GetShadowIndirectMask(frame)
                                                  : m_scene->GetIndirectAll();
                Buffer *maskCounters = shadowCull ? m_scene->GetShadowCullCounters(frame) : nullptr;
                const uint32_t maskCounter = 3u;
                if (regularCount > 0 && !web)
                {
                    DrawFallback(cmd, pushConstants, maskIndirect, maskCounters, maskCounter, regularCount);
                    m_masks.Draw(cmd, *m_scene, maskIndirect, maskCounters, maskCounter, regularCount, true, &m_cascades[i]);
                }

                cmd->EndPass();

                // Lighting reads the tint maps only on frames they were drawn (PushConstants_Lighting::shadow_tint).
                if (m_scene->HasTransmissionMeshes() && regularCount > 0)
                    DrawTints(cmd, i, pushConstants, shadowCull, regularCount);
            }
        }

        cmd->EndDebugRegion();

        m_scene = nullptr;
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
            m_uniforms.size() == RHII.GetSwapchainImageCount())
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

    std::array<vec4, 6> ShadowPass::ExtractFrustumPlanes(const mat4 &M)
    {
        // Gribb/Hartmann: extract rows from column-major GLM matrix, then combine.
        // For Vulkan depth [0, 1]:  near = row2, far = row3 - row2.
        vec4 row0 = {M[0][0], M[1][0], M[2][0], M[3][0]};
        vec4 row1 = {M[0][1], M[1][1], M[2][1], M[3][1]};
        vec4 row2 = {M[0][2], M[1][2], M[2][2], M[3][2]};
        vec4 row3 = {M[0][3], M[1][3], M[2][3], M[3][3]};

        std::array<vec4, 6> planes;
        planes[0] = row3 + row0; // left
        planes[1] = row3 - row0; // right
        planes[2] = row3 + row1; // bottom
        planes[3] = row3 - row1; // top
        planes[4] = row2;        // near
        planes[5] = row3 - row2; // far

        for (auto &p : planes)
        {
            float len = glm::length(vec3(p));
            if (len > 1e-6f)
                p /= len;
        }
        return planes;
    }

    bool ShadowPass::AABBInFrustum(const AABB &aabb, const std::array<vec4, 6> &planes)
    {
        for (const vec4 &p : planes)
        {
            // Positive vertex: component-wise pick the corner most along the plane normal.
            vec3 pv;
            pv.x = (p.x >= 0.f) ? aabb.max.x : aabb.min.x;
            pv.y = (p.y >= 0.f) ? aabb.max.y : aabb.min.y;
            pv.z = (p.z >= 0.f) ? aabb.max.z : aabb.min.z;
            if (glm::dot(vec3(p), pv) + p.w < 0.f)
                return false;
        }
        return true;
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
        if (m_clusterPullPassInfo)
        {
            Shader::Destroy(m_clusterPullPassInfo->pVertShader);
            m_clusterPullPassInfo.reset();
        }
        if (m_clusterTraversePassInfo)
        {
            Shader::Destroy(m_clusterTraversePassInfo->pCompShader);
            m_clusterTraversePassInfo.reset();
        }
        if (m_clusterEmitPassInfo)
        {
            Shader::Destroy(m_clusterEmitPassInfo->pCompShader);
            m_clusterEmitPassInfo.reset();
        }
    }
} // namespace pe
