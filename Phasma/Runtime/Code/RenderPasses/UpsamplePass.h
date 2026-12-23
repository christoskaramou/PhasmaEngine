#pragma once

#include "Render/RenderPassShaderReload.h"

namespace pe
{
    struct PostProcessProfile;
    std::string UpsampleQualityDetail(const PostProcessProfile &pp);

    class CommandBuffer;
    class Image;
    class RGBuilder;

    class UpsamplePass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override;
        void Update() override {}
        void DeclareInputs(RGBuilder &builder) override;
        void DeclareOutputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        bool MatchesQuality(const PostProcessProfile &profile) const;

        // LDR only: where the upscale lands when Sharpen runs after it (Sharpen then writes display).
        Image *GetResolvedImage() const { return m_resolved ? m_resolved : m_viewportRT; }
        bool BypassesCopy();

        void UseBlitFallback();
        bool UsesBlitFallback() const { return m_blitFallback; }

        bool UsesCopy()
        {
            Image *output = OutputImage();
            return m_viewportRT && output && output != m_viewportRT && CopiesInput(output);
        }

        // HDR at native size: the shader only removes infinite and NaN pixels.
        bool IsUnfiltered() const
        {
            const Image *output = OutputImage();
            return m_viewportRT && output && IsNativeSize(*output);
        }

    private:
        Image *OutputImage() const;
        bool IsNativeSize(const Image &output) const;
        int RequestedFilter(const PostProcessProfile &profile) const;
        bool CopiesInput(Image *output) const;

        Image *m_viewportRT = nullptr;
        Image *m_resolved = nullptr;
        bool m_blitFallback = false;
        bool m_usesHdr = false;
        FailedVariant<int> m_failedVariant;
        int m_compiledFilter = -1; // UPSAMPLE_FILTER the bound shader was compiled with
    };
} // namespace pe
