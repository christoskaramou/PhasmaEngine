#pragma once

#include "OpenPBRMask.h"
#include "VirtualShadowMapPass.h"
#include <optional>

namespace pe
{
    class Image;
    class ImageView;
    class Buffer;
    class CommandBuffer;
    class Sampler;
    class Camera;
    class Scene;

    struct PushConstants_Shadows
    {
        mat4 vp;
        uint32_t jointsCount;
    };

    // Matches Shaders/Field/HingeShadowVS.hlsl.
    struct PushConstants_HingeShadow
    {
        mat4 vp;
        float time;
        uint32_t generation;
        uint32_t base;
    };

    class ShadowPass : public IRenderPassComponent
    {
    public:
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

        struct ShadowResourceView
        {
            const std::vector<Image *> *textures = nullptr;
            const std::vector<Image *> *tints = nullptr;
            const std::vector<Buffer *> *uniforms = nullptr;
            Sampler *sampler = nullptr;
            uint32_t cascadeCount = 0;
            bool hasLiveResources = false;
        };

        [[nodiscard]] bool HasLiveResources() const;
        [[nodiscard]] ShadowResourceView GetResourceView() const;
        [[nodiscard]] uint32_t GetCascadeCount() const { return m_cascadeCount; }
        [[nodiscard]] uint32_t GetShadowMapSize() const { return m_shadowMapSize; }
        static bool RequestCascadeCount(uint32_t cascadeCount);
        static std::optional<uint32_t> GetRequestedCascadeCount();
        static void RestoreRequestedCascadeCount(std::optional<uint32_t> cascadeCount);
        // Every image the lighting passes sample: the depth maps, then the tint maps (Lighting.hlsl's Shadow[]).
        [[nodiscard]] std::vector<Image *> GetTextures() const;
        [[nodiscard]] std::vector<ImageView *> GetTextureViews() const;
        [[nodiscard]] static std::vector<ImageView *> GetTextureViews(const ShadowResourceView &view);
        [[nodiscard]] Buffer *GetUniform(uint32_t frame) const;
        [[nodiscard]] Sampler *GetSampler() const { return m_sampler; }
        [[nodiscard]] float GetCascadeViewZ(uint32_t cascade) const;
        [[nodiscard]] float GetCascadeTexelSizeWorld(uint32_t cascade) const;
        [[nodiscard]] mat4 GetCascadeMatrix(uint32_t cascade) const
        {
            return cascade < m_cascades.size() ? m_cascades[cascade] : mat4(1.0f);
        }
        void SetScene(Scene *scene) { m_scene = scene; }
        OpenPBRMask &GetMasks() { return m_masks; }
        void SyncMaskModules(Scene &scene, bool enabled);
        void SyncLocalTargets(bool enabled);
        bool HasLocalViews() const { return m_localViews.vsmEnabled == 2u; }
        Image *GetLocalAtlas() const { return m_localAtlas; }
        Image *GetLocalTint() const { return m_localTint; }
        Buffer *GetLocalUniform(uint32_t frame) const;
        void ClearDepths(CommandBuffer *cmd);
        // m_voxelPassInfo is the packed-voxel shadow caster (own VS); the framework must see it for
        // shader-reload / pipeline lifecycle alongside the base m_passInfo.
        std::vector<PassInfo *> GetPassInfos() noexcept override
        {
            std::vector<PassInfo *> passInfos{m_passInfo.get()};
            for (PassInfo *info : {m_clusterPullPassInfo.get(),
                                   m_voxelPassInfo.get(),
                                   m_hingePassInfo.get(),
                                   m_cullPassInfo.get(),
                                   m_clusterTraversePassInfo.get(),
                                   m_clusterEmitPassInfo.get(),
                                   m_alphaCutPassInfo.get(),
                                   m_alphaCutPullPassInfo.get(),
                                   m_tintPassInfo.get()})
            {
                if (info)
                    passInfos.push_back(info);
            }

            m_masks.AppendPassInfos(passInfos);
            return passInfos;
        }

    private:
        uint32_t LocalTile(uint32_t index) const;
        const mat4 &LocalMatrix(uint32_t tile) const;
        float LocalTexelSize(uint32_t tile) const;
        void CreateLocalTargets(uint32_t frames, bool tint);
        void DestroyLocalTargets();

        VsmUniforms m_localViews{};
        bool m_localAllocationFailed = false;
        bool m_failedTintRequest = false;
        Image *m_localAtlas = nullptr;
        Image *m_localTint = nullptr;
        std::vector<Buffer *> m_localUniforms;

        OpenPBRMask m_masks;
        bool m_maskEnabled = false;
        friend class LightOpaquePass;
        friend class LightTransparentPass;

        struct StagedResources
        {
            uint32_t cascades = 0;
            uint32_t mapSize = 0;
            std::vector<Image *> textures;
            std::vector<Image *> tints;
            std::vector<Buffer *> uniforms;
            Sampler *sampler = nullptr;
            bool ownsSampler = false;
            bool active = false;
        };

        [[nodiscard]] ShadowResourceView MakeResourceView(const StagedResources *staged) const;
        void CalculateCascades(Camera *camera);
        void DestroyResources();
        bool PrepareResources(uint32_t desiredCascades, uint32_t desiredMapSize, StagedResources &out);
        void CommitResources(StagedResources &staged, StagedResources &oldOut);
        static void DiscardStagedResources(StagedResources &staged);
        bool RebuildResources(uint32_t desiredCascades, uint32_t desiredMapSize);
        void SyncShadowSettings();
        void UploadViews();
        void UpdateDesktopPassInfos(const std::vector<Define> &casterDefines);
        void RetireDesktopPassInfos();
        void UpdateTintPassInfo();
        void BindScene(PassInfo &info, Scene &scene);

        // What this frame's casters need, the same for every view.
        struct CasterSet
        {
            uint32_t meshCount = 0;    // every slot
            uint32_t regularCount = 0; // slots before the voxel arena (every slot on the web)
            uint32_t voxelCount = 0;
            bool web = false; // per-slot caster draws (WebGPU RHI spec decision 9)
            bool webVoxels = false;
            bool masks = false;
            bool clusters = false;
            bool clusterPull = false; // some cluster vertices exist only in the streamed cluster buffers
        };

        // One cascade, or one spot or point-face tile of the local atlas.
        struct ShadowView
        {
            mat4 viewProj;
            std::array<vec4, 6> planes;
            float texelSizeWorld = 0.0f;
            Image *depth = nullptr;
            Image *tint = nullptr;
            uint32_t tile = 0;
            uint32_t depthTileSize = 0;
            uint32_t tintTileSize = 0;
            bool clear = false;
            std::string name;
        };

        [[nodiscard]] CasterSet GatherCasters() const;
        [[nodiscard]] uint32_t SunViewCount() const;
        [[nodiscard]] ShadowView MakeSunView(uint32_t cascade) const;
        [[nodiscard]] ShadowView MakeLocalView(uint32_t index) const;
        void RenderViews(CommandBuffer *cmd);
        void RenderView(CommandBuffer *cmd, const ShadowView &view, const CasterSet &casters);
        void CullCasters(CommandBuffer *cmd, const ShadowView &view, bool useClusters);
        void DrawSolidCasters(CommandBuffer *cmd, const CasterSet &casters, bool clusterPull);
        void DrawVoxelCasters(CommandBuffer *cmd, const CasterSet &casters);
        void DrawHingeCasters(CommandBuffer *cmd, const ShadowView &view);
        void DrawMaskedCasters(CommandBuffer *cmd, const ShadowView &view, bool clusterPull);
        void DrawTints(CommandBuffer *cmd, const ShadowView &view, const CasterSet &casters);
        void PushView(CommandBuffer *cmd, const mat4 &viewProj) const;

        std::vector<Buffer *> m_uniforms;
        std::vector<mat4> m_cascades;
        vec4 m_viewZ = vec4(0.0f);
        vec4 m_texelSizeWorld = vec4(0.0f);
        std::vector<Image *> m_textures{};
        // Half-size RGBA16F per cascade: Transmission casters' transmittance product (rgb) and nearest depth (a).
        // ponytail: always allocated (32 MB at the default 2048 maps) so the lighting descriptors never change with
        // the scene; allocate on the first Transmission mesh if that VRAM matters.
        std::vector<Image *> m_tints{};
        Attachment m_tintAttachment{};
        Sampler *m_sampler = nullptr;
        Scene *m_scene = nullptr;
        std::shared_ptr<PassInfo> m_clusterPullPassInfo;
        std::shared_ptr<PassInfo> m_voxelPassInfo; // packed-voxel shadow caster pipeline
        std::shared_ptr<PassInfo> m_hingePassInfo; // the hinge field's boxes (no vertex buffer)
        std::shared_ptr<PassInfo> m_cullPassInfo;  // per-cascade light-frustum compact
        std::shared_ptr<PassInfo> m_clusterTraversePassInfo;
        std::shared_ptr<PassInfo> m_clusterEmitPassInfo;
        std::shared_ptr<PassInfo> m_alphaCutPassInfo;
        std::shared_ptr<PassInfo> m_alphaCutPullPassInfo;
        std::shared_ptr<PassInfo> m_tintPassInfo; // Transmission casters into m_tints

        std::vector<std::array<vec4, 6>> m_cascadePlanes; // [cascade]
        uint32_t m_cascadeCount = 0;
        uint32_t m_shadowMapSize = 0;
        std::optional<uint32_t> m_pendingCascadeCount;
    };
} // namespace pe
