#include "GridPass.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Camera/Camera.h"
#include "Render/SceneRendererHost.h"
#include "RenderPasses/FullscreenPass.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    void GridPass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        // An analytic overlay after post-processing: it has no mesh velocity for TAA/blur and
        // must retain pixel-sized lines when the scene is rendered below native resolution.
        m_viewportRT = rs->GetDisplayRT();
        m_depthRT = rs->GetDepthStencilTarget("depthStencil");
        m_scene = nullptr;

        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].image = m_viewportRT;
        m_attachments[0].loadOp = PE_LOAD_OP_LOAD;
        m_attachments[0].storeOp = PE_STORE_OP_STORE;
    }

    void GridPass::UpdatePassInfo()
    {
        // Lines blend over the image and leave its alpha alone.
        BlendState blend = BlendState::Default;
        blend.srcAlphaBlendFactor = PE_BLEND_FACTOR_ZERO;
        blend.dstAlphaBlendFactor = PE_BLEND_FACTOR_ONE;

        m_passInfo->blendEnable = true;
        ConfigureFullscreenPass(*m_passInfo,
                                "Grid_pipeline",
                                Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Utilities/GridPS.hlsl",
                                                .entryPoint = "mainPS",
                                                .stage = PE_SHADER_STAGE_FRAGMENT}),
                                m_viewportRT->GetFormat(),
                                blend);
    }

    void GridPass::CreateUniforms(CommandBuffer *cmd)
    {
        UpdateDescriptorSets();
    }

    void GridPass::UpdateDescriptorSets()
    {
        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); ++i)
        {
            const auto &sets = m_passInfo->GetDescriptors(i);
            PE_ERROR_IF(sets.empty() || !sets[0], "GridPass: descriptor set 0 was not reflected");
            auto *DSet = sets[0];
            DSet->SetImageView(1, m_depthRT->GetSRV(), m_depthRT->GetSampler());
            DSet->Update();
        }
    }

    void GridPass::Update()
    {
        Scene &scene = *GetActiveScene();
        uint32_t frame = RHII.GetFrameIndex();
        auto &sets = m_passInfo->GetDescriptors(frame);
        if (!sets.empty())
        {
            Descriptor *setUniforms = sets[0];
            setUniforms->SetBuffer(0, scene.GetUniforms(frame));
            setUniforms->Update();
        }
    }

    void GridPass::DeclareInputs(RGBuilder &builder)
    {
        builder.Read(m_depthRT);
    }

    void GridPass::ExecutePass(CommandBuffer *cmd)
    {
        PE_ERROR_IF(m_scene == nullptr, "Scene was not set");

        struct PushConstants_Grid
        {
            vec2 projJitter;
            vec2 padding;
        } constants{};

        if (!m_scene->GetCameras().empty())
            constants.projJitter = m_scene->GetActiveCamera()->GetProjJitter();

        cmd->BeginDebugRegion("GridPass");
        cmd->BeginPass(1, m_attachments.data(), "GridPass");
        cmd->BindPipeline(*m_passInfo);
        cmd->SetConstants(constants);
        cmd->PushConstants();
        DrawFullscreen(cmd, *m_viewportRT);
        cmd->EndPass();
        cmd->EndDebugRegion();

        m_scene = nullptr;
    }

    void GridPass::Resize(uint32_t width, uint32_t height)
    {
        Init();
        UpdateDescriptorSets();
    }

    void GridPass::Destroy()
    {
    }
} // namespace pe
