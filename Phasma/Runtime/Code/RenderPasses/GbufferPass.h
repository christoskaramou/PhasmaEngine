#pragma once

#include "RenderPasses/GBufferTargets.h"
#include "RenderPasses/PassInfoUtils.h"
#include "Scene/MeshConstants.h"
#include "Scene/Scene.h"

namespace pe
{
    class Buffer;
    class CommandBuffer;
    class HingeField;
    class Image;
    class ImageView;
    class PassInfo;
    class PassInfoAsset;
    class Sampler;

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
        void CreateUniforms(CommandBuffer *cmd) override {}
        void UpdateDescriptorSets() override { m_lastGeometryVersion = ~0ull; }
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override;

        void SetScene(Scene *scene) { m_scene = scene; }

    private:
        void UpdateTerrainTextures(Scene &scene);
        void DrawMeshes(CommandBuffer *cmd, const PushConstants_GBuffer &constants);
        void DrawVoxels(CommandBuffer *cmd, const PushConstants_GBuffer &constants);
        void DrawTerrain(CommandBuffer *cmd, PushConstants_GBuffer constants);
        void DrawHinges(CommandBuffer *cmd, HingeField &hinges);

        SidedPassInfos m_meshes;
        std::shared_ptr<PassInfo> m_voxels;
        std::shared_ptr<PassInfo> m_terrain;
        std::shared_ptr<PassInfo> m_hinges; // the hinge field's boxes (no vertex buffer)

        ResourceHandle<PassInfoAsset> m_meshAsset;
        ResourceHandle<PassInfoAsset> m_voxelAsset;
        ResourceHandle<PassInfoAsset> m_terrainAsset;
        ResourceHandle<PassInfoAsset> m_hingeAsset;

        GBufferTargets m_targets;
        Image *m_viewport = nullptr;
        Scene *m_scene = nullptr;
        Sampler *m_terrainSplatSampler = nullptr;
        ImageView *m_lastVoxelAtlasView = nullptr;
        ImageView *m_lastTerrainSplatView = nullptr;
        uint64_t m_lastGeometryVersion = 0;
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
        void CreateUniforms(CommandBuffer *cmd) override {}
        void UpdateDescriptorSets() override { m_lastGeometryVersion = ~0ull; }
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override;

        void SetScene(Scene *scene) { m_scene = scene; }

    private:
        void RebuildWeighted(const std::string &vertexShader);
        void SetPreblend(bool preblend);
        void DrawWeighted(CommandBuffer *cmd, const PushConstants_GBuffer &constants);
        void DrawMeshBucket(CommandBuffer *cmd,
                            const char *passName,
                            const PushConstants_GBuffer &constants,
                            Buffer *indirect,
                            uint32_t bucket);
        void DrawVoxelWater(CommandBuffer *cmd,
                            const PushConstants_GBuffer &constants,
                            const std::vector<Scene::VoxelTransparentDraw> &draws);

        std::shared_ptr<PassInfo> m_weighted;
        std::shared_ptr<PassInfo> m_voxelWater;
        ResourceHandle<PassInfoAsset> m_meshAsset;
        ResourceHandle<PassInfoAsset> m_voxelAsset;

        GBufferTargets m_targets;
        Image *m_weightedColor = nullptr;
        Image *m_weightedEmission = nullptr;
        Scene *m_scene = nullptr;
        ImageView *m_lastVoxelAtlasView = nullptr;
        uint64_t m_lastGeometryVersion = 0;
        std::atomic<uint32_t> m_waterDrawCount{0};
    };
} // namespace pe
