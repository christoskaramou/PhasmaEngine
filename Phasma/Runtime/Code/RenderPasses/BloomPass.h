#pragma once
#include "API/Pipeline.h"
#include "API/RenderPass.h"
#include "Render/RenderPassShaderReload.h"

namespace pe
{
    class Descriptor;
    class Image;
    class CommandBuffer;
    class PassInfo;
    class Queue;
    struct PostProcessProfile;

    // Glow levels Resolve blends (2-4); BloomDown3 / BloomDown4 run only when it reads them.
    int EffectiveBloomLevels(const PostProcessProfile &pp);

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
        bool MatchesQuality(const PostProcessProfile &profile) const
        {
            return !m_inputs.empty() && m_levels == EffectiveBloomLevels(profile);
        }

        bool HasResolveInputs() const { return !m_inputs.empty(); }

    protected:
        explicit BloomPass(unsigned stage) : m_stage(stage) {}

    private:
        unsigned m_stage;
        Image *m_output = nullptr;
        std::vector<Image *> m_inputs;
        int m_levels = 0; // Resolve only: BLOOM_LEVELS the bound shader was compiled with
        FailedVariant<int> m_failedVariant;
    };

    template <unsigned Stage>
    class BloomStage final : public BloomPass
    {
    public:
        BloomStage() : BloomPass(Stage) {}
    };
} // namespace pe
