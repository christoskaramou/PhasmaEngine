#pragma once

#include "Scene/MeshConstants.h"

namespace pe
{
    class Image;
    class Buffer;
    class CommandBuffer;
    class PassInfo;
    class PassInfoAsset;
    class ImageView;
    class Sampler;
    class Scene;

    struct PushConstants_GBuffer
    {
        uint32_t jointsCount;
        float terrainTexScale; // metres per triplanar tile, set for the terrain draw only
        vec2 projJitter;
        vec2 prevProjJitter;
        uint32_t passType;
        uint32_t linearColor;
        uint32_t openpbrForward; // transparent pass: skip MaterialX meshes the forward pass shades (OpenPBR effective)
    };

    class GbufferOpaquePass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override {};
        void UpdateDescriptorSets() override { m_lastGeometryVersion = ~0ull; }
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override
        {
            std::vector<PassInfo *> passInfos{m_passInfo.get()};
            if (m_passInfoDS)
                passInfos.push_back(m_passInfoDS.get());
            if (m_voxelPassInfo)
                passInfos.push_back(m_voxelPassInfo.get());
            if (m_terrainPassInfo)
                passInfos.push_back(m_terrainPassInfo.get());
            if (m_hingePassInfo)
                passInfos.push_back(m_hingePassInfo.get());
            return passInfos;
        }

        void SetScene(Scene *scene) { m_scene = scene; }
        void ClearRenderTargets(CommandBuffer *cmd);
        void ClearDepthStencil(CommandBuffer *cmd);

    private:
        void PassBarriers(CommandBuffer *cmd);

        std::shared_ptr<PassInfo> m_passInfoDS; // double-sided variant (cullMode=eNone)
        std::shared_ptr<PassInfo> m_voxelPassInfo;
        std::shared_ptr<PassInfo> m_terrainPassInfo; // dedicated triplanar-splat terrain pipeline
        std::shared_ptr<PassInfo> m_hingePassInfo;   // the hinge field's boxes (no vertex buffer)

        ResourceHandle<PassInfoAsset> m_passAsset;
        ResourceHandle<PassInfoAsset> m_voxelPassAsset;
        ResourceHandle<PassInfoAsset> m_terrainPassAsset;
        ResourceHandle<PassInfoAsset> m_hingePassAsset;
        Image *m_ibl_brdf_lut;
        Image *m_normalRT;
        Image *m_albedoRT;
        Image *m_srmRT;
        Image *m_velocityRT;
        Image *m_emissiveRT;
        Image *m_viewportRT;
        Image *m_transparencyRT;
        Image *m_depthStencilRT;
        Image *m_visibilityRT = nullptr;

        Scene *m_scene = nullptr;
        uint64_t m_lastGeometryVersion = 0;
        ImageView *m_lastVoxelAtlasView = nullptr;
        Sampler *m_terrainSplatSampler = nullptr;
        ImageView *m_lastTerrainSplatView = nullptr;
        bool m_openpbrActive = false;
    };

    class GbufferTransparentPass : public IRenderPassComponent
    {
    public:
        uint32_t WaterDrawCount() const { return m_waterDrawCount; }
        static bool CaptureTransmission(CommandBuffer *cmd);
        static bool OrderedLayers(const Scene &scene);
        void DrawLayer(CommandBuffer *cmd, Scene &scene, uint32_t slot, uint32_t count,
                       uint32_t firstIndex, int32_t vertexOffset, bool transmission);
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override {};
        void UpdateDescriptorSets() override { m_lastGeometryVersion = ~0ull; }
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override
        {
            std::vector<PassInfo *> passInfos{m_passInfo.get()};
            if (m_weighted)
                passInfos.push_back(m_weighted.get());
            if (m_voxelPassInfo)
                passInfos.push_back(m_voxelPassInfo.get());
            return passInfos;
        }

        void SetScene(Scene *scene) { m_scene = scene; }
        void ClearRenderTargets(CommandBuffer *cmd);
        void ClearDepthStencil(CommandBuffer *cmd);

    private:
        void PassBarriers(CommandBuffer *cmd);

        void DrawWeighted(CommandBuffer *cmd, const PushConstants_GBuffer &constants);
        std::shared_ptr<PassInfo> m_weighted;
        Image *m_weightedColor = nullptr;
        Image *m_weightedEmission = nullptr;
        std::atomic<uint32_t> m_waterDrawCount{0};
        std::shared_ptr<PassInfo> m_voxelPassInfo; // voxel water (transparent variant of voxel_gbuffer)
        ResourceHandle<PassInfoAsset> m_passAsset;
        ResourceHandle<PassInfoAsset> m_voxelPassAsset;
        ImageView *m_lastVoxelAtlasView = nullptr;
        Image *m_ibl_brdf_lut;
        Image *m_normalRT;
        Image *m_albedoRT;
        Image *m_srmRT;
        Image *m_velocityRT;
        Image *m_emissiveRT;
        Image *m_viewportRT;
        Image *m_transparencyRT;
        Image *m_depthStencilRT;

        Scene *m_scene = nullptr;
        uint64_t m_lastGeometryVersion = 0;
    };
} // namespace pe
