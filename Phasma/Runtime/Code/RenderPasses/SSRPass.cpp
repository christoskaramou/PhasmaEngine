#include "SSRPass.h"
#include "ScreenProbePass.h"
#include "API/Buffer.h"
#include "Render/SceneRenderTargets.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Camera/Camera.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Render/SceneRenderGraph.h"
#include "Render/SceneRendererHost.h"
#include "RenderPasses/LightPass.h"
#include "Skybox/Skybox.h"

namespace pe
{
    void SSRPass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        if (!m_ultraPass)
        {
            m_ultraPass = std::make_shared<PassInfo>();
            m_reducePass = std::make_shared<PassInfo>();
        }

        m_viewportRT = rs->GetRenderTarget("viewport");
        m_normalRT = rs->GetRenderTarget("normal");
        m_depth = rs->GetDepthStencilTarget("depthStencil");
        m_srmRT = rs->GetRenderTarget("srm");
        m_albedoRT = rs->GetRenderTarget("albedo");
        m_transparencyRT = rs->GetRenderTarget("transparency");
        m_frameImage = rs->CreateFSSampledImage(m_viewportRT);
        m_aoRT = ActiveAmbientOcclusionTarget(*rs, ActivePostProcessProfile());

        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].image = m_viewportRT;
        m_attachments[0].loadOp = PE_LOAD_OP_LOAD;
        m_attachments[0].storeOp = PE_STORE_OP_STORE;

        m_reflectionUBs.resize(RHII.GetFrameSlotCount());
    }

    void SSRPass::UpdatePassInfo()
    {
        SetupGraphics(*m_passInfo, false);
        SetupGraphics(*m_ultraPass, true);
        m_reducePass->name = "SSRDepth";
        m_reducePass->pCompShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/SSR/SSRDepth.hlsl",
                                                    .entryPoint = "mainCS",
                                                    .stage = PE_SHADER_STAGE_COMPUTE,
                                                    .defines = std::vector<Define>{}});
        m_reducePass->Update();
    }

    std::vector<PassInfo *> SSRPass::GetPassInfos() noexcept
    {
        return {m_passInfo.get(), m_ultraPass.get(), m_reducePass.get()};
    }

    void SSRPass::SetupGraphics(PassInfo &pass, bool ultra)
    {
        pass.name = ultra ? "ssr_ultra_pipeline" : "ssr_pipeline";
        pass.pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Common/Quad.hlsl", .entryPoint = "mainVS", .stage = PE_SHADER_STAGE_VERTEX, .defines = std::vector<Define>{}});
        std::vector<Define> defines;
        if (ultra)
            defines.push_back(Define{"SSR_ULTRA", "1"});

        pass.pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/SSR/SSRPS.hlsl",
                                           .entryPoint = "mainPS",
                                           .stage = PE_SHADER_STAGE_FRAGMENT,
                                           .defines = defines});
        pass.dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        pass.cullMode = PE_CULL_MODE_NONE;
        pass.depthTestEnable = false;
        pass.depthWriteEnable = false;
        pass.colorBlendAttachments = {BlendState::Default};
        pass.colorFormats = {m_viewportRT->GetFormat()};
        if (ultra)
        {
            pass.colorBlendAttachments.resize(3, BlendState::Default);
            pass.colorFormats.resize(3, PE_FORMAT_R16G16B16A16_SFLOAT);
        }

        pass.Update();
    }

    void SSRPass::BindInputs(Descriptor *DSet, uint32_t i)
    {
        DSet->SetImageView(0, m_frameImage->GetSRV(), m_frameImage->GetSampler());
        DSet->SetImageView(1, m_depth->GetSRV(), m_depth->GetSampler());
        DSet->SetImageView(2, m_normalRT->GetSRV(), m_normalRT->GetSampler());
        DSet->SetImageView(3, m_srmRT->GetSRV(), m_srmRT->GetSampler());
        DSet->SetImageView(4, m_albedoRT->GetSRV(), m_albedoRT->GetSampler());
        DSet->SetBuffer(5, m_reflectionUBs[i]);
        DSet->SetImageView(9, m_transparencyRT->GetSRV(), m_transparencyRT->GetSampler());
    }

    void SSRPass::CreateUniforms(CommandBuffer *cmd)
    {
        for (auto &uniform : m_reflectionUBs)
        {
            uniform = Buffer::Create({
                .size = RHII.AlignUniform(sizeof(m_reflectionInput)),
                .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = "SSR_UB_Reflection_buffer",
            });
            uniform->Map();
            uniform->Zero();
            uniform->Flush();
            uniform->Unmap();
        }

        UpdateDescriptorSets();
    }

    void SSRPass::UpdateDescriptorSets()
    {
        m_camera = nullptr;
        m_environmentBound = false;
        if (!m_transparencyRT)
        {
            m_boundEnvironment.clear();
            return;
        }

        m_boundEnvironment.assign(RHII.GetFrameSlotCount(), {});

        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); ++i)
        {
            auto *DSet = m_passInfo->GetDescriptors(i)[0];
            BindInputs(DSet, i);

            // Commit the whole set together: after resize the old AO sampler in binding 8 is no longer valid.
            BindEnvironment(i);
        }
    }

    // LightPass's cubemap, BRDF LUT and AO target (SSRPS.hlsl bindings 6-8), so a hit can remove its cubemap specular.
    bool SSRPass::BindEnvironment(uint32_t frame)
    {
        SceneRendererHost &renderer = RequireActiveSceneRendererHost();
        Image *cube = renderer.GetSkyBox().GetCubeMap();
        Image *lut = renderer.GetIBL_LUT();
        if (!cube || !lut || frame >= m_boundEnvironment.size())
            return false;

        Image *ao = m_aoRT ? m_aoRT : m_albedoRT; // AO flags 0 leave the stand-in unread
        BoundEnvironment &bound = m_boundEnvironment[frame];
        if (bound.cube == cube && bound.lut == lut && bound.ao == ao)
            return true;

        auto *DSet = m_passInfo->GetDescriptors(frame)[0];
        DSet->SetImageView(6, cube->GetSRV(), cube->GetSampler());
        DSet->SetImageView(7, lut->GetSRV(), lut->GetSampler());
        DSet->SetImageView(8, ao->GetSRV(), ao->GetSampler());
        DSet->Update();

        bound = {cube, lut, ao};
        return true;
    }

    bool SSRPass::NeedsScreenBounce()
    {
        const auto &settings = Settings::Get<SceneSettings>();
        if (!settings.global_illumination || !(settings.gi_intensity > 0.f))
            return false;

        if (SceneUsesWebProfile() || RHII.GetApi() == PE_GRAPHICS_API_WEBGPU)
            return false;

        const auto *scene = GetActiveScene();
        auto *lighting = GetGlobalComponent<LightOpaquePass>();
        return scene && scene->GetMeshCount() && lighting && !lighting->GetBakedProbes();
    }

    void SSRPass::Update()
    {
        auto &gSettings = ActivePostProcessProfile();
        if (RequireActiveSceneRendererHost().IsPassEnabled(SceneRenderGraphPassId::SSR))
        {
            m_aoRT = ActiveAmbientOcclusionTarget(RequireActiveSceneRendererHost(), gSettings);
            m_environmentBound = BindEnvironment(RHII.GetFrameIndex());

            // LightPass's PassUBO IBL, IBL_intensity, fog and ssao values (SSRPS.hlsl cb_env)
            const auto &sceneSettings = Settings::Get<SceneSettings>();
            const float iblIntensity = gSettings.IBL_intensity * std::clamp(ActivePostProcessBlend().IBL, 0.0f, 1.0f);
            const float aoFlags = static_cast<float>(EncodeAmbientOcclusionFlags(gSettings, m_aoRT));

            Camera *camera = GetActiveScene()->GetActiveCamera();
            const bool live = RequireActiveSceneRendererHost().IsPassEnabled(SceneRenderGraphPassId::GlobalIllumination);
            const bool bounce = !live && NeedsScreenBounce();
            const float intensity = bounce ? std::clamp(sceneSettings.gi_intensity, 0.f, 16.f) : 0.f;
            m_reflectionInput[0][0] = vec4(camera->GetPosition(), intensity);
            m_reflectionInput[0][1] = vec4(camera->GetFront(), 1.0f);
            m_reflectionInput[0][2] = vec4(gSettings.IBL ? iblIntensity : 0.0f,
                                           sceneSettings.fog && !sceneSettings.atmosphere ? sceneSettings.fog_density : 0.0f,
                                           sceneSettings.fog_start,
                                           aoFlags);

            const bool ultra = gSettings.ssr && ResolveQualityTier(gSettings.ssr_quality) == QualityTier::Ultra;
            const bool stochastic = ultra && RequireActiveSceneRendererHost().IsPassEnabled(SceneRenderGraphPassId::TAA);
            m_velocity = RequireActiveSceneRendererHost().GetRenderTarget("velocity");
            m_ultra = ultra;
            if (m_ultra && !m_near4)
                AllocateUltra();
            else if (!m_ultra && m_near4)
                ReleaseUltra(true);

            const float phase = stochastic ? static_cast<float>((RHII.GetFrameCounter() & 1023u) + 1u) : 0.f;
            m_reflectionInput[0][3] = vec4(static_cast<float>(EffectiveSSRMaxSteps(gSettings)),
                                           EffectiveSSRThickness(gSettings), phase, m_velocity ? 1.f : 0.f);
            m_reflectionInput[1] = camera->GetProjection();
            m_reflectionInput[2] = camera->GetView();
            m_reflectionInput[3] = camera->GetInvProjection();

            m_reflectionInput[4] = m_view * camera->GetInvView();

            BufferRange range{};
            range.data = &m_reflectionInput;
            range.size = sizeof(m_reflectionInput);
            range.offset = 0;
            m_reflectionUBs[RHII.GetFrameIndex()]->Copy(1, &range, false);
        }
    }

    void SSRPass::DeclareInputs(RGBuilder &builder)
    {
        // The frame copy that the reflection rays sample.
        builder.Barrier(m_viewportRT, PE_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_READ);
        builder.Read(m_normalRT);
        builder.Barrier(m_depth, PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        PE_STAGE_FRAGMENT_SHADER | PE_STAGE_COMPUTE_SHADER, PE_ACCESS_SHADER_SAMPLED_READ);
        if (Image *velocity = RequireActiveSceneRendererHost().GetRenderTarget("velocity"))
            builder.Read(velocity);

        auto *probes = GetGlobalComponent<ScreenProbePass>();
        if (probes && RequireActiveSceneRendererHost().IsPassEnabled(SceneRenderGraphPassId::ScreenProbes))
        {
            if (Image *irradiance = probes->GetIrradiance())
                builder.Read(irradiance);
        }

        builder.Read(m_srmRT);
        builder.Read(m_albedoRT);

        if (m_transparencyRT)
            builder.Read(m_transparencyRT);

        if (Image *ao = ActiveAmbientOcclusionTarget(RequireActiveSceneRendererHost(), ActivePostProcessProfile()))
            builder.Read(ao);
    }

    void SSRPass::AllocateUltra()
    {
        auto create = [&](const char *name, uint32_t tile)
        {
            ImageDesc desc{};
            desc.width = (m_depth->GetWidth() + tile - 1) / tile;
            desc.height = (m_depth->GetHeight() + tile - 1) / tile;
            desc.format = tile == 1 ? PE_FORMAT_R16G16B16A16_SFLOAT : PE_FORMAT_R32_SFLOAT;
            desc.usage = PE_IMAGE_USAGE_SAMPLED |
                         (tile == 1 ? PE_IMAGE_USAGE_COLOR_ATTACHMENT : PE_IMAGE_USAGE_STORAGE);
            desc.name = name;
            Image *image = Image::Create(desc);
            image->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
            if (tile == 1)
                image->CreateRTV();
            else
                image->CreateUAV(PE_IMAGE_VIEW_TYPE_2D, 0);

            return image;
        };

        m_near4 = create("SSR_Near4", 4);
        m_near16 = create("SSR_Near16", 16);
        m_near64 = create("SSR_Near64", 64);
        for (uint32_t i = 0; i < 2; ++i)
        {
            m_radiance[i] = create("SSR_Radiance", 1);
            m_surface[i] = create("SSR_Surface", 1);
        }
    }

    void SSRPass::ReleaseUltra(bool defer)
    {
        m_camera = nullptr;
        m_ultra = false;
        for (Image **slot : {&m_near4, &m_near16, &m_near64, &m_radiance[0], &m_radiance[1], &m_surface[0], &m_surface[1]})
        {
            if (!*slot)
                continue;

            if (defer)
            {
                RHII.AddToDeletionQueue([image = std::exchange(*slot, nullptr)]() mutable
                                        { Image::Destroy(image); });
            }
            else
            {
                Image::Destroy(*slot);
                *slot = nullptr;
            }
        }
    }

    void SSRPass::BuildHierarchy(CommandBuffer *cmd)
    {
        auto *set = m_reducePass->GetDescriptors(RHII.GetFrameIndex())[0];
        set->SetImageView(0, m_depth->GetSRV());
        set->SetImageView(1, m_near4->GetUAV(0));
        set->SetImageView(2, m_near16->GetUAV(0));
        set->SetImageView(3, m_near64->GetUAV(0));
        set->Update();

        for (Image *image : {m_near4, m_near16, m_near64})
        {
            cmd->ImageBarrier({.image = image, .layout = PE_IMAGE_LAYOUT_GENERAL, .stageFlags = PE_STAGE_COMPUTE_SHADER, .accessMask = PE_ACCESS_SHADER_WRITE});
        }

        cmd->BindPipeline(*m_reducePass);
        const auto &projection = m_reflectionInput[1];
        const uint32_t forward = projection[3][3] != 0.f && projection[2][2] > 0.f;
        cmd->SetConstants(forward);
        cmd->PushConstants();
        cmd->Dispatch(m_near64->GetWidth(), m_near64->GetHeight(), 1);

        for (Image *image : {m_near4, m_near16, m_near64, m_radiance[1 - m_write], m_surface[1 - m_write]})
        {
            cmd->ImageBarrier({.image = image, .layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, .stageFlags = PE_STAGE_FRAGMENT_SHADER, .accessMask = PE_ACCESS_SHADER_SAMPLED_READ});
        }

        for (Image *image : {m_radiance[m_write], m_surface[m_write]})
        {
            cmd->ImageBarrier({.image = image, .layout = PE_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL, .stageFlags = PE_STAGE_COLOR_ATTACHMENT_OUTPUT, .accessMask = PE_ACCESS_COLOR_ATTACHMENT_WRITE});
        }
    }

    float SSRPass::BindUltra(uint32_t frame)
    {
        auto *set = m_ultraPass->GetDescriptors(frame)[0];
        BindInputs(set, frame);
        auto &bound = m_boundEnvironment[frame];
        set->SetImageView(6, bound.cube->GetSRV(), bound.cube->GetSampler());
        set->SetImageView(7, bound.lut->GetSRV(), bound.lut->GetSampler());
        set->SetImageView(8, bound.ao->GetSRV(), bound.ao->GetSampler());
        set->SetImageView(10, m_near4->GetSRV());
        set->SetImageView(11, m_near16->GetSRV());
        set->SetImageView(12, m_radiance[1 - m_write]->GetSRV());
        set->SetImageView(13, m_surface[1 - m_write]->GetSRV());
        set->SetImageView(14, (m_velocity ? m_velocity : m_albedoRT)->GetSRV());

        auto *probes = GetGlobalComponent<ScreenProbePass>();
        const auto &settings = Settings::Get<SceneSettings>();
        const bool enabled = settings.global_illumination &&
                             RequireActiveSceneRendererHost().IsPassEnabled(SceneRenderGraphPassId::ScreenProbes);
        Image *local = nullptr;
        if (enabled && probes && !probes->GetData().reset &&
            probes->GetData().frame == RHII.GetFrameCounter())
            local = probes->GetIrradiance();

        set->SetImageView(15, (local ? local : m_albedoRT)->GetSRV());
        set->SetImageView(16, m_near64->GetSRV());
        set->Update();
        return local ? std::clamp(settings.gi_intensity, 0.f, 16.f) : 0.f;
    }

    bool SSRPass::AdvanceHistory()
    {
        auto *scene = GetActiveScene();
        auto *camera = scene->GetActiveCamera();
        const auto frame = RHII.GetFrameCounter();
        const bool consecutive = m_lastFrame + 1 == frame && m_camera == camera;
        const bool sameScene = m_scene == scene && m_generation == scene->GetGeneration();
        const bool continuous = dot(m_front, camera->GetFront()) > 0.866f &&
                                length(m_position - camera->GetPosition()) < 2.f;
        const bool sameProjection = m_projection == camera->GetProjectionNoJitter();

        m_camera = camera;
        m_scene = scene;
        m_generation = scene->GetGeneration();
        m_lastFrame = frame;
        m_front = camera->GetFront();
        m_position = camera->GetPosition();
        m_projection = camera->GetProjectionNoJitter();
        m_view = camera->GetView();
        return consecutive && sameScene && continuous && sameProjection;
    }

    void SSRPass::ExecutePass(CommandBuffer *cmd)
    {
        if (!m_environmentBound)
            return;

        ImageBarrierInfo frameBarrier{};
        frameBarrier.image = m_frameImage;
        frameBarrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        frameBarrier.stageFlags = PE_STAGE_FRAGMENT_SHADER;
        frameBarrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;

        cmd->BeginDebugRegion("SSRPass");
        cmd->CopyImage(m_viewportRT, m_frameImage);
        cmd->ImageBarrier(frameBarrier);

        struct SSRBlendPC
        {
            float blend;
            uint32_t historyValid;
            float probeIntensity;
            uint32_t linearColor;
        };
        SSRBlendPC pc{};
        pc.blend = ActivePostProcessProfile().ssr ? ActivePostProcessBlend().ssr : 0.f;
        pc.linearColor = SceneUsesLinearColor() ? 1u : 0u;

        Attachment targets[3] = {m_attachments[0]};
        if (m_ultra)
        {
            BuildHierarchy(cmd);
            pc.probeIntensity = BindUltra(RHII.GetFrameIndex());
            pc.historyValid = AdvanceHistory() ? 1u : 0u;
            targets[1].image = m_radiance[m_write];
            targets[2].image = m_surface[m_write];
            for (int i = 1; i < 3; ++i)
            {
                targets[i].loadOp = PE_LOAD_OP_DONT_CARE;
                targets[i].storeOp = PE_STORE_OP_STORE;
            }

            m_write ^= 1u;
        }

        cmd->BeginPass(m_ultra ? 3 : 1, targets, "SSR");
        cmd->BindPipeline(m_ultra ? *m_ultraPass : *m_passInfo);
        cmd->SetConstants(pc);
        cmd->PushConstants();
        cmd->SetViewport(0.f, 0.f, m_viewportRT->GetWidth_f(), m_viewportRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_viewportRT->GetWidth(), m_viewportRT->GetHeight());
        cmd->Draw(3, 1, 0, 0);
        cmd->EndPass();

        cmd->EndDebugRegion();
    }

    void SSRPass::Resize(uint32_t width, uint32_t height)
    {
        ReleaseUltra(false);
        Image::Destroy(m_frameImage);
        Init();
        UpdateDescriptorSets();
    }

    void SSRPass::Destroy()
    {
        ReleaseUltra(false);
        Image::Destroy(m_frameImage);

        m_ultraPass.reset();
        m_reducePass.reset();

        for (auto &uniform : m_reflectionUBs)
            Buffer::Destroy(uniform);
    }
} // namespace pe
