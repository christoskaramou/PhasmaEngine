#pragma once
#include "API/Pipeline.h"
#include "API/RenderPass.h"

namespace pe
{
    class Descriptor;
    class Image;
    class CommandBuffer;
    class PassInfo;
    class Queue;

    class BloomPass : public IRenderPassComponent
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

        Image *Output() const { return m_output; }

    protected:
        explicit BloomPass(unsigned stage) : m_stage(stage) {}

    private:
        unsigned m_stage;
        Image *m_output = nullptr;
        std::vector<Image *> m_inputs;
    };

    template <unsigned Stage>
    class BloomStage final : public BloomPass
    {
    public:
        BloomStage() : BloomPass(Stage) {}
    };
} // namespace pe
