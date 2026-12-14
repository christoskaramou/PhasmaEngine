#pragma once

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

    private:
        Image *m_frameImage;
        Image *m_displayRT;
        Image *m_velocityRT;
        Image *m_depth;
    };
} // namespace pe
