#pragma once

#include "Render/RenderPassShaderReload.h"

namespace pe
{
    struct PostProcessProfile;
    std::string FXAAQualityDetail(const PostProcessProfile &pp, bool stacked = false);

    class Image;
    class CommandBuffer;

    class FXAAPass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override;
        void Update() override {};
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        bool MatchesQuality(const PostProcessProfile &profile) const;

    private:
        Image *m_frameImage;
        Image *m_viewportRT;
        FailedVariant<int> m_failedVariant;
        int m_compiledSteps = -1; // FXAA_STEPS the bound shader was compiled with
    };
} // namespace pe
