#include "UpsamplePass.h"
#include "API/Descriptor.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "Project/ProjectSelection.h"
#include "Render/SceneRenderGraph.h"
#include "Render/SceneRendererHost.h"
#include "Render/SceneRenderTargets.h"
#include "RenderPasses/FullscreenPass.h"

namespace pe
{
    namespace
    {
        // Mirrors UPSAMPLE_FILTER in UpsamplePS.hlsl.
        constexpr int kBilinear = 0;
        constexpr int kCatmullRom = 1;
        constexpr int kLanczos2 = 2;
        constexpr int kEdgeAdaptive = 3;

        int EffectiveUpsampleFilter(const PostProcessProfile &pp)
        {
            switch (ResolveQualityTier(pp.upsample_quality))
            {
            case QualityTier::Low:
                return kBilinear;
            case QualityTier::Medium:
                return kCatmullRom;
            case QualityTier::High:
                return kLanczos2;
            case QualityTier::Ultra:
                return kEdgeAdaptive;
            case QualityTier::Custom:
                break;
            }

            return std::clamp(pp.upsample_filter, kBilinear, kEdgeAdaptive);
        }
    } // namespace

    bool UpsamplePass::MatchesQuality(const PostProcessProfile &profile) const
    {
        return m_compiledFilter == RequestedFilter(profile);
    }

    std::string UpsampleQualityDetail(const PostProcessProfile &pp)
    {
        constexpr const char *filters[] = {"Bilinear", "Catmull-Rom", "Lanczos2", "Edge adaptive"};
        return filters[EffectiveUpsampleFilter(pp)];
    }

    void UpsamplePass::Init()
    {
        m_failedVariant = {};

        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_viewportRT = rs->GetViewportRT();
        m_usesHdr = SceneUsesHDR();

        if (!m_usesHdr && !m_resolved && !CopiesInput(rs->GetDisplayRT()))
        {
            Image *display = rs->GetDisplayRT();

            ImageDesc desc{};
            desc.format = display->GetFormat();
            desc.width = display->GetWidth();
            desc.height = display->GetHeight();
            desc.usage = PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_COLOR_ATTACHMENT | PE_IMAGE_USAGE_TRANSFER_SRC |
                         PE_IMAGE_USAGE_TRANSFER_DST;
            desc.name = "Upsample_Resolved";
            m_resolved = Image::Create(desc);
            m_resolved->CreateRTV();
            m_resolved->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
        }

        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].image = OutputImage();
        m_attachments[0].loadOp = PE_LOAD_OP_CLEAR;
        m_attachments[0].storeOp = PE_STORE_OP_STORE;
    }

    void UpsamplePass::UseBlitFallback()
    {
        m_passInfo->DestroyShaders();
        m_blitFallback = true;
    }

    void UpsamplePass::UpdatePassInfo()
    {
        if (m_blitFallback)
            return;

        const auto createShader = [](int filter)
        {
            ShaderDesc desc{};
            desc.sourcePath = Path::RuntimeAssets + "Shaders/Utilities/UpsamplePS.hlsl";
            desc.entryPoint = "mainPS";
            desc.stage = PE_SHADER_STAGE_FRAGMENT;
            desc.defines.push_back({"UPSAMPLE_FILTER", std::to_string(filter)});
            return Shader::Create(desc);
        };

#if !defined(PE_WEB)
        // Every filter, so the browser can switch tiers (and Custom) without a runtime compiler.
        const auto bakeAlternates = [&]()
        {
            if (!ReadRuntimeBakePlayerShaders())
                return;

            for (int filter = kBilinear; filter <= kEdgeAdaptive; ++filter)
            {
                Shader *shader = createShader(filter);
                Shader::Destroy(shader);
            }
        };
        static std::once_flag bake;
        std::call_once(bake, bakeAlternates);
#endif

        if (!m_passInfo->pFragShader)
            m_compiledFilter = RequestedFilter(ActivePostProcessProfile());

        ConfigureFullscreenPass(*m_passInfo,
                                "upsample_pipeline",
                                createShader(m_compiledFilter),
                                OutputImage()->GetFormat());
    }

    void UpsamplePass::CreateUniforms(CommandBuffer *cmd)
    {
        UpdateDescriptorSets();
    }

    void UpsamplePass::UpdateDescriptorSets()
    {
        if (m_blitFallback)
            return;

        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); ++i)
        {
            auto *DSet = m_passInfo->GetDescriptors(i)[0];
            DSet->SetImageView(0, m_viewportRT->GetSRV(), m_viewportRT->GetSampler());
            DSet->Update();
        }
    }

    Image *UpsamplePass::OutputImage() const
    {
        SceneRendererHost &rs = RequireActiveSceneRendererHost();
        if (m_usesHdr)
            return rs.GetRenderTarget("hdrDisplay");

        if (rs.IsPassEnabled(SceneRenderGraphPassId::Sharpen))
            return GetResolvedImage();

        // Looked up per frame: the Player may alias display to the swapchain image for one frame.
        return rs.GetDisplayRT();
    }

    bool UpsamplePass::BypassesCopy()
    {
        return m_viewportRT && OutputImage() == m_viewportRT;
    }

    bool UpsamplePass::IsNativeSize(const Image &output) const
    {
        return output.GetWidth() == m_viewportRT->GetWidth() && output.GetHeight() == m_viewportRT->GetHeight();
    }

    // Native size needs no filter, only the shader's removal of infinite and NaN pixels.
    int UpsamplePass::RequestedFilter(const PostProcessProfile &profile) const
    {
        return IsNativeSize(*OutputImage()) ? kBilinear : EffectiveUpsampleFilter(profile);
    }

    // An 8-bit scene is always finite, so at native size it needs no shader at all.
    bool UpsamplePass::CopiesInput(Image *output) const
    {
        return !m_usesHdr && IsNativeSize(*output) && output->GetFormat() == m_viewportRT->GetFormat();
    }

    void UpsamplePass::DeclareInputs(RGBuilder &builder)
    {
        if (BypassesCopy())
            return;

        if (CopiesInput(OutputImage()))
            builder.Barrier(m_viewportRT, PE_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_READ);
        else
            builder.Read(m_viewportRT);
    }

    void UpsamplePass::DeclareOutputs(RGBuilder &builder)
    {
        Image *output = OutputImage();
        if (output == m_viewportRT)
            return;

        m_attachments[0].image = output;

        if (CopiesInput(output))
        {
            builder.OutputCustom(output, PE_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_WRITE);
            return;
        }

        IRenderPassComponent::DeclareOutputs(builder);
    }

    void UpsamplePass::ExecutePass(CommandBuffer *cmd)
    {
        Image *output = OutputImage();
        if (output == m_viewportRT)
            return;

        m_attachments[0].image = output;

        if (CopiesInput(output))
        {
            cmd->BeginDebugRegion("UpsamplePass");
            cmd->CopyImage(m_viewportRT, output);
            cmd->EndDebugRegion();
            return;
        }

        if (m_blitFallback)
        {
            ImageBlit region{};
            region.srcOffsets[1] = {static_cast<int32_t>(m_viewportRT->GetWidth()),
                                    static_cast<int32_t>(m_viewportRT->GetHeight()), 1};
            region.dstOffsets[1] = {static_cast<int32_t>(output->GetWidth()), static_cast<int32_t>(output->GetHeight()), 1};
            region.srcSubresource.aspectMask = PE_IMAGE_ASPECT_COLOR;
            region.srcSubresource.layerCount = 1;
            region.dstSubresource = region.srcSubresource;
            cmd->BlitImage(m_viewportRT, output, region, PE_FILTER_LINEAR);
            return;
        }

        // The filter is compiled into the shader, so a tier change swaps the pipeline here.
        SwitchRenderPassVariant(*this,
                                m_compiledFilter,
                                RequestedFilter(ActivePostProcessProfile()),
                                m_failedVariant);

        cmd->BeginDebugRegion("UpsamplePass");
        cmd->BeginPass(1, m_attachments.data(), "Upsample");
        cmd->BindPipeline(*m_passInfo);
        DrawFullscreen(cmd, *output);
        cmd->EndPass();
        cmd->EndDebugRegion();
    }

    void UpsamplePass::Resize(uint32_t width, uint32_t height)
    {
        Image::Destroy(m_resolved);
        Init();
        UpdateDescriptorSets();
    }

    void UpsamplePass::Destroy()
    {
        Image::Destroy(m_resolved);
    }
} // namespace pe
