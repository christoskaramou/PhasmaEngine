#pragma once

#include "Render/RenderPassShaderReload.h"

namespace pe
{
    struct PostProcessProfile;
    std::string TAAQualityDetail(const PostProcessProfile &pp);

    class Camera;
    class Image;

    class TAAPass : public IRenderPassComponent
    {
    public:
        TAAPass() = default;
        ~TAAPass() = default;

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
        bool MatchesQuality(const PostProcessProfile &profile) const;

        void GenerateJitter();
        const vec2 &GetProjectionJitter() const { return m_projectionJitter; }
        void RequestHistoryReset() { m_resetHistory = true; }
        Image *GetResolvedImage() const { return m_taaResolved; }

    private:
        Image *OutputImage() const;
        void BindResolveImages(Image *taaOutput);
        bool ConsumeHistoryValid(const Camera &camera);

        Image *m_viewportRT = nullptr;
        Image *m_displayRT = nullptr;
        Image *m_depthStencil = nullptr;
        Image *m_velocityRT = nullptr;
        Image *m_emissiveRT = nullptr;
        Image *m_transparencyRT = nullptr;

        Image *m_historyImage = nullptr;
        Image *m_prevDepth = nullptr; // last frame's depth, for disocclusion
        Image *m_taaResolved = nullptr;
        std::vector<uint64_t> m_boundOutputs;
        bool m_usesHdr = false;
        FailedVariant<uint32_t> m_failedVariant;
        uint32_t m_compiledFlags = 0; // quality flags the bound shader was compiled with

        vec2 m_projectionJitter;
        int m_jitterPhaseCount = 0;
        int m_jitterIndex = 0;
        uint32_t m_jitterFrame = UINT32_MAX; // Frame the Halton index last advanced on
        bool m_historyOrthographic = false;
        bool m_resetHistory{false};
        const Camera *m_historyCamera = nullptr;
        vec3 m_historyFront{0.f};
        uint32_t m_historyFrame = 0;
    };
} // namespace pe
