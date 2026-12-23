#pragma once

#include "RenderPasses/GBufferTargets.h"
#include "RenderPasses/PassInfoUtils.h"

namespace pe
{
    class CommandBuffer;
    class Image;
    class PassInfo;
    class Scene;

    // Resolves clustered-mesh visibility payloads into the G-buffer MRTs after GbufferOpaquePass.
    class ClusterVisResolvePass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override {}
        void UpdateDescriptorSets() override;
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void DeclareOutputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override;

        void SetScene(Scene *scene) { m_scene = scene; }

    private:
        // The optional targets of a thin resolve: only what later passes read from direct-shaded pixels.
        struct ThinOutputs
        {
            bool srm = false;
            bool albedo = false;

            bool operator==(const ThinOutputs &) const = default;
        };

        // One compiled resolve. The debug and thin ones are created on first use.
        struct Resolve
        {
            std::shared_ptr<PassInfo> passInfo;
            std::vector<Attachment> attachments;
            uint64_t lastGeometryVersion = ~0ull;
        };

        ThinOutputs GetThinOutputs() const;
        std::vector<Image *> GetThinTargets() const;
        Resolve &SelectResolve();
        void RebuildSurfaceResolve(Resolve &resolve, const char *name, std::vector<Define> defines);
        void RebuildThinResolve();
        void BindSampler(Resolve &resolve, Scene &scene);
        void BindFrame(PassInfo &info, Scene &scene, bool debugView);
        void BindSwVisBuffer(PassInfo &info, Buffer *swVisBuffer);

        GBufferTargets m_targets;
        Image *m_visibility = nullptr;
        Scene *m_scene = nullptr;
        Resolve m_full;
        Resolve m_debug;
        Resolve m_thin;
        ThinOutputs m_thinOutputs;
        Resolve *m_prepared = nullptr; // what Update bound for this frame
    };
} // namespace pe
