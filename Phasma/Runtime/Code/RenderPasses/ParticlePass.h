#pragma once

#include "RenderPasses/CameraContinuity.h"

namespace pe
{
    class Scene;
    class RenderGraph;
    class Buffer;
    class Camera;
    class Image;

    class ParticlePass : public IRenderPassComponent
    {
    public:
        ~ParticlePass() override;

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

        void SetScene(Scene *scene) { m_scene = scene; }

        void SetOrderGraph(const RenderGraph *graph) { m_orderGraph = graph; }

    private:
        bool UsesEmissionTarget() const;
        void SyncOutputState(PassInfo &info, ::PeFormat format) const;
        void PrepareLayer(const Image &size, ::PeFormat format);
        void PrepareCoverage(const Image &display);
        void DestroyTargets();
        void ResolveLayer(CommandBuffer *cmd, Image *depth, const Camera *camera);
        void ResolveCoverage(CommandBuffer *cmd, Image *depth, Image *velocity, const Camera &camera);

        Image *m_layer = nullptr; // the particles alone, before a resolve composites them
        std::shared_ptr<PassInfo> m_resolveInfo;

        // With TAA: how much of each edge pixel the nearer surface covers, averaged over the jitter cycle.
        std::array<Image *, 2> m_coverage{};
        uint32_t m_coverageIndex = 0;
        bool m_resetCoverage = false;
        CameraContinuity m_cameraContinuity;
        std::shared_ptr<PassInfo> m_coverageInfo;

        const RenderGraph *m_orderGraph = nullptr;
        bool m_emission = false;
        Scene *m_scene = nullptr;
        uint32_t m_lastBufferVersion = 0;
    };
} // namespace pe
