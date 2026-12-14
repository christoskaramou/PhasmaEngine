#pragma once

namespace pe
{
    class SharpenPass : public IRenderPassComponent
    {
    public:
        SharpenPass();
        ~SharpenPass();

        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override;
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;

    private:
        Image *ResolveInput() const;

        std::vector<std::pair<uint64_t, uint64_t>> m_boundViews;
    };
} // namespace pe
