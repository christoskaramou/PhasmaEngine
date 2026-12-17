#include "SharpenPass.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Render/SceneRenderGraph.h"
#include "Render/SceneRendererHost.h"
#include "TonemapPass.h"
#include "TAAPass.h"
#include "UpsamplePass.h"
#include "Render/SceneRenderTargets.h"

namespace pe
{
    SharpenPass::SharpenPass()
    {
    }

    SharpenPass::~SharpenPass()
    {
    }

    void SharpenPass::Init()
    {
    }

    void SharpenPass::UpdatePassInfo()
    {
        m_passInfo->name = "Sharpen_Pipeline";
        ShaderDesc desc{};
        desc.sourcePath = Path::RuntimeAssets + "Shaders/Sharpen/RCAS.hlsl";
        desc.entryPoint = "main";
        desc.stage = PE_SHADER_STAGE_COMPUTE;
        if (RequireActiveSceneRendererHost().GetDisplayRT()->GetFormat() == PE_FORMAT_R16G16B16A16_SFLOAT)
            desc.defines.push_back({"HDR_DISPLAY", "1"});

        m_passInfo->pCompShader = Shader::Create(desc);
        m_passInfo->Update();
    }

    void SharpenPass::CreateUniforms(CommandBuffer *cmd)
    {
        UpdateDescriptorSets();
    }

    // The LDR image the frame's resolve wrote for this pass to sharpen into display: tonemapped scene colour in HDR,
    // else the target of whichever resolve ran, TAA or the spatial upscale (one or the other, never both).
    Image *SharpenPass::ResolveInput() const
    {
        if (SceneUsesHDR())
            return GetGlobalComponent<TonemapPass>()->GetResolvedImage();

        if (RequireActiveSceneRendererHost().IsPassEnabled(SceneRenderGraphPassId::TAA))
            return GetGlobalComponent<TAAPass>()->GetResolvedImage();

        return GetGlobalComponent<UpsamplePass>()->GetResolvedImage();
    }

    void SharpenPass::UpdateDescriptorSets()
    {
        m_boundViews.assign(RHII.GetFrameSlotCount(), {});
    }

    void SharpenPass::Update()
    {
    }

    void SharpenPass::Destroy()
    {
    }

    void SharpenPass::Resize(uint32_t width, uint32_t height)
    {
        UpdateDescriptorSets();
    }

    void SharpenPass::DeclareInputs(RGBuilder &builder)
    {
        Image *input = ResolveInput();
        if (!input)
            return;

        Image *output = RequireActiveSceneRendererHost().GetDisplayRT();
        builder.ReadCompute(input);
        builder.WriteCompute(output);
    }

    void SharpenPass::ExecutePass(CommandBuffer *cmd)
    {
        Image *input = ResolveInput();
        if (!input)
            return;

        Image *output = RequireActiveSceneRendererHost().GetDisplayRT();
        const uint32_t frame = RHII.GetFrameIndex();
        auto *srv = input->GetSRV();
        auto *uav = output->GetUAV(0);
        const auto views = std::make_pair(srv->GetUniqueId(), uav->GetUniqueId());
        if (m_boundViews[frame] != views)
        {
            auto *set = m_passInfo->GetDescriptors(frame)[0];
            set->SetImageView(0, srv);
            set->SetImageView(1, uav);
            set->Update();
            m_boundViews[frame] = views;
        }

        auto &gSettings = ActivePostProcessProfile();

        struct PushConstants
        {
            float sharpness;
            float blend;
        };
        PushConstants pc{};
        pc.sharpness = gSettings.cas_sharpness;
        pc.blend = ActivePostProcessBlend().cas_sharpening;

        cmd->BeginDebugRegion("RCAS");
        cmd->BindPipeline(*m_passInfo);
        cmd->SetConstants(pc);
        cmd->PushConstants();
        uint32_t groupX = (output->GetWidth() + 7) / 8;
        uint32_t groupY = (output->GetHeight() + 7) / 8;
        cmd->Dispatch(groupX, groupY, 1);
        cmd->EndDebugRegion();
    }
} // namespace pe
