#pragma once

#include "API/Pipeline.h"

namespace pe
{
    class Scene;
    class CommandBuffer;
    class Image;
    class Buffer;
    class RGBuilder;

    class CullingPass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override {}
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override
        {
            std::vector<PassInfo *> passInfos{m_passInfo.get(), m_sortPassInfo.get()};
            if (m_clusterTraversePassInfo)
                passInfos.push_back(m_clusterTraversePassInfo.get());
            if (m_clusterEmitPassInfo)
                passInfos.push_back(m_clusterEmitPassInfo.get());

            if (m_instanceBvhPassInfo)
                passInfos.push_back(m_instanceBvhPassInfo.get());

            return passInfos;
        }

        void SetScene(Scene *scene) { m_scene = scene; }

    private:
        void AcquirePyramid();
        bool VoxelOcclusionConfigured() const;
        // Temporal voxel Hi-Z is active when occlusion culling is enabled, a voxel pyramid was
        // written last frame, and the scene actually has live arena voxels (else frustum-only).
        bool VoxelOcclusionActive() const;

        Scene *m_scene = nullptr;
        std::unique_ptr<PassInfo> m_sortPassInfo = std::make_unique<PassInfo>();
        std::unique_ptr<PassInfo> m_clusterTraversePassInfo;
        std::unique_ptr<PassInfo> m_clusterEmitPassInfo;
        std::unique_ptr<PassInfo> m_instanceBvhPassInfo;

        // Temporal voxel occlusion: last frame's voxel-inclusive Hi-Z + UBO carrying the producing
        // view-proj tracked by VoxelHiZPyramidPass, so AABB->screen projection matches the pyramid.
        Image *m_voxelHiZ = nullptr;
        std::vector<Buffer *> m_occlusionUniforms;
    };
} // namespace pe
