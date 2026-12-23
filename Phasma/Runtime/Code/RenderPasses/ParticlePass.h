#pragma once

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
        void SyncOutputState(::PeFormat format);
        void ResolveEmission(CommandBuffer *cmd, Image *depth, const Camera *camera);

        Image *m_reduced = nullptr;
        std::shared_ptr<PassInfo> m_resolveInfo;

        const RenderGraph *m_orderGraph = nullptr;
        bool m_emission = false;
        Scene *m_scene = nullptr;
        uint32_t m_lastBufferVersion = 0;
    };
} // namespace pe
