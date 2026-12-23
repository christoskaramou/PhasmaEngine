#pragma once

#include "DepthRaster.h"
#include "OpenPBRMask.h"

#include <memory>
#include <vector>

namespace pe
{
    class Image;
    class CommandBuffer;
    class PassInfo;
    class Scene;

    // The second depth phase of two-phase occlusion culling: adds the meshes OcclusionCullingPass found newly visible to
    // the depth DepthPass wrote, so the G-buffer's EQUAL test sees the nearest surface of both sets. Runs only while
    // SceneSettings::occlusion_culling is on.
    class DepthLatePass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override {}
        void UpdateDescriptorSets() override;
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override;

        void SetScene(Scene *scene) { m_scene = scene; }
        OpenPBRMask &GetMasks() { return m_masks; }
        void SyncMaskModules(Scene &scene, bool enabled)
        {
            // Mask pipelines write the visibility target: build them only while this pass has it.
            if (enabled && m_visibility)
                m_masks.Sync(scene);
            else
                m_masks.Clear();
        }

    private:
        DepthRaster m_raster;
        OpenPBRMask m_masks;
        Image *m_depthStencil = nullptr;
        Image *m_visibility = nullptr;
        Scene *m_scene = nullptr;
    };
} // namespace pe
