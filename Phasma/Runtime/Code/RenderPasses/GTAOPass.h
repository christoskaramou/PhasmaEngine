#pragma once

namespace pe
{
    struct PostProcessProfile;
    std::string GTAOQualityDetail(const PostProcessProfile &pp);

    class Buffer;
    class CommandBuffer;
    class Descriptor;
    class Image;
    class PassInfo;
    class RGBuilder;

    class GTAOPass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override;
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void DeclareOutputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override;

    private:
        void AcquireTargets();
        void CreateInternalTargets();
        void DestroyInternalTargets();
        void DestroyReduceDescriptors();

        Image *m_gtaoRT = nullptr;
        Image *m_depthPyramid = nullptr;
        Image *m_rawRT = nullptr;
        Image *m_blurRT = nullptr;
        Image *m_normalRT = nullptr;
        Image *m_depth = nullptr;

        std::shared_ptr<PassInfo> m_depthCopyPassInfo;
        std::shared_ptr<PassInfo> m_depthReducePassInfo;
        std::shared_ptr<PassInfo> m_denoisePassInfo;
        std::shared_ptr<PassInfo> m_upsamplePassInfo;

        std::vector<Descriptor *> m_reduceSets;
        std::vector<Buffer *> m_uniforms;
    };
} // namespace pe
