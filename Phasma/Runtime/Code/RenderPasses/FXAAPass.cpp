#include "FXAAPass.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/Shader.h"
#include "Project/ProjectSelection.h"
#include "Render/SceneRenderGraph.h"
#include "Render/SceneRendererHost.h"
#include "Render/SceneRenderTargets.h"

namespace pe
{
    namespace
    {
        struct FXAABlendPC
        {
            float blend;
            float subpixel;
            float sourceTexelX;
            float sourceTexelY;
        };

        constexpr int kMaxFxaaSteps = 12;
        // Edge-search taps per preset, compiled in as FXAA_STEPS; 0 is the original fast path.
        constexpr int kFxaaPresetSteps[] = {0, 4, 8, kMaxFxaaSteps};
        constexpr float kFxaaPresetSubpixel[] = {0.0f, 0.5f, 0.75f, 1.0f};

        int EffectiveFxaaSteps(const PostProcessProfile &pp)
        {
            const QualityTier tier = ResolveQualityTier(pp.fxaa_quality);
            if (tier == QualityTier::Custom)
                return std::clamp(pp.fxaa_search_steps, 0, kMaxFxaaSteps);

            return kFxaaPresetSteps[static_cast<int>(tier)];
        }

        float EffectiveFxaaSubpixel(const PostProcessProfile &pp, bool stacked)
        {
            const QualityTier tier = ResolveQualityTier(pp.fxaa_quality);
            if (tier == QualityTier::Custom)
                return std::clamp(pp.fxaa_subpixel, 0.0f, 1.0f);

            // TAA already integrates subpixel coverage. Keep the preset edge search,
            // but limit the second smoothing pass; explicit Custom values win.
            const float preset = kFxaaPresetSubpixel[static_cast<int>(tier)];
            return stacked ? std::min(preset, 0.5f) : preset;
        }
    } // namespace

    bool FXAAPass::MatchesQuality(const PostProcessProfile &profile) const
    {
        return m_compiledSteps == EffectiveFxaaSteps(profile);
    }

    std::string FXAAQualityDetail(const PostProcessProfile &pp, bool stacked)
    {
        const int steps = EffectiveFxaaSteps(pp);
        if (!steps)
            return "Fast filter without edge search";

        return std::to_string(steps) + " steps, subpixel " + std::to_string(EffectiveFxaaSubpixel(pp, stacked));
    }

    void FXAAPass::Init()
    {
        m_failedVariant = {};

        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_viewportRT = SceneUsesHDR() ? rs->GetDisplayRT() : rs->GetViewportRT();
        m_frameImage = rs->CreateFSSampledImage(m_viewportRT);

        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].image = m_viewportRT;
    }

    void FXAAPass::UpdatePassInfo()
    {
        const auto createShader = [](int steps)
        {
            ShaderDesc desc{};
            desc.sourcePath = Path::RuntimeAssets + "Shaders/FXAA/FXAAPS.hlsl";
            desc.entryPoint = "mainPS";
            desc.stage = PE_SHADER_STAGE_FRAGMENT;
            desc.defines.push_back({"FXAA_STEPS", std::to_string(steps)});
            return Shader::Create(desc);
        };

#if !defined(PE_WEB)
        const auto bakeVariants = [&]()
        {
            if (!ReadRuntimeBakeWebShaders())
                return;

            for (int steps = 0; steps <= kMaxFxaaSteps; ++steps)
            {
                Shader *shader = createShader(steps);
                Shader::Destroy(shader);
            }
        };
        static std::once_flag bake;
        std::call_once(bake, bakeVariants);
#endif

        if (!m_passInfo->pFragShader)
            m_compiledSteps = EffectiveFxaaSteps(ActivePostProcessProfile());

        m_passInfo->name = "fxaa_pipeline";
        m_passInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Common/Quad.hlsl", .entryPoint = "mainVS", .stage = PE_SHADER_STAGE_VERTEX, .defines = std::vector<Define>{}});
        m_passInfo->pFragShader = createShader(m_compiledSteps);
        m_passInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        m_passInfo->cullMode = PE_CULL_MODE_NONE;
        m_passInfo->colorBlendAttachments = {BlendState::Default};
        m_passInfo->colorFormats = {m_viewportRT->GetFormat()};
        m_passInfo->depthTestEnable = false;
        m_passInfo->depthWriteEnable = false;
        m_passInfo->stencilTestEnable = false;
        m_passInfo->Update();
    }

    void FXAAPass::CreateUniforms(CommandBuffer *cmd)
    {
        UpdateDescriptorSets();
    }

    void FXAAPass::UpdateDescriptorSets()
    {
        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
        {
            auto *DSet = m_passInfo->GetDescriptors(i)[0];
            DSet->SetImageView(0, m_frameImage->GetSRV(), m_frameImage->GetSampler());
            DSet->Update();
        }
    }

    void FXAAPass::ExecutePass(CommandBuffer *cmd)
    {
        // The search length is compiled into the shader, so a tier change swaps the pipeline here.
        SwitchRenderPassVariant(*this,
                                m_compiledSteps,
                                EffectiveFxaaSteps(ActivePostProcessProfile()),
                                m_failedVariant);

        ImageBarrierInfo barrier{};
        barrier.image = m_frameImage;
        barrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.stageFlags = PE_STAGE_FRAGMENT_SHADER;
        barrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;

        cmd->BeginDebugRegion("FXAAPass");
        cmd->CopyImage(m_viewportRT, m_frameImage);
        cmd->ImageBarrier(barrier);

        FXAABlendPC pc{};
        const auto &blend = ActivePostProcessBlend();
        pc.blend = ActivePostProcessProfile().fxaa ? blend.fxaa : blend.taa;
        const bool stacked = RequireActiveSceneRendererHost().IsPassEnabled(SceneRenderGraphPassId::TAA);
        pc.subpixel = EffectiveFxaaSubpixel(ActivePostProcessProfile(), stacked);

        // After upscaling, a single live ray can cover several display pixels.
        // Scale subpixel coverage without changing the display-space edge search.
        if (Settings::Get<SceneSettings>().render_mode == RenderMode::LivePathTracing)
        {
            const auto *source = RequireActiveSceneRendererHost().GetViewportRT();
            pc.sourceTexelX = 1.f / source->GetWidth_f();
            pc.sourceTexelY = 1.f / source->GetHeight_f();
        }

        cmd->BeginPass(1, m_attachments.data(), "FXAA");
        cmd->BindPipeline(*m_passInfo);
        cmd->SetViewport(0.f, 0.f, m_viewportRT->GetWidth_f(), m_viewportRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_viewportRT->GetWidth(), m_viewportRT->GetHeight());
        cmd->SetConstants(pc);
        cmd->PushConstants();
        cmd->Draw(3, 1, 0, 0);
        cmd->EndPass();
        cmd->EndDebugRegion();
    }

    void FXAAPass::Resize(uint32_t width, uint32_t height)
    {
        Image::Destroy(m_frameImage);
        Init();
        UpdateDescriptorSets();
    }

    void FXAAPass::Destroy()
    {
        Image::Destroy(m_frameImage);
    }
} // namespace pe
