#pragma once

namespace pe
{
    class CommandBuffer;
    class Image;
    class Scene;

    // Resolves clustered-mesh visibility payloads into the G-buffer MRTs after GbufferOpaquePass.
    class ClusterVisResolvePass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override {}
        void UpdateDescriptorSets() override
        {
            m_lastGeometryVersion = ~0ull;
            m_lastDebugGeometryVersion = ~0ull;
        }
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override;

        void SetScene(Scene *scene) { m_scene = scene; }

    private:
        void EnsureDebugPassInfo();

        Image *m_visibility = nullptr;
        Image *m_normal = nullptr;
        Image *m_albedo = nullptr;
        Image *m_srm = nullptr;
        Image *m_velocity = nullptr;
        Image *m_emissive = nullptr;
        Image *m_transparency = nullptr;
        Scene *m_scene = nullptr;
        std::shared_ptr<PassInfo> m_debugPassInfo;
        PassInfo *m_preparedPassInfo = nullptr;
        uint32_t m_preparedDebugMode = 0u;
        uint64_t m_lastGeometryVersion = ~0ull;
        uint64_t m_lastDebugGeometryVersion = ~0ull;
    };
} // namespace pe
