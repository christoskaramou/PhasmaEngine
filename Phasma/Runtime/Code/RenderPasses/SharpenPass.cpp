#include "SharpenPass.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Render/SceneRendererHost.h"
#include "TonemapPass.h"
#include "TAAPass.h"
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
        m_passInfo->pCompShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Sharpen/RCAS.hlsl", .entryPoint = "main", .stage = PE_SHADER_STAGE_COMPUTE, .defines = std::vector<Define>{}});
        m_passInfo->Update();
    }

    void SharpenPass::CreateUniforms(CommandBuffer *cmd)
    {
        UpdateDescriptorSets();
    }

    void SharpenPass::UpdateDescriptorSets()
    {
        TonemapPass *tonemap = GetGlobalComponent<TonemapPass>();
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        Image *taaResolved = GetGlobalComponent<TAAPass>()->GetResolvedImage();
        Image *resolved = (SceneUsesHDR() || !taaResolved) ? tonemap->GetResolvedImage() : taaResolved;
        Image *displayRT = rs->GetDisplayRT();
        m_inputImage = resolved;
        if (!resolved)
            return;

        for (uint32_t i = 0; i < RHII.GetSwapchainImageCount(); i++)
        {
            auto &descriptors = m_passInfo->GetDescriptors(i);
            if (!descriptors.empty())
            {
                Descriptor *dset = descriptors[0];
                dset->SetImageView(0, resolved->GetSRV());
                dset->SetImageView(1, displayRT->GetUAV(0));
                dset->Update();
            }
        }
    }

    void SharpenPass::Update()
    {
        Image *taaResolved = GetGlobalComponent<TAAPass>()->GetResolvedImage();
        Image *input = (SceneUsesHDR() || !taaResolved) ? GetGlobalComponent<TonemapPass>()->GetResolvedImage() : taaResolved;
        if (input != m_inputImage)
            UpdateDescriptorSets();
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
        if (!m_inputImage)
            return;

        Image *output = RequireActiveSceneRendererHost().GetDisplayRT();
        builder.ReadCompute(m_inputImage);
        builder.WriteCompute(output);
    }

    void SharpenPass::ExecutePass(CommandBuffer *cmd)
    {
        if (!m_inputImage)
            return;

        auto &gSettings = ActivePostProcessProfile();

        SceneRendererHost *rs = &RequireActiveSceneRendererHost();
        Image *output = rs->GetDisplayRT();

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
