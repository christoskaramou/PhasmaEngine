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
#include "Project/ProjectSelection.h"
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

        constexpr int kMaxBloomLevels = 4;
        constexpr int kBloomPresetLevels[] = {2, 3, 4, kMaxBloomLevels};

        // The glow levels Resolve reads, nearest first; stops at a level whose stage is not initialised.
        std::vector<Image *> ResolveInputs(int levels)
        {
            Image *const outputs[] = {StageOutput<0>(), StageOutput<1>(), StageOutput<2>(), StageOutput<3>()};

            std::vector<Image *> inputs;
            for (int i = 0; i < levels && outputs[i]; ++i)
                inputs.push_back(outputs[i]);

            return inputs;
        }

#if !defined(PE_WEB)
        // Every level count, so the browser can switch tiers (and Custom) without a runtime compiler.
        void BakeResolveLevels(ShaderDesc desc)
        {
            if (!ReadRuntimeBakeWebShaders())
                return;

            for (int levels = 2; levels <= kMaxBloomLevels; ++levels)
            {
                desc.defines = {{"BLOOM_LEVELS", std::to_string(levels)}};
                Shader *shader = Shader::Create(desc);
                Shader::Destroy(shader);
            }
        }
#endif
    } // namespace

    int EffectiveBloomLevels(const PostProcessProfile &pp)
    {
        const QualityTier tier = ResolveQualityTier(pp.bloom_quality);
        if (tier == QualityTier::Custom)
            return std::clamp(pp.bloom_levels, 2, kMaxBloomLevels);

        return kBloomPresetLevels[static_cast<int>(tier)];
    }

    void BloomPass::Init()
    {
        Image *scene = RequireActiveSceneRendererHost().GetRenderTarget("hdrDisplay");
        // Allocate optional scales only on first use; keep them until resize for in-flight descriptors.
        const bool optional = m_stage == 2 || m_stage == 3;
        if (optional && int(m_stage) >= EffectiveBloomLevels(ActivePostProcessProfile()))
        {
            m_attachments.clear();
            return;
        }

        if (m_stage == resolve)
        {
            m_failedVariant = {};
            m_inputs = ResolveInputs(m_levels);
            if (static_cast<int>(m_inputs.size()) != m_levels)
                m_inputs.clear();
        }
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
        ShaderDesc fragment{};
        fragment.sourcePath = Path::RuntimeAssets + "Shaders/Bloom/" + files[m_stage] + ".hlsl";
        fragment.entryPoint = "mainPS";
        fragment.stage = PE_SHADER_STAGE_FRAGMENT;

        // Resolve compiles in its level count, so the skipped levels are neither declared nor bound.
        if (m_stage == resolve)
        {
#if !defined(PE_WEB)
            static std::once_flag bake;
            std::call_once(bake, BakeResolveLevels, fragment);
#endif

            if (!m_passInfo->pFragShader)
            {
                m_inputs = ResolveInputs(EffectiveBloomLevels(ActivePostProcessProfile()));
                m_levels = static_cast<int>(m_inputs.size());
            }

            fragment.defines.push_back({"BLOOM_LEVELS", std::to_string(m_levels)});
        }

        m_passInfo->name = names[m_stage];
        m_passInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Common/Quad.hlsl",
                                                  .entryPoint = "mainVS",
                                                  .stage = PE_SHADER_STAGE_VERTEX});
        m_passInfo->pFragShader = Shader::Create(fragment);
        m_passInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        m_passInfo->cullMode = PE_CULL_MODE_NONE;
        m_passInfo->blendEnable = m_stage == composite;
        m_passInfo->colorBlendAttachments = {m_stage == composite ? BlendState::AdditiveColor : BlendState::Default};
        Image *formatSource = m_output ? m_output : RequireActiveSceneRendererHost().GetRenderTarget("hdrDisplay");
        m_passInfo->colorFormats = {formatSource->GetFormat()};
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
        if (m_inputs.empty())
            return;

        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
        {
            auto *set = m_passInfo->GetDescriptors(i)[0];
            for (uint32_t j = 0; j < m_inputs.size(); ++j)
            {
                // Odd extents put the outer bright-filter taps past texel centers. Display samplers repeat.
                Sampler *sampler = m_stage == 0 ? m_output->GetSampler() : m_inputs[j]->GetSampler();
                set->SetImageView(j, m_inputs[j]->GetSRV(), sampler);
            }

            set->Update();
        }
    }

    void BloomPass::DeclareInputs(RGBuilder &builder)
    {
        if (!m_output && (m_stage == 2 || m_stage == 3))
        {
            Init();
            if (!m_output)
                return;

            UpdateDescriptorSets();
        }

        // A tier change swaps Resolve's pipeline and inputs here, before its reads are declared and barriered.
        if (m_stage == resolve)
        {
            const int requested = EffectiveBloomLevels(ActivePostProcessProfile());
            const bool needsReload = requested != m_levels || m_inputs.empty();
            if (!m_failedVariant.Suppress(requested) && needsReload)
            {
                auto previous = std::move(m_inputs);
                m_inputs = ResolveInputs(requested);
                const int oldLevels = m_levels;
                m_levels = requested;
                const bool ready = static_cast<int>(m_inputs.size()) == requested;
                if (!ready || !ReloadRenderPassShaders(*this))
                {
                    if (ready)
                        m_failedVariant = {requested, ShaderReloadRevision()};

                    m_levels = oldLevels;

                    // A failed downgrade cannot reuse the old shader: its extra inputs are no longer produced.
                    if (oldLevels <= requested)
                        m_inputs = std::move(previous);
                    else
                        m_inputs.clear();
                }
            }
        }

        for (Image *input : m_inputs)
            builder.Read(input);
    }

    void BloomPass::ExecutePass(CommandBuffer *cmd)
    {
        if (m_stage == composite &&
            (ActivePostProcessProfile().bloom_strength == 0.f || ActivePostProcessBlend().bloom <= 0.f))
        {
            return;
        }

        cmd->BeginPass(1, m_attachments.data(), names[m_stage]);
        if (m_stage == resolve && m_inputs.empty())
        {
            // The cleared resolve contributes zero to the additive composite.
            cmd->EndPass();
            return;
        }

        cmd->BindPipeline(*m_passInfo);
        cmd->SetViewport(0.f, 0.f, m_output->GetWidth_f(), m_output->GetHeight_f());
        cmd->SetScissor(0, 0, m_output->GetWidth(), m_output->GetHeight());

        if (m_stage == 0 || m_stage >= resolve)
        {
            auto &profile = ActivePostProcessProfile();
            const float blend = std::clamp(ActivePostProcessBlend().bloom, 0.0f, 1.0f);
            const float threshold = SceneUsesHDR() ? 1.f : 0.75f;
            cmd->SetConstantAt(0, m_stage == 0 ? threshold : profile.bloom_range);
            const bool ultra = ResolveQualityTier(profile.bloom_quality) == QualityTier::Ultra;
            const float control = m_stage == composite ? profile.bloom_strength * blend : float(ultra);
            cmd->SetConstantAt(1, control);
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
        if (m_stage != composite && m_output)
            DestroySceneRenderTarget(m_output);
        m_output = nullptr;
        m_inputs.clear();
    }
} // namespace pe
