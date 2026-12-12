#include "BloomPass.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "API/Sampler.h"
#include "ECS/Context.h"
#include "Render/SceneRendererHost.h"
#include "Render/SceneRenderTargets.h"

namespace pe
{
    namespace
    {
        constexpr unsigned resolve = 4;
        constexpr unsigned composite = 5;
        constexpr const char *names[] = {"Bloom_BrightFilter", "Bloom_Down2", "Bloom_Down3", "Bloom_Down4", "Bloom_Resolve", "Bloom_Composite"};

        Image *CreateBloomTarget(Image *source, unsigned stage)
        {
            ImageDesc desc{};
            desc.name = names[stage];
            desc.format = source->GetFormat();
            desc.width = (source->GetWidth() + 1) / 2;
            desc.height = (source->GetHeight() + 1) / 2;
            desc.usage = PE_IMAGE_USAGE_COLOR_ATTACHMENT | PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_TRANSFER_SRC;
            Image *target = Image::Create(desc);
            target->CreateRTV();
            target->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);

            SamplerDesc sampler = Sampler::CreateInfoInit();
            sampler.anisotropyEnable = false;
            sampler.addressModeU = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sampler.addressModeV = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            target->SetSampler(Sampler::Create(sampler, names[stage]));
            Settings::Get<SceneSettings>().rendering_images.push_back(target);
            return target;
        }

        template <unsigned Stage>
        Image *StageOutput()
        {
            return GetGlobalComponent<BloomStage<Stage>>()->Output();
        }
    } // namespace

    void BloomPass::Init()
    {
        Image *scene = RequireActiveSceneRendererHost().GetRenderTarget("hdrDisplay");
        if (m_stage == resolve)
            m_inputs = {StageOutput<0>(), StageOutput<1>(), StageOutput<2>(), StageOutput<3>()};
        else if (m_stage == 0)
            m_inputs = {scene};
        else
        {
            using Source = Image *(*)();
            constexpr Source previous[] = {StageOutput<0>, StageOutput<1>, StageOutput<2>, nullptr, StageOutput<4>};
            m_inputs = {previous[m_stage - 1]()};
        }

        Image *source = m_stage == resolve ? scene : m_inputs.front();
        m_output = m_stage == composite ? scene : CreateBloomTarget(source, m_stage);
        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].image = m_output;
        if (m_stage == composite)
            m_attachments[0].loadOp = PE_LOAD_OP_LOAD;
    }

    void BloomPass::UpdatePassInfo()
    {
        constexpr const char *files[] = {"BrightFilterPS", "DownsamplePS", "DownsamplePS", "DownsamplePS", "ResolvePS", "CompositePS"};
        m_passInfo->name = names[m_stage];
        m_passInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Common/Quad.hlsl",
                                                  .entryPoint = "mainVS",
                                                  .stage = PE_SHADER_STAGE_VERTEX});
        m_passInfo->pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Bloom/" + files[m_stage] + ".hlsl",
                                                  .entryPoint = "mainPS",
                                                  .stage = PE_SHADER_STAGE_FRAGMENT});
        m_passInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        m_passInfo->cullMode = PE_CULL_MODE_NONE;
        m_passInfo->blendEnable = m_stage == composite;
        m_passInfo->colorBlendAttachments = {m_stage == composite ? BlendState::AdditiveColor : BlendState::Default};
        m_passInfo->colorFormats = {m_output->GetFormat()};
        m_passInfo->depthTestEnable = false;
        m_passInfo->depthWriteEnable = false;
        m_passInfo->stencilTestEnable = false;
        m_passInfo->Update();
    }

    void BloomPass::CreateUniforms(CommandBuffer *)
    {
        UpdateDescriptorSets();
    }

    void BloomPass::UpdateDescriptorSets()
    {
        for (uint32_t i = 0; i < RHII.GetSwapchainImageCount(); i++)
        {
            auto *set = m_passInfo->GetDescriptors(i)[0];
            for (uint32_t j = 0; j < m_inputs.size(); ++j)
                set->SetImageView(j, m_inputs[j]->GetSRV(), m_inputs[j]->GetSampler());

            set->Update();
        }
    }

    void BloomPass::DeclareInputs(RGBuilder &builder)
    {
        for (Image *input : m_inputs)
            builder.Read(input);
    }

    void BloomPass::ExecutePass(CommandBuffer *cmd)
    {
        cmd->BeginPass(1, m_attachments.data(), names[m_stage]);
        cmd->BindPipeline(*m_passInfo);
        cmd->SetViewport(0.f, 0.f, m_output->GetWidth_f(), m_output->GetHeight_f());
        cmd->SetScissor(0, 0, m_output->GetWidth(), m_output->GetHeight());

        if (m_stage == 0 || m_stage >= resolve)
        {
            auto &profile = ActivePostProcessProfile();
            const float blend = std::clamp(ActivePostProcessBlend().bloom, 0.0f, 1.0f);
            const float threshold = SceneUsesHDR() ? 1.f : 0.75f;
            cmd->SetConstantAt(0, m_stage == 0 ? threshold : profile.bloom_range);
            cmd->SetConstantAt(1, profile.bloom_strength * blend);
            cmd->PushConstants();
        }

        cmd->Draw(3, 1, 0, 0);
        cmd->EndPass();
    }

    void BloomPass::Resize(uint32_t, uint32_t)
    {
        Destroy();
        Init();
        UpdateDescriptorSets();
    }

    void BloomPass::Destroy()
    {
        if (m_stage != composite)
            DestroySceneRenderTarget(m_output);
        m_output = nullptr;
        m_inputs.clear();
    }
} // namespace pe
