#include "TAAPass.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Camera/Camera.h"
#include "Project/ProjectSelection.h"
#include "Render/SceneRenderGraph.h"
#include "Render/SceneRendererHost.h"
#include "Render/SceneRenderTargets.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    namespace
    {
        // Mirrors the TAA_* flags in TAA.hlsl.
        constexpr uint32_t kFullNeighborhood = 1u;
        constexpr uint32_t kBicubicHistory = 2u;
        constexpr uint32_t kVarianceClip = 4u;
        constexpr uint32_t kFilteredCurrent = 8u;

        uint32_t EffectiveTaaFlags(const PostProcessProfile &pp)
        {
            switch (ResolveQualityTier(pp.taa_quality))
            {
            case QualityTier::Low:
                return 0u;
            case QualityTier::Medium:
                return kFullNeighborhood | kBicubicHistory;
            case QualityTier::High:
                return kFullNeighborhood | kBicubicHistory | kVarianceClip;
            case QualityTier::Ultra:
                return kFullNeighborhood | kBicubicHistory | kVarianceClip | kFilteredCurrent;
            case QualityTier::Custom:
                break;
            }

            uint32_t flags = 0u;
            flags |= pp.taa_full_neighborhood ? kFullNeighborhood : 0u;
            flags |= pp.taa_bicubic_history ? kBicubicHistory : 0u;
            flags |= pp.taa_variance_clip ? kVarianceClip : 0u;
            flags |= pp.taa_filtered_current ? kFilteredCurrent : 0u;
            return flags;
        }
    } // namespace

    bool TAAPass::MatchesQuality(const PostProcessProfile &profile) const
    {
        return m_compiledFlags == EffectiveTaaFlags(profile);
    }

    std::string TAAQualityDetail(const PostProcessProfile &pp)
    {
        const auto flags = EffectiveTaaFlags(pp);
        std::string detail = flags & kFullNeighborhood ? "3x3 neighborhood" : "5-tap cross";
        detail += flags & kBicubicHistory ? ", bicubic history" : ", bilinear history";
        if (flags & kVarianceClip)
            detail += ", variance clip";
        if (flags & kFilteredCurrent)
            detail += ", Gaussian reconstruction";

        return detail;
    }

    float Halton(int index, int base)
    {
        float f = 1;
        float r = 0;
        int current = index;
        while (current > 0)
        {
            f = f / base;
            r = r + f * (current % base);
            current = floor(current / base);
        }
        return r;
    }

    void TAAPass::Init()
    {
        m_failedVariant = {};

        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_displayRT = rs->GetRenderTarget("hdrDisplay");
        m_viewportRT = rs->GetViewportRT(); // Represents current input color
        m_depthStencil = rs->GetDepthStencilRT();
        m_velocityRT = rs->GetRenderTarget("velocity");
        m_emissiveRT = rs->GetRenderTarget("emissive");
        m_transparencyRT = rs->GetRenderTarget("transparency");

        // Create history image if not exists
        if (!m_historyImage)
        {
            ImageDesc desc{};
            desc.format = m_displayRT->GetFormat();
            desc.width = m_displayRT->GetWidth();
            desc.height = m_displayRT->GetHeight();
            desc.usage = PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_STORAGE | PE_IMAGE_USAGE_TRANSFER_DST | PE_IMAGE_USAGE_TRANSFER_SRC | PE_IMAGE_USAGE_COLOR_ATTACHMENT;
            desc.name = "TAA_History";
            m_historyImage = Image::Create(desc);
            m_historyImage->CreateRTV();
            m_historyImage->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);

            // Linear sampler for history
            SamplerDesc samplerInfo = Sampler::CreateInfoInit();
            samplerInfo.magFilter = PE_FILTER_LINEAR;
            samplerInfo.minFilter = PE_FILTER_LINEAR;
            samplerInfo.addressModeU = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            samplerInfo.addressModeV = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            Sampler *sampler = Sampler::Create(samplerInfo, "TAA_History_Linear");
            m_historyImage->SetSampler(sampler);
            m_resetHistory = true;
        }

        if (!m_prevDepth)
        {
            ImageDesc desc{};
            desc.format = m_depthStencil->GetFormat();
            desc.width = m_depthStencil->GetWidth();
            desc.height = m_depthStencil->GetHeight();
            desc.usage = PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_TRANSFER_DST | PE_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT;
            desc.name = "TAA_PrevDepth";
            m_prevDepth = Image::Create(desc);
            m_prevDepth->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
            m_resetHistory = true;
        }

        m_usesHdr = SceneUsesHDR();
        if (!m_usesHdr && !m_taaResolved)
        {
            ImageDesc desc{};
            desc.format = m_displayRT->GetFormat();
            desc.width = m_displayRT->GetWidth();
            desc.height = m_displayRT->GetHeight();
            desc.usage = PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_STORAGE | PE_IMAGE_USAGE_TRANSFER_SRC | PE_IMAGE_USAGE_TRANSFER_DST | PE_IMAGE_USAGE_COLOR_ATTACHMENT;
            desc.name = "TAA_Resolved";
            m_taaResolved = Image::Create(desc);
            m_taaResolved->CreateRTV();
            m_taaResolved->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
            m_taaResolved->CreateUAV(PE_IMAGE_VIEW_TYPE_2D, 0);
        }

        m_jitterIndex = 0;
        m_jitterPhaseCount = 16;
    }

    void TAAPass::UpdatePassInfo()
    {
        const auto createShader = [](bool hdr, uint32_t flags)
        {
            ShaderDesc desc{};
            desc.sourcePath = Path::RuntimeAssets + "Shaders/TAA/TAA.hlsl";
            desc.entryPoint = "main";
            desc.stage = PE_SHADER_STAGE_COMPUTE;
            desc.defines.push_back({"TAA_DEPTH_JITTER", "1"});
            desc.defines.push_back({"TAA_FLAGS", std::to_string(flags) + "u"});
            if (hdr)
                desc.defines.push_back({"HDR_SCENE", "1"});

            if (!Settings::Get<SceneSettings>().reverse_depth)
                desc.defines.push_back({"TAA_FORWARD_DEPTH", "1"});

            return Shader::Create(desc);
        };
        const bool hdr = m_displayRT->GetFormat() == PE_FORMAT_R16G16B16A16_SFLOAT;

#if !defined(PE_WEB)
        // The browser cannot compile Custom combinations or a different output format at run time.
        const auto bakeAlternate = [&]()
        {
            if (!ReadRuntimeBakeWebShaders())
                return;

            constexpr uint32_t allFlags = kFullNeighborhood | kBicubicHistory | kVarianceClip | kFilteredCurrent;
            for (uint32_t flags = 0; flags <= allFlags; ++flags)
            {
                Shader *ldr = createShader(false, flags);
                Shader::Destroy(ldr);
                Shader *wide = createShader(true, flags);
                Shader::Destroy(wide);
            }
        };
        static std::once_flag bake;
        std::call_once(bake, bakeAlternate);
#endif

        m_passInfo->name = "TAA_pipeline";
        if (!m_passInfo->pCompShader)
            m_compiledFlags = EffectiveTaaFlags(ActivePostProcessProfile());
        m_passInfo->pCompShader = createShader(hdr, m_compiledFlags);
        m_passInfo->Update();
    }

    void TAAPass::CreateUniforms(CommandBuffer *cmd)
    {
        UpdateDescriptorSets();
    }

    void TAAPass::UpdateDescriptorSets()
    {
        // A reload or resize invalidates every slot. Bind only when that slot is safe to record.
        m_boundOutputs.assign(RHII.GetFrameSlotCount(), 0);
    }

    void TAAPass::BindResolveImages(Image *taaOutput)
    {
        const uint32_t frame = RHII.GetFrameIndex();
        const uint64_t outputId = taaOutput->GetUAV(0)->GetUniqueId();
        if (m_boundOutputs[frame] == outputId)
            return;

        Descriptor *dset = m_passInfo->GetDescriptors(frame)[0];
        dset->SetImageView(0, m_viewportRT->GetSRV());
        dset->SetImageView(1, m_historyImage->GetSRV());
        dset->SetImageView(2, m_velocityRT->GetSRV());
        dset->SetImageView(3, m_depthStencil->GetSRV());
        dset->SetSampler(4, m_historyImage->GetSampler());
        dset->SetImageView(5, taaOutput->GetUAV(0));
        dset->SetImageView(6, m_prevDepth->GetSRV());
        dset->SetImageView(7, m_emissiveRT->GetSRV());
        dset->SetImageView(8, m_transparencyRT->GetSRV());
        dset->Update();
        m_boundOutputs[frame] = outputId;
    }

    void TAAPass::Update()
    {
    }

    Image *TAAPass::OutputImage() const
    {
        const bool sharpen = !m_usesHdr && m_taaResolved &&
                             RequireActiveSceneRendererHost().IsPassEnabled(SceneRenderGraphPassId::Sharpen);
        return sharpen ? m_taaResolved : m_displayRT;
    }

    void TAAPass::DeclareInputs(RGBuilder &builder)
    {
        Image *taaOutput = OutputImage();
        builder.ReadCompute(m_viewportRT);
        builder.ReadCompute(m_historyImage);
        builder.ReadCompute(m_velocityRT);
        builder.ReadCompute(m_emissiveRT);
        builder.ReadCompute(m_transparencyRT);
        builder.ReadCompute(m_depthStencil);
        builder.ReadCompute(m_prevDepth);
        builder.WriteCompute(taaOutput);
    }

    void TAAPass::DeclareOutputs(RGBuilder &builder)
    {
        Image *taaOutput = OutputImage();

        // ExecutePass transitions taaOutput/history for the copy operation and leaves
        // them in transfer layouts, so declare those as the final tracked states.
        builder.OutputCustom(taaOutput,
                             PE_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             PE_STAGE_TRANSFER,
                             PE_ACCESS_TRANSFER_READ);
        builder.OutputCustom(m_historyImage,
                             PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             PE_STAGE_TRANSFER,
                             PE_ACCESS_TRANSFER_WRITE);
        builder.OutputCustom(m_prevDepth,
                             PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             PE_STAGE_TRANSFER,
                             PE_ACCESS_TRANSFER_WRITE);
    }

    // False on the frames whose history must not be blended: an explicit reset (resize, scene load, model
    // removal), the first frame after the pass was off, a switch of active camera and a hard camera cut.
    bool TAAPass::ConsumeHistoryValid(const Camera &camera)
    {
        // ponytail: a cut is a turn of more than 30 degrees in one frame; a cut that only translates relies on
        // the shader's disocclusion test and clipping. Upgrade path: an explicit cut signal from scripts.
        constexpr float kCutCosine = 0.866f;

        const uint32_t frame = RHII.GetFrameCounter();
        const vec3 front = camera.GetFront();
        const bool consecutive = frame - m_historyFrame <= 1u;
        const bool sameCamera = &camera == m_historyCamera;
        const bool cut = dot(front, m_historyFront) < kCutCosine;
        const bool sameProjection = camera.IsOrthographic() == m_historyOrthographic;
        const bool continuous = consecutive && sameCamera && !cut;
        const bool valid = !m_resetHistory && continuous && sameProjection;

        m_historyOrthographic = camera.IsOrthographic();

        m_resetHistory = false;
        m_historyFrame = frame;
        m_historyCamera = &camera;
        m_historyFront = front;
        return valid;
    }

    void TAAPass::ExecutePass(CommandBuffer *cmd)
    {
        Image *taaOutput = OutputImage();
        Camera *camera = GetActiveScene()->GetActiveCamera();

        struct TAAConstants
        {
            vec2 resolution;  // Input resolution
            vec2 displaySize; // Output resolution
            vec2 jitter;
            float historyValid;
            float orthoNearOrigin;
            mat4 skyReprojection;
            vec2 previousDepthOffset;
        };

        // The quality tier is compiled into the shader, so a tier change swaps the pipeline here.
        SwitchRenderPassVariant(*this,
                                m_compiledFlags,
                                EffectiveTaaFlags(ActivePostProcessProfile()),
                                m_failedVariant);

        BindResolveImages(taaOutput);

        TAAConstants pc{};
        pc.resolution = vec2(m_viewportRT->GetWidth_f(), m_viewportRT->GetHeight_f());
        pc.displaySize = vec2(taaOutput->GetWidth_f(), taaOutput->GetHeight_f());
        pc.jitter = camera->GetProjJitter() * (0.5f * pc.resolution);

        if (camera->IsOrthographic())
        {
            const float origin = camera->GetProjectionNoJitter()[3][2];
            pc.orthoNearOrigin = Settings::Get<SceneSettings>().reverse_depth ? origin : 1.0f - origin;
        }

        pc.historyValid = ConsumeHistoryValid(*camera) ? 1.0f : 0.0f;
        pc.skyReprojection = camera->GetSkyReprojection();
        pc.previousDepthOffset = camera->GetPrevProjJitter() * 0.5f;

        cmd->BeginDebugRegion("TAA");

        // Bind Pipeline & Descriptors
        // Note: BindPipeline auto-binds descriptors if set true (default).
        cmd->BindPipeline(*m_passInfo);

        cmd->SetConstants(pc);
        cmd->PushConstants();

        // Dispatch
        uint32_t groupX = (taaOutput->GetWidth() + 7) / 8;
        uint32_t groupY = (taaOutput->GetHeight() + 7) / 8;
        cmd->Dispatch(groupX, groupY, 1);

        // Queue depth with the first CopyImage's transitions. Vulkan skips the repeated read
        // but would emit a transfer-write dependency for each pre-transitioned destination.
        ImageBarrierInfo depthBarrier{};
        depthBarrier.image = m_depthStencil;
        depthBarrier.layout = PE_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        depthBarrier.stageFlags = PE_STAGE_TRANSFER;
        depthBarrier.accessMask = PE_ACCESS_TRANSFER_READ;

        cmd->ImageBarrier(depthBarrier);

        // DX12 flushes after each copy operand, so queue both destinations before the first flush.
        if (RHII.GetApi() == PE_GRAPHICS_API_DX12)
        {
            ImageBarrierInfo dst{};
            dst.image = m_historyImage;
            dst.layout = PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            dst.stageFlags = PE_STAGE_TRANSFER;
            dst.accessMask = PE_ACCESS_TRANSFER_WRITE;
            cmd->ImageBarrier(dst);

            dst.image = m_prevDepth;
            cmd->ImageBarrier(dst);
        }

        cmd->CopyImage(taaOutput, m_historyImage);
        cmd->CopyImage(m_depthStencil, m_prevDepth);

        // Return current depth to the graph's compute-read state.
        depthBarrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        depthBarrier.stageFlags = PE_STAGE_COMPUTE_SHADER;
        depthBarrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;
        cmd->ImageBarrier(depthBarrier);
        cmd->EndDebugRegion();
    }

    void TAAPass::Resize(uint32_t width, uint32_t height)
    {
        const ::PeFormat previousFormat = m_historyImage ? m_historyImage->GetFormat() : PE_FORMAT_UNDEFINED;
        Destroy();
        Init();

        // On a format change the graph rebuilds the storage-image layout and binds the new output after Resize.
        const bool layoutMatches = previousFormat == PE_FORMAT_UNDEFINED || previousFormat == m_displayRT->GetFormat();
        if (m_velocityRT && layoutMatches)
            UpdateDescriptorSets();
    }

    void TAAPass::Destroy()
    {
        Image::Destroy(m_historyImage);
        Image::Destroy(m_prevDepth);
        Image::Destroy(m_taaResolved);
        // Cameras jitter through GenerateJitter/GetProjectionJitter before a re-enabled pass initializes.
        m_viewportRT = nullptr;
        m_projectionJitter = vec2(0.0f);
    }

    void TAAPass::GenerateJitter()
    {
        if (!m_viewportRT || m_jitterPhaseCount <= 0)
            return;

        // ONCE PER FRAME. Camera::UpdateProjection() calls this, and Camera::Update() runs a
        // second time on frames that take the editor's late script-mutation catch-up. Advancing
        // twice steps Halton irregularly (1 or 2 per frame depending on whether a script moved
        // anything) and, with an even phase count, only ever visits half the phases — an unstable
        // sub-pixel sample pattern that shimmers exactly while scripts are driving the scene.
        const uint32_t frameCounter = RHII.GetFrameCounter();
        if (frameCounter == m_jitterFrame)
            return;
        m_jitterFrame = frameCounter;

        m_jitterIndex = (m_jitterIndex + 1) % m_jitterPhaseCount;

        // Halton sequence (2, 3)
        // -0.5 to 0.5 range
        float x = Halton(m_jitterIndex + 1, 2) - 0.5f;
        float y = Halton(m_jitterIndex + 1, 3) - 0.5f;

        // Projection jitter needs to be in clip space (-1 to 1), scaled by pixel size
        // ProjMatrix offset = (2 * jitterX / width, 2 * jitterY / height)
        // Usually jitter is in pixels, e.g. [-0.5, 0.5]

        float width = m_viewportRT->GetWidth_f();
        float height = m_viewportRT->GetHeight_f();

        m_projectionJitter.x = (2.0f * x) / width;
        m_projectionJitter.y = (2.0f * y) / height;
    }
} // namespace pe
