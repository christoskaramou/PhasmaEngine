#pragma once

#include <array>

namespace pe
{
    class Camera;
    class CommandBuffer;
    class Descriptor;
    class Image;
    class PassInfo;
    class RGBuilder;
    class Scene;

    // Phase 2a of the occlusion-culling plan: builds a Hi-Z depth pyramid (R32F, full
    // mip chain) from the scene depth buffer by min-reducing each level (reverse-Z =>
    // min is the conservative far depth). Runs between the depth prepass (200) and the
    // G-buffer (300). The pyramid is sampled by OcclusionCullingPass (260); the consumer's
    // ReadCompute emits the GENERAL->SHADER_READ_ONLY barrier (see DeclareOutputs).
    //
    // On non-voxel cluster scenes, ping-pongs two pyramids ("depthPyramid" /
    // "depthPyramidPrev") so CullPhase1Pass and OcclusionCullingPass get PrevHiZ from
    // frame N-1 without running VoxelHiZPyramidPass@310.
    //
    // The whole pyramid stays in one GENERAL / UNORDERED_ACCESS state for the entire
    // build (previous level read as a storage image, next level written as a storage
    // image, ordered by a UAV/memory barrier) so it never needs per-subresource layout
    // transitions, which the DX12 backend cannot express.
    class DepthPyramidPass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override;
        void Update() override {}
        void DeclareInputs(RGBuilder &builder) override;
        void DeclareOutputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override;

        void SetScene(Scene *scene);
        void SyncPingPongTarget(Scene &scene, bool enabled);
        Image *GetPyramid() const;
        Image *GetPrevPyramid() const;
        bool HasValidHistoryFor(const Scene *scene) const;
        const mat4 &GetLastWrittenViewProjection() const;

    private:
        static constexpr uint32_t kPingPongCount = 2;

        struct PyramidRecord
        {
            uint32_t slot = 0;
            uint64_t frameCounter = ~0ull;
            const Scene *scene = nullptr;
            uint32_t sceneGeneration = 0;
            const Camera *camera = nullptr;
            mat4 viewProj = mat4(1.0f);
        };

        bool ShouldPingPong() const;
        uint32_t GetWriteSlot() const;
        const PyramidRecord &SelectPrevRecord() const;
        void AcquireTargets();
        void AcquireSlot(uint32_t slot, const char *name);
        void UpdateSlotDescriptorSets(uint32_t slot);
        void DestroySlotDescriptors(uint32_t slot);
        void DestroyDescriptors();
        void InvalidateHistory();

        Scene *m_scene = nullptr;
        Image *m_depth = nullptr;
        std::array<Image *, kPingPongCount> m_pyramids{};
        std::shared_ptr<PassInfo> m_copyPassInfo; // scene depth (sampled) -> pyramid mip 0
        std::array<Descriptor *, kPingPongCount> m_copySets{};
        std::array<std::vector<Descriptor *>, kPingPongCount> m_reduceSets{};
        PyramidRecord m_curr{};
        PyramidRecord m_prev{};
    };
} // namespace pe
