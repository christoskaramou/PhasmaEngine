#pragma once

#include "RenderPasses/CameraContinuity.h"

namespace pe
{
    struct PostProcessProfile;
    std::string MotionBlurQualityDetail(const PostProcessProfile &pp);

    class Image;

    class MotionBlurPass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override;
        void Update() override {};
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;

        std::vector<PassInfo *> GetPassInfos() noexcept override;

    private:
        void BuildMotionTiles(CommandBuffer *cmd);

        CameraContinuity m_cameraContinuity;

        std::shared_ptr<PassInfo> m_tileInfo;
        Image *m_tiles = nullptr;
        Image *m_frameImage = nullptr;
        Image *m_displayRT = nullptr;
        Image *m_velocityRT = nullptr;
        Image *m_depth = nullptr;
    };
} // namespace pe
