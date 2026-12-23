#pragma once

#include "RenderPasses/HiZPyramid.h"

namespace pe
{
    class CommandBuffer;
    class Camera;
    class Image;
    class PassInfo;
    class RGBuilder;
    class Scene;

    // Temporal voxel occlusion (Phase 2 voxel debt): builds a Hi-Z depth pyramid ("voxelHiZ", R32F,
    // full mip chain) from the scene depth AFTER the G-buffer (priority 310), so it includes voxel
    // depth (voxels write depth in the G-buffer; they are absent from the depth prepass that feeds the
    // regular two-phase pyramid). Next frame the frustum CullingPass samples this pyramid (VOXEL_HIZ)
    // to cull voxel chunks occluded by last frame's voxels — a 1-frame-late temporal test. Mirrors
    // DepthPyramidPass; the only differences are the source ordering (post-G-buffer) and the dedicated
    // persistent target. Skips entirely when the scene has no arena voxels.
    class VoxelHiZPyramidPass : public IRenderPassComponent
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
        Image *GetPyramid() const { return m_pyramid.GetImage(); }
        bool HasValidHistoryFor(const Scene *scene) const;
        const mat4 &GetLastWrittenViewProjection() const { return m_lastWrittenViewProj; }

    private:
        void AcquireTargets();
        void InvalidateHistory();

        Scene *m_scene = nullptr;
        Image *m_depth = nullptr;
        HiZPyramid m_pyramid;
        std::shared_ptr<PassInfo> m_copyPassInfo; // scene depth (sampled) -> pyramid mip 0
        uint64_t m_lastWrittenFrameCounter = ~0ull;
        const Scene *m_lastWrittenScene = nullptr;
        uint32_t m_lastWrittenSceneGeneration = 0;
        uint64_t m_lastWrittenGeometryVersion = 0;
        const Camera *m_lastWrittenCamera = nullptr;
        mat4 m_lastWrittenStableViewProj = mat4(1.0f);
        mat4 m_lastWrittenViewProj = mat4(1.0f);
    };
} // namespace pe
