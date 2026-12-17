#include "TonemapPass.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "Base/Timer.h"
#include "Camera/Camera.h"
#include "Project/ProjectSelection.h"
#include "Render/RenderPassShaderReload.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/Swapchain.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "API/Sampler.h"
#include "Render/SceneRenderTargets.h"
#include "Render/SceneRenderGraph.h"
#include "Render/SceneRendererHost.h"

namespace pe
{
    struct TonemapBlendPC
    {
        float blend;
        uint32_t linearColor;
        float exposure; // exp2(exposure_ev)
        float headroom;
    };
    void TonemapPass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_displayRT = rs->GetRenderTarget("display");
        m_sceneColor = rs->GetRenderTarget("hdrDisplay");
        m_usesHdr = m_sceneColor && m_displayRT &&
                    (m_sceneColor != m_displayRT || m_sceneColor->GetFormat() != m_displayRT->GetFormat());

        ImageDesc desc{};
        desc.format = m_displayRT->GetFormat();
        desc.width = m_displayRT->GetWidth();
        desc.height = m_displayRT->GetHeight();
        desc.usage = PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_COLOR_ATTACHMENT | PE_IMAGE_USAGE_TRANSFER_DST;
        desc.name = "Tonemap_Resolved";
        m_resolvedImage = Image::Create(desc);
        m_resolvedImage->CreateRTV();
        m_resolvedImage->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
        m_resolvedImage->SetSampler(Sampler::Create(Sampler::CreateInfoInit(), "Tonemap_ResolvedSampler"));

        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].loadOp = PE_LOAD_OP_DONT_CARE;
        Update();
    }

    static Shader *MeterShader(const char *file)
    {
        return Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Tonemap/" + file,
                               .stage = PE_SHADER_STAGE_COMPUTE});
    }

    static Shader *TonemapShader(bool automatic)
    {
        ShaderDesc desc{};
        desc.sourcePath = Path::RuntimeAssets + "Shaders/Tonemap/TonemapPS.hlsl";
        desc.entryPoint = "mainPS";
        desc.stage = PE_SHADER_STAGE_FRAGMENT;
        if (automatic)
            desc.defines.push_back({"AUTO_EXPOSURE", "1"});

        return Shader::Create(desc);
    }

    static void ConfigureTonemap(PassInfo &info, ::PeFormat format, bool automatic, bool output = false)
    {
        info.name = automatic ? "tonemap_auto_pipeline" : "tonemap_pipeline";
        info.pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Common/Quad.hlsl",
                                           .entryPoint = "mainVS",
                                           .stage = PE_SHADER_STAGE_VERTEX});
        if (output)
        {
            info.name = "display_output";
            info.pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Tonemap/DisplayPS.hlsl",
                                               .entryPoint = "mainPS",
                                               .stage = PE_SHADER_STAGE_FRAGMENT});
        }
        else
            info.pFragShader = TonemapShader(automatic);
        info.dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        info.cullMode = PE_CULL_MODE_NONE;
        info.colorBlendAttachments = {BlendState::Default};
        info.colorFormats = {format};
        info.depthTestEnable = false;
        info.depthWriteEnable = false;
        info.stencilTestEnable = false;
        info.Update();
    }

    void DrawDisplayOutput(std::shared_ptr<PassInfo> &pipeline, CommandBuffer *cmd,
                           Image *source, Image *target, float peakNits)
    {
        if (!pipeline)
        {
            pipeline = std::make_shared<PassInfo>();
            ConfigureTonemap(*pipeline, target->GetFormat(), false, true);
        }

        auto *set = pipeline->GetDescriptors(RHII.GetFrameIndex())[0];
        set->SetImageView(0, source->GetSRV(), source->GetSampler());
        set->Update();

        ImageBarrierInfo barrier{};
        barrier.image = source;
        barrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.stageFlags = PE_STAGE_FRAGMENT_SHADER;
        barrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;
        cmd->ImageBarrier(barrier);

        Attachment attachment{};
        attachment.image = target;
        attachment.loadOp = PE_LOAD_OP_DONT_CARE;
        cmd->BeginPass(1, &attachment, "DisplayOutput");
        cmd->BindPipeline(*pipeline);
        cmd->SetViewport(0.f, 0.f, target->GetWidth_f(), target->GetHeight_f());
        cmd->SetScissor(0, 0, target->GetWidth(), target->GetHeight());
        cmd->SetConstantAt(0, peakNits);
        cmd->PushConstants();
        cmd->Draw(3, 1, 0, 0);
        cmd->EndPass();
    }

    void TonemapPass::UpdatePassInfo()
    {
        ConfigureTonemap(*m_passInfo, m_displayRT->GetFormat(), false);

#if !defined(PE_WEB)
        const auto bakeMeter = []()
        {
            if (!ReadRuntimeBakeWebShaders())
                return;

            try
            {
                for (const char *file : {"AutoExposureHistogram.hlsl", "AutoExposureReduce.hlsl"})
                {
                    Shader *shader = MeterShader(file);
                    Shader::Destroy(shader);
                }

                Shader *shader = TonemapShader(true);
                Shader::Destroy(shader);
            }
            catch (const std::exception &error)
            {
                Log::Error(std::string("[Tonemap] Auto exposure bake failed: ") + error.what());
            }
        };

        static std::once_flag bake;
        std::call_once(bake, bakeMeter);
#endif
    }

    struct TonemapPass::Meter
    {
        PassInfo histogram;
        PassInfo reduce;
        PassInfo apply;
        Buffer *bins = nullptr;
        Buffer *exposure = nullptr;
        Scene *scene = nullptr;
        Camera *camera = nullptr;
        uint32_t generation = 0;
        uint32_t frame = 0;
        vec3 position{};
        vec3 front{};
        float projectionScale = 0.f;
        bool orthographic = false;
        bool linear = false;

        ~Meter()
        {
            Buffer::Destroy(bins);
            Buffer::Destroy(exposure);
        }

        static Descriptor *Bindings(PassInfo &info, uint32_t frame)
        {
            const auto &sets = info.GetDescriptors(frame);
            if (sets.size() != 1 || !sets.front() || sets.front()->GetBindingInfos().size() != 2)
                throw std::runtime_error(info.name + ": incompatible descriptor layout");

            return sets.front();
        }

        void Init(Image *input, ::PeFormat format)
        {
            histogram.name = "AutoExposureHistogram";
            histogram.pCompShader = MeterShader("AutoExposureHistogram.hlsl");
            histogram.Update();

            reduce.name = "AutoExposureReduce";
            reduce.pCompShader = MeterShader("AutoExposureReduce.hlsl");
            reduce.Update();
            ConfigureTonemap(apply, format, true);

            bins = Buffer::Create({.size = 256 * sizeof(uint32_t),
                                   .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                                   .name = "ExposureHistogram"});
            exposure = Buffer::Create({.size = sizeof(float),
                                       .usage = PE_BUFFER_USAGE_STORAGE_BUFFER,
                                       .name = "ExposureHistory"});

            for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); ++i)
            {
                auto *build = Bindings(histogram, i);
                build->SetImageView(0, input->GetSRV());
                build->SetBuffer(1, bins);
                build->Update();

                auto *read = Bindings(reduce, i);
                read->SetBuffer(0, bins);
                read->SetBuffer(1, exposure);
                read->Update();

                auto *draw = Bindings(apply, i);
                draw->SetImageView(0, input->GetSRV(), input->GetSampler());
                draw->SetBuffer(1, exposure);
                draw->Update();
            }
        }

        bool Reset()
        {
            Scene *current = GetActiveScene();
            Camera *view = current ? current->GetActiveCamera() : nullptr;
            if (!view)
            {
                camera = nullptr;
                return true;
            }

            // ponytail: no authored cut signal; detect one-frame jumps, not cumulative movement.
            const vec3 delta = view->GetPosition() - position;
            const bool cut = dot(front, view->GetFront()) < 0.8660254f || dot(delta, delta) > 100.f;
            const bool changed = current != scene || current->GetGeneration() != generation || camera != view;
            const bool mode = orthographic != view->IsOrthographic() || linear != SceneUsesLinearColor();
            const float scale = std::abs(view->GetProjectionNoJitter()[1][1]);
            const bool lensCut = scale > projectionScale * 1.5f || projectionScale > scale * 1.5f;
            projectionScale = scale;
            const bool gap = RHII.GetFrameCounter() - frame > 1u;

            scene = current;
            generation = current->GetGeneration();
            camera = view;
            frame = RHII.GetFrameCounter();
            position = view->GetPosition();
            front = view->GetFront();
            orthographic = view->IsOrthographic();
            linear = SceneUsesLinearColor();
            return changed || mode || cut || lensCut || gap;
        }

        void Dispatch(CommandBuffer *cmd, Image *input, const AutoExposureSettings &settings)
        {
            struct HistogramPC
            {
                uint32_t width;
                uint32_t height;
                uint32_t stride;
                uint32_t pad;
            };

            const uint32_t stride = settings.stride;
            const uint32_t tile = stride * 8;
            const uint32_t width = input->GetWidth();
            const uint32_t height = input->GetHeight();
            constexpr auto rw = PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE;

            cmd->BeginDebugRegion(histogram.name);
            cmd->FillBuffer(bins, 0, bins->Size(), 0);
            cmd->BufferBarrier({.buffer = bins, .stageMask = PE_STAGE_COMPUTE_SHADER, .accessMask = rw});
            cmd->BindPipeline(histogram);
            cmd->SetConstants(HistogramPC{width, height, stride, 0});
            cmd->PushConstants();
            cmd->Dispatch((width + tile - 1) / tile, (height + tile - 1) / tile, 1);
            cmd->EndDebugRegion();

            cmd->BeginDebugRegion(reduce.name);
            cmd->BufferBarrier({.buffer = bins, .stageMask = PE_STAGE_COMPUTE_SHADER, .accessMask = PE_ACCESS_SHADER_STORAGE_READ});
            cmd->BufferBarrier({.buffer = exposure, .stageMask = PE_STAGE_COMPUTE_SHADER, .accessMask = rw});
            cmd->BindPipeline(reduce);
            SetReduction(cmd, settings);
            cmd->Dispatch(1, 1, 1);
            cmd->BufferBarrier({.buffer = exposure, .stageMask = PE_STAGE_FRAGMENT_SHADER, .accessMask = PE_ACCESS_SHADER_STORAGE_READ});
            cmd->EndDebugRegion();
        }

        void SetReduction(CommandBuffer *cmd, const AutoExposureSettings &s)
        {
            struct ReducePC
            {
                float low;
                float high;
                float minEV;
                float maxEV;
                float brighten;
                float darken;
                float seconds;
                uint32_t reset;
            };

            const float dt = static_cast<float>(FrameTimer::Instance().GetDelta());
            cmd->SetConstants(ReducePC{s.lowPercent * .01f, s.highPercent * .01f, s.minEV, s.maxEV,
                                       s.brighten, s.darken, std::max(0.f, dt), Reset() ? 1u : 0u});
            cmd->PushConstants();
        }
    };

    void TonemapPass::RetireMeter()
    {
        if (!m_meter)
            return;

        CommandBuffer::RetirePipelines(m_meter->histogram);
        CommandBuffer::RetirePipelines(m_meter->reduce);
        CommandBuffer::RetirePipelines(m_meter->apply);
        RHII.AddToDeletionQueue([meter = std::move(m_meter)]() mutable
                                { meter.reset(); });
    }

    void TonemapPass::CreateMeter(Image *input)
    {
        const auto &limits = RHII.GetGpuLimits();
        const bool threads = limits.maxComputeWorkgroupSizeX >= 8 && limits.maxComputeWorkgroupSizeY >= 8 &&
                             limits.maxComputeInvocationsPerWorkgroup >= 64;
        const bool buffers = limits.maxStorageBuffersPerShaderStage >= 2 && limits.maxStorageBufferBindingSize >= 1024;
        if (!threads || !buffers || limits.maxComputeWorkgroupStorageSize < 1024)
        {
            m_failure = "Insufficient compute or storage buffer limits";
            return;
        }

        const uint32_t extent = std::max(input->GetWidth(), input->GetHeight());
        if (!input->GetWidth() || !input->GetHeight() || (extent + 7) / 8 > limits.maxComputeWorkgroupsPerDimension)
        {
            m_failure = "Tonemap input outside histogram dispatch limits";
            return;
        }

        try
        {
            m_meter = std::make_shared<Meter>();
            m_meter->Init(input, m_displayRT->GetFormat());
            CommandBuffer::GetPipeline(nullptr, m_meter->histogram);
            CommandBuffer::GetPipeline(nullptr, m_meter->reduce);

            const bool dynamic = RHII.GetCaps().dynamicRendering && Settings::Get<SceneSettings>().dynamic_rendering;
            RenderPass *pass = nullptr;
            if (RHII.GetApi() == PE_GRAPHICS_API_VULKAN && !dynamic)
                pass = CommandBuffer::GetRenderPass(1, m_attachments.data());

            CommandBuffer::GetPipeline(pass, m_meter->apply);
        }
        catch (const std::exception &error)
        {
            RetireMeter();
            m_failure = std::string("Auto exposure unavailable: ") + error.what();
            Log::Error(m_failure);
        }
    }

    bool TonemapPass::MeterScene(CommandBuffer *cmd)
    {
        if (!ActivePostProcessProfile().auto_exposure)
        {
            if (m_meter)
                m_meter->camera = nullptr;

            if (!m_failure.empty())
                m_failure.clear();

            return false;
        }

        if (m_revision != ShaderReloadRevision())
        {
            RetireMeter();
            m_revision = ShaderReloadRevision();
            m_failure.clear();
        }

        Image *input = m_usesHdr ? m_sceneColor : m_resolvedImage;
        if (!m_meter && m_failure.empty())
            CreateMeter(input);

        if (!m_meter)
            return false;

        m_meter->Dispatch(cmd, input, EffectiveAutoExposure(ActivePostProcessProfile()));
        return true;
    }

    void TonemapPass::CreateUniforms(CommandBuffer *cmd)
    {
        UpdateDescriptorSets();
    }

    void TonemapPass::UpdateDescriptorSets()
    {
        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
        {
            auto *DSet = m_passInfo->GetDescriptors(i)[0];
            Image *input = m_usesHdr ? m_sceneColor : m_resolvedImage;
            DSet->SetImageView(0, input->GetSRV(), input->GetSampler());
            DSet->Update();
        }
    }

    void TonemapPass::Update()
    {
        auto &host = RequireActiveSceneRendererHost();
        const bool sharpen = m_usesHdr && host.IsPassEnabled(SceneRenderGraphPassId::Sharpen);
        m_displayRT = sharpen ? m_resolvedImage : host.GetDisplayRT();
        m_attachments[0].image = m_displayRT;
    }

    void TonemapPass::DeclareInputs(RGBuilder &builder)
    {
        // LDR copies the scene colour (it is the display target) and samples the copy.
        if (m_usesHdr && ActivePostProcessProfile().auto_exposure)
        {
            builder.Barrier(m_sceneColor, PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            PE_STAGE_FRAGMENT_SHADER | PE_STAGE_COMPUTE_SHADER, PE_ACCESS_SHADER_SAMPLED_READ);
        }
        else if (m_usesHdr)
            builder.Read(m_sceneColor);
        else
            builder.Barrier(m_sceneColor, PE_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_READ);
    }

    void TonemapPass::DeclareOutputs(RGBuilder &builder)
    {
        Update(); // Includes the player's per-frame swapchain override.
        IRenderPassComponent::DeclareOutputs(builder);
    }

    void TonemapPass::ExecutePass(CommandBuffer *cmd)
    {
        cmd->BeginDebugRegion("TonemapPass");
        if (!m_usesHdr && m_sceneColor && m_resolvedImage &&
            m_sceneColor->GetFormat() == m_resolvedImage->GetFormat())
        {
            cmd->CopyImage(m_sceneColor, m_resolvedImage);
            const auto stages = ActivePostProcessProfile().auto_exposure
                                    ? PE_STAGE_FRAGMENT_SHADER | PE_STAGE_COMPUTE_SHADER
                                    : PE_STAGE_FRAGMENT_SHADER;
            cmd->ImageBarrier({.image = m_resolvedImage,
                               .layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               .stageFlags = stages,
                               .accessMask = PE_ACCESS_SHADER_READ});
        }

        PassInfo &pipeline = MeterScene(cmd) ? m_meter->apply : *m_passInfo;
        TonemapBlendPC pc{};
        pc.blend = ActivePostProcessProfile().tonemapping ? ActivePostProcessBlend().tonemapping : 0.f;
        pc.headroom = RHII.GetSwapchain() ? RHII.GetSwapchain()->GetHdrPeakNits() / 203.f : 0.f;
        pc.linearColor = SceneUsesLinearColor() ? 1u : 0u;
        pc.exposure = std::exp2(ActivePostProcessProfile().exposure_ev);

        cmd->BeginPass(1, m_attachments.data(), "Tonemap");
        cmd->BindPipeline(pipeline);
        cmd->SetViewport(0.f, 0.f, m_displayRT->GetWidth_f(), m_displayRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_displayRT->GetWidth(), m_displayRT->GetHeight());
        cmd->SetConstants(pc);
        cmd->PushConstants();
        cmd->Draw(3, 1, 0, 0);
        cmd->EndPass();

        cmd->EndDebugRegion();
    }

    void TonemapPass::Resize(uint32_t width, uint32_t height)
    {
        RetireMeter();
        m_failure.clear();
        Image::Destroy(m_resolvedImage);
        Init();
        UpdateDescriptorSets();
    }

    void TonemapPass::Destroy()
    {
        RetireMeter();
        m_failure.clear();
        Image::Destroy(m_resolvedImage);
    }
} // namespace pe
