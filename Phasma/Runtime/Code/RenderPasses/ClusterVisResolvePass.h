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
            m_lastThinGeometryVersion = ~0ull;
        }
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void DeclareOutputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override;

        void SetScene(Scene *scene) { m_scene = scene; }

    private:
        void EnsureDebugPassInfo();
        void EnsureThinPassInfo();
        void ConfigureThinPassInfo();
        bool IsGiReflectionsActive() const;
        bool ThinWritesVelocity() const;
        bool ThinWritesSrm() const;
        bool ThinWritesAlbedo() const;
        const std::vector<Attachment> &ActiveAttachments(bool thinResolve) const noexcept;

        Image *m_visibility = nullptr;
        Image *m_normal = nullptr;
        Image *m_albedo = nullptr;
        Image *m_srm = nullptr;
        Image *m_velocity = nullptr;
        Image *m_emissive = nullptr;
        Image *m_transparency = nullptr;
        Scene *m_scene = nullptr;
        std::vector<Attachment> m_thinAttachments;
        std::shared_ptr<PassInfo> m_debugPassInfo;
        std::shared_ptr<PassInfo> m_thinPassInfo;
        PassInfo *m_preparedPassInfo = nullptr;
        uint32_t m_preparedDebugMode = 0u;
        bool m_preparedThinResolve = false;
        bool m_thinBuiltHasVelocity = false;
        bool m_thinBuiltHasSrm = false;
        bool m_thinBuiltHasAlbedo = false;
        uint64_t m_lastGeometryVersion = ~0ull;
        uint64_t m_lastDebugGeometryVersion = ~0ull;
        uint64_t m_lastThinGeometryVersion = ~0ull;
    };
} // namespace pe
