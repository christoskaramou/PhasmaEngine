#include "SSRPass.h"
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
#include "Render/SceneRendererHost.h"
#include "RenderPasses/LightPass.h"
#include "Skybox/Skybox.h"

namespace pe
{
    void SSRPass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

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
        m_passInfo->name = "ssr_pipeline";
        m_passInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Common/Quad.hlsl", .entryPoint = "mainVS", .stage = PE_SHADER_STAGE_VERTEX, .defines = std::vector<Define>{}});
        m_passInfo->pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/SSR/SSRPS.hlsl", .entryPoint = "mainPS", .stage = PE_SHADER_STAGE_FRAGMENT, .defines = std::vector<Define>{}});
        m_passInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        m_passInfo->cullMode = PE_CULL_MODE_NONE;
        m_passInfo->depthTestEnable = false;
        m_passInfo->depthWriteEnable = false;
        m_passInfo->colorBlendAttachments = {BlendState::Default};
        m_passInfo->colorFormats = {m_viewportRT->GetFormat()};
        m_passInfo->Update();
    }

    void SSRPass::CreateUniforms(CommandBuffer *cmd)
    {
        for (auto &uniform : m_reflectionUBs)
        {
            uniform = Buffer::Create({
                .size = RHII.AlignUniform(4 * sizeof(mat4)),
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
            DSet->SetImageView(0, m_frameImage->GetSRV(), m_frameImage->GetSampler());
            DSet->SetImageView(1, m_depth->GetSRV(), m_depth->GetSampler());
            DSet->SetImageView(2, m_normalRT->GetSRV(), m_normalRT->GetSampler());
            DSet->SetImageView(3, m_srmRT->GetSRV(), m_srmRT->GetSampler());
            DSet->SetImageView(4, m_albedoRT->GetSRV(), m_albedoRT->GetSampler());
            DSet->SetBuffer(5, m_reflectionUBs[i]);
            DSet->SetImageView(9, m_transparencyRT->GetSRV(), m_transparencyRT->GetSampler());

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

    void SSRPass::Update()
    {
        auto &gSettings = ActivePostProcessProfile();
        if (gSettings.ssr)
        {
            m_aoRT = ActiveAmbientOcclusionTarget(RequireActiveSceneRendererHost(), gSettings);
            m_environmentBound = BindEnvironment(RHII.GetFrameIndex());

            // LightPass's PassUBO IBL, IBL_intensity, fog and ssao values (SSRPS.hlsl cb_env)
            const auto &sceneSettings = Settings::Get<SceneSettings>();
            const float iblIntensity = gSettings.IBL_intensity * std::clamp(ActivePostProcessBlend().IBL, 0.0f, 1.0f);
            const float aoFlags = static_cast<float>(EncodeAmbientOcclusionFlags(gSettings, m_aoRT));

            Camera *camera = GetActiveScene()->GetActiveCamera();
            m_reflectionInput[0][0] = vec4(camera->GetPosition(), 1.0f);
            m_reflectionInput[0][1] = vec4(camera->GetFront(), 1.0f);
            m_reflectionInput[0][2] = vec4(gSettings.IBL ? iblIntensity : 0.0f,
                                           sceneSettings.fog ? sceneSettings.fog_density : 0.0f,
                                           sceneSettings.fog_start,
                                           aoFlags);
            m_reflectionInput[0][3] = vec4(static_cast<float>(EffectiveSSRMaxSteps(gSettings)),
                                           EffectiveSSRThickness(gSettings), 0.0f, 0.0f);
            m_reflectionInput[1] = camera->GetProjection();
            m_reflectionInput[2] = camera->GetView();
            m_reflectionInput[3] = camera->GetInvProjection();

            BufferRange range{};
            range.data = &m_reflectionInput;
            range.size = sizeof(m_reflectionInput);
            range.offset = 0;
            m_reflectionUBs[RHII.GetFrameIndex()]->Copy(1, &range, false);
        }
    }

    void SSRPass::DeclareInputs(RGBuilder &builder)
    {
        builder.Read(m_normalRT);
        builder.Read(m_depth);
        builder.Read(m_srmRT);
        builder.Read(m_albedoRT);

        if (m_transparencyRT)
            builder.Read(m_transparencyRT);

        if (Image *ao = ActiveAmbientOcclusionTarget(RequireActiveSceneRendererHost(), ActivePostProcessProfile()))
            builder.Read(ao);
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
            uint32_t linearColor;
        };
        SSRBlendPC pc{};
        pc.blend = ActivePostProcessBlend().ssr;
        pc.linearColor = SceneUsesLinearColor() ? 1u : 0u;

        cmd->BeginPass(1, m_attachments.data(), "SSR");
        cmd->BindPipeline(*m_passInfo);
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
        Image::Destroy(m_frameImage);
        Init();
        UpdateDescriptorSets();
    }

    void SSRPass::Destroy()
    {
        Image::Destroy(m_frameImage);

        for (auto &uniform : m_reflectionUBs)
            Buffer::Destroy(uniform);
    }
} // namespace pe
