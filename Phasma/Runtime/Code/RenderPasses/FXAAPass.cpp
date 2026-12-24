#include "FXAAPass.h"
#include "API/Descriptor.h"
#include "API/RHI.h"
#include "Project/ProjectSelection.h"
#include "Render/SceneRenderGraph.h"
#include "Render/SceneRendererHost.h"
#include "Render/SceneRenderTargets.h"
#include "RenderPasses/FullscreenPass.h"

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
            if (!ReadRuntimeBakePlayerShaders())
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

        ConfigureFullscreenPass(*m_passInfo, "fxaa_pipeline", createShader(m_compiledSteps), m_viewportRT->GetFormat());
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
        // Without the setting this pass stands in for an unavailable TAA and takes its volume blend.
        const auto &profile = ActivePostProcessProfile();
        const auto &volume = ActivePostProcessBlend();
        const float blend = profile.fxaa ? volume.fxaa : volume.taa;
        if (blend <= 0.f)
            return;

        // The search length is compiled into the shader, so a tier change swaps the pipeline here.
        SwitchRenderPassVariant(*this,
                                m_compiledSteps,
                                EffectiveFxaaSteps(profile),
                                m_failedVariant);

        cmd->BeginDebugRegion("FXAAPass");
        CopyForSampling(cmd, m_viewportRT, m_frameImage);

        FXAABlendPC pc{};
        pc.blend = blend;
        const bool stacked = RequireActiveSceneRendererHost().IsPassEnabled(SceneRenderGraphPassId::TAA);
        pc.subpixel = EffectiveFxaaSubpixel(profile, stacked);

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
        cmd->SetConstants(pc);
        cmd->PushConstants();
        DrawFullscreen(cmd, *m_viewportRT);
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
