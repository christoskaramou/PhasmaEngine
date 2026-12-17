#pragma once

#include "GlobalIlluminationPass.h"
#include "RenderPasses/ModulePipelines.h"
#include "ShadowPass.h"
#include <array>
#include <filesystem>

namespace pe
{
    class VirtualShadowMapPass;

    struct ShadowAtlasBinding
    {
        uint64_t atlas = 0;
        uint64_t uniform = 0;
        uint64_t tint = 0;
        uint64_t pageTable = 0;

        bool operator==(const ShadowAtlasBinding &) const = default;
    };

    struct LightPassUBO
    {
        mat4 invViewProj = mat4(1.0f);
        vec4 camPos = vec4(0.0f);
        vec4 camForward = vec4(0.0f);
        uint32_t ssao = 1;
        uint32_t ssr = 0;
        uint32_t IBL = 1;
        float IBL_intensity = 0.75f;
        uint32_t shadows = 1;
        uint32_t use_Disney_PBR = 1;
        uint32_t orthographicCamera = 0;
        float skyboxTanHalfFovY = 1.0f;
        float physical_point_falloff = 0.0f;
        uint32_t forward_plus = 1;
        float fog_density = 0.0f; // 0 = fog off (enable bool resolved CPU-side)
        float fog_start = 0.0f;
        uint32_t linear_color = 0;  // albedo target holds sRGB-encoded albedo
        uint32_t screen_probes = 0; // opaque pass reads ScreenProbePass irradiance
        uint32_t reflections = 0;   // opaque pass reads ReflectionPass radiance
    };

    class Image;
    class ImageView;
    class Buffer;
    class CommandBuffer;
    class Sampler;
    class SceneRendererHost;
    struct Define;
    struct PostProcessProfile;

    // The AO target LightPass samples (nullptr when AO is off) and its cb_ssao flags; SSRPass mirrors both.
    Image *ActiveAmbientOcclusionTarget(SceneRendererHost &renderer, const PostProcessProfile &pp);
    uint32_t EncodeAmbientOcclusionFlags(const PostProcessProfile &pp, const Image *aoRT);

    struct ClusterVisShadeTarget
    {
        void Reset() noexcept;

        std::shared_ptr<PassInfo> passInfo;
        std::vector<ImageView *> shadowFallbackViews;
        std::vector<Image *> boundAO;
        std::vector<Buffer *> boundLightStorage;
        std::vector<Buffer *> boundTileLists;
        std::vector<bool> boundShadowsAvailable;
        std::vector<bool> boundVsmAvailable;
        std::vector<ShadowAtlasBinding> boundVsmAtlas;
        std::vector<uint8_t> shadowSetValid;
        bool boundForwardPlusEnabled = true;
        bool descriptorsBound = false;
    };

    struct StagedLightingShadowVariant
    {
        StagedLightingShadowVariant() = default;
        StagedLightingShadowVariant(const StagedLightingShadowVariant &) = delete;
        StagedLightingShadowVariant &operator=(const StagedLightingShadowVariant &) = delete;
        StagedLightingShadowVariant(StagedLightingShadowVariant &&other) noexcept;
        StagedLightingShadowVariant &operator=(StagedLightingShadowVariant &&other) noexcept;
        ~StagedLightingShadowVariant();

        void Reset() noexcept;

        std::shared_ptr<PassInfo> passInfo;
        std::vector<ImageView *> shadowFallbackViews;
        std::vector<Image *> boundAO;
        std::vector<Buffer *> boundLightStorage;
        std::vector<bool> boundShadowsAvailable;
        std::vector<bool> boundVsmAvailable;
        std::vector<ShadowAtlasBinding> boundVsmAtlas;
        std::vector<uint8_t> shadowSetValid;
        bool boundForwardPlusEnabled = true;
        bool descriptorsBound = false;
        uint32_t cascades = 0;
        uint32_t mapSize = 0;
        bool active = false;
        std::shared_ptr<PassInfo> clusterVisShadePassInfo;
        std::vector<ImageView *> clusterVisShadeShadowFallbackViews;
        std::vector<Image *> clusterVisShadeBoundAO;
        std::vector<Buffer *> clusterVisShadeBoundLightStorage;
        std::vector<bool> clusterVisShadeBoundShadowsAvailable;
        std::vector<bool> clusterVisShadeBoundVsmAvailable;
        std::vector<ShadowAtlasBinding> clusterVisShadeBoundVsmAtlas;
        std::vector<uint8_t> clusterVisShadeShadowSetValid;
        bool clusterVisShadeBoundForwardPlusEnabled = true;
        bool clusterVisShadeDescriptorsBound = false;
        std::array<ClusterVisShadeTarget, 3> clusterVisShadeBuckets;
    };

    class LightOpaquePass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override;
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override;

        void SyncBakedProbes();
        Image *GetBakedProbes() const { return m_bakedProbes; }
        Buffer *GetBakedUniform() const { return m_bakedUniform; }

        [[nodiscard]] bool IsInitialized() const { return !m_uniforms.empty() && m_uniforms.front() != nullptr; }
        [[nodiscard]] bool AreDescriptorsBound() const { return m_descriptorsBound; }
        void SetDescriptorsBound(bool bound) { m_descriptorsBound = bound; }
        [[nodiscard]] uint32_t GetBuiltShadowCascades() const { return m_builtShadowCascades; }
        [[nodiscard]] uint32_t GetBuiltShadowMapSize() const { return m_builtShadowMapSize; }
        [[nodiscard]] bool NeedsShadowVariantRebuild(uint32_t cascades, uint32_t shadowMapSize) const;
        [[nodiscard]] bool PrepareShadowVariant(uint32_t cascades,
                                                uint32_t shadowMapSize,
                                                StagedLightingShadowVariant &out,
                                                const ShadowPass::ShadowResourceView *stagedShadow = nullptr);
        void CommitShadowVariant(StagedLightingShadowVariant &staged);
        bool RebuildShadowVariant();

    private:
        friend class MaterialShadePass; // reads m_uniforms (written only in Init)

        void UpdateDescriptorSetsForCascades(uint32_t cascades);
        void EnsureClusterTileBuffers();
        void EnsureClusterVisShadePassInfo();
        void EnsureClusterClassifyPassInfos();
        void EnsureClusterTileBucketPassInfos();
        void BindClusterClassifyDescriptorSets();
        void BindClusterVisShadeTarget(ClusterVisShadeTarget &target, uint32_t cascades, const char *namePrefix);
        void BindClusterVisShadeDescriptorSets(uint32_t cascades);
        bool HasNonClusteredOpaqueMeshes(Scene *scene);
        void UpdateClusterClassifyFrame(uint32_t frame, uint32_t swapCount, Scene *scene);
        void UpdateClusterVisShadeTargetShadowSet(ClusterVisShadeTarget &target,
                                                  uint32_t frame,
                                                  uint32_t swapCount,
                                                  uint32_t cascadeCount,
                                                  const ShadowPass &shadows,
                                                  bool shadowsAvailable,
                                                  const VirtualShadowMapPass *vsm,
                                                  bool vsmAvailable,
                                                  Image *vsmAtlas,
                                                  const char *namePrefix);
        void UpdateClusterVisShadeTargetSceneSet(ClusterVisShadeTarget &target,
                                                 uint32_t frame,
                                                 uint32_t swapCount,
                                                 Image *aoRT,
                                                 Scene *scene);
        void UpdateClusterVisShadeTargetFrame(ClusterVisShadeTarget &target,
                                              uint32_t frame,
                                              uint32_t swapCount,
                                              uint32_t cascadeCount,
                                              const ShadowPass &shadows,
                                              bool shadowsAvailable,
                                              const VirtualShadowMapPass *vsm,
                                              bool vsmAvailable,
                                              Image *vsmAtlas,
                                              Image *aoRT,
                                              bool forwardPlusEnabled,
                                              bool lightStorageMoved,
                                              Image *screenIrradiance,
                                              Image *reflections,
                                              Scene *scene,
                                              const char *namePrefix);
        void ExecuteClusterMaterialClassify(CommandBuffer *cmd,
                                            uint32_t width,
                                            uint32_t height,
                                            uint32_t tilesX,
                                            uint32_t maxTilesPerBucket,
                                            bool skipLightingPass);
        void UpdateClusterVisShadeShadowSet(uint32_t frame,
                                            uint32_t swapCount,
                                            uint32_t cascadeCount,
                                            const ShadowPass &shadows,
                                            bool shadowsAvailable,
                                            const VirtualShadowMapPass *vsm,
                                            bool vsmAvailable,
                                            Image *vsmAtlas);
        void UpdateClusterVisShadeSceneSet(uint32_t frame, uint32_t swapCount, Image *aoRT, Scene *scene);
        void UpdateClusterVisShadeFrame(uint32_t frame,
                                        uint32_t swapCount,
                                        uint32_t cascadeCount,
                                        const ShadowPass &shadows,
                                        bool shadowsAvailable,
                                        const VirtualShadowMapPass *vsm,
                                        bool vsmAvailable,
                                        Image *vsmAtlas,
                                        Image *aoRT,
                                        bool forwardPlusEnabled,
                                        bool lightStorageMoved,
                                        Image *screenIrradiance,
                                        Image *reflections);

        Image *m_bakedProbes = nullptr;
        Buffer *m_bakedUniform = nullptr;
        Scene *m_bakedScene = nullptr;
        uint32_t m_bakedGeneration = 0;
        std::filesystem::path m_bakedPath;
        std::vector<Buffer *> m_uniforms;
        Image *m_ibl_brdf_lut;
        Image *m_normalRT;
        Image *m_albedoRT;
        Image *m_srmRT;
        Image *m_emissiveRT;
        Image *m_viewportRT;
        Image *m_depthStencilRT;
        Image *m_ssaoRT;
        Image *m_transparencyRT;
        Image *m_visibilityRT = nullptr;
        std::shared_ptr<PassInfo> m_clusterVisShadePassInfo;
        std::vector<ImageView *> m_clusterVisShadeShadowFallbackViews;
        std::vector<bool> m_clusterVisShadeBoundShadowsAvailable;
        std::vector<uint8_t> m_clusterVisShadeShadowSetValid;
        std::vector<bool> m_clusterVisShadeBoundVsmAvailable;
        std::vector<ShadowAtlasBinding> m_clusterVisShadeBoundVsmAtlas;
        std::vector<Image *> m_clusterVisShadeBoundAO;
        std::vector<Buffer *> m_clusterVisShadeBoundLightStorage;
        bool m_clusterVisShadeBoundForwardPlusEnabled = true;
        bool m_clusterVisShadeDescriptorsBound = false;
        std::shared_ptr<PassInfo> m_clusterClassifyResetPassInfo;
        std::shared_ptr<PassInfo> m_clusterClassifyPassInfo;
        std::array<ClusterVisShadeTarget, 3> m_clusterVisShadeBuckets;
        Buffer *m_clusterTileIndirectBuffer = nullptr;
        Buffer *m_clusterTileListBuffer = nullptr;
        uint32_t m_clusterTileListCapacity = 0u;
        std::vector<Image *> m_clusterClassifyBoundVisibility;
        std::vector<Buffer *> m_clusterClassifyBoundMeshConstants;
        std::vector<Buffer *> m_clusterClassifyBoundTileList;
        bool m_clusterClassifyDescriptorsBound = false;
        bool m_clusterTileBucketsReady = false;
        bool m_preparedClusterVisShade = false;
        std::vector<Buffer *> m_shadowFallbackUniforms;
        std::vector<Buffer *> m_forwardPlusFallbackTileData;
        std::vector<Buffer *> m_forwardPlusFallbackLightIndices;
        Image *m_shadowFallbackTexture = nullptr;
        Sampler *m_shadowFallbackSampler = nullptr;
        std::vector<ImageView *> m_shadowFallbackViews;
        std::vector<bool> m_boundShadowsAvailable;
        std::vector<uint8_t> m_shadowSetValid;
        std::vector<bool> m_boundVsmAvailable;
        std::vector<ShadowAtlasBinding> m_boundVsmAtlas;
        bool m_boundForwardPlusEnabled = true;
        bool m_descriptorsBound = false;
        std::vector<Buffer *> m_vsmFallbackUniforms;
        Buffer *m_vsmFallbackPageTable = nullptr;
        std::vector<Image *> m_boundAO;            // per frame: rebind slot 5 without rewriting in-flight frames
        std::vector<Buffer *> m_boundLightStorage; // per frame: a grown light buffer replaces the old one
        LightPassUBO m_ubo;
        uint32_t m_builtShadowCascades = 0;
        uint32_t m_builtShadowMapSize = 0;
        Scene *m_cachedClusterScene = nullptr;
        uint64_t m_cachedClusterGeomVersion = ~0ull;
        bool m_cachedClusterOpenPBR = false;
        bool m_cachedHasClusterGeometry = false;
        bool m_cachedHasNonClusteredMesh = true;
        bool m_cachedHasSkinnedOpaqueMesh = false;
    };

    class LightTransparentPass : public IRenderPassComponent
    {
    public:
        void Composite(CommandBuffer *cmd, bool layer);
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override;
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;
        [[nodiscard]] bool IsInitialized() const { return !m_uniforms.empty() && m_uniforms.front() != nullptr; }
        [[nodiscard]] bool AreDescriptorsBound() const { return m_descriptorsBound; }
        void SetDescriptorsBound(bool bound) { m_descriptorsBound = bound; }
        [[nodiscard]] uint32_t GetBuiltShadowCascades() const { return m_builtShadowCascades; }
        [[nodiscard]] uint32_t GetBuiltShadowMapSize() const { return m_builtShadowMapSize; }
        [[nodiscard]] bool NeedsShadowVariantRebuild(uint32_t cascades, uint32_t shadowMapSize) const;
        [[nodiscard]] bool PrepareShadowVariant(uint32_t cascades,
                                                uint32_t shadowMapSize,
                                                StagedLightingShadowVariant &out,
                                                const ShadowPass::ShadowResourceView *stagedShadow = nullptr);
        void CommitShadowVariant(StagedLightingShadowVariant &staged);
        bool RebuildShadowVariant();

    private:
        void UpdateDescriptorSetsForCascades(uint32_t cascades);

        std::vector<Buffer *> m_uniforms;
        Image *m_ibl_brdf_lut;
        Image *m_normalRT;
        Image *m_albedoRT;
        Image *m_srmRT;
        Image *m_emissiveRT;
        Image *m_viewportRT;
        Image *m_depthStencilRT;
        Image *m_ssaoRT;
        Image *m_transparencyRT;
        std::vector<Buffer *> m_shadowFallbackUniforms;
        std::vector<Buffer *> m_forwardPlusFallbackTileData;
        std::vector<Buffer *> m_forwardPlusFallbackLightIndices;
        Image *m_shadowFallbackTexture = nullptr;
        Sampler *m_shadowFallbackSampler = nullptr;
        std::vector<ImageView *> m_shadowFallbackViews;
        std::vector<bool> m_boundShadowsAvailable;
        std::vector<uint8_t> m_shadowSetValid;
        std::vector<bool> m_boundVsmAvailable;
        std::vector<ShadowAtlasBinding> m_boundVsmAtlas;
        bool m_boundForwardPlusEnabled = true;
        bool m_descriptorsBound = false;
        std::vector<Buffer *> m_vsmFallbackUniforms;
        Buffer *m_vsmFallbackPageTable = nullptr;
        std::vector<Image *> m_boundAO;            // per frame: rebind slot 5 without rewriting in-flight frames
        std::vector<Buffer *> m_boundLightStorage; // per frame: a grown light buffer replaces the old one
        LightPassUBO m_ubo;
        uint32_t m_builtShadowCascades = 0;
        uint32_t m_builtShadowMapSize = 0;
    };

    // Material pass 2 (desktop OpenPBR): MaterialX's generated shading for visibility pixels of MaterialX materials,
    // over LightOpaque's result. Shares LightOpaquePass's bindings (Lighting.hlsl sets 0-3), uniform and push
    // constants; lives in LightPass.cpp for its helpers.
    class MaterialShadePass : public IRenderPassComponent, public ModulePipelines
    {
    public:
        struct StagedShadowVariant
        {
            StagedShadowVariant() = default;
            StagedShadowVariant(const StagedShadowVariant &) = delete;
            StagedShadowVariant &operator=(const StagedShadowVariant &) = delete;
            StagedShadowVariant(StagedShadowVariant &&other) noexcept;
            StagedShadowVariant &operator=(StagedShadowVariant &&other) noexcept;
            ~StagedShadowVariant();

            void Reset() noexcept;

            std::map<uint32_t, std::shared_ptr<PassInfo>> modulePassInfos;
            std::vector<ImageView *> shadowFallbackViews;
            std::vector<bool> boundFrames;
            std::string builtDefines;
            uint32_t cascades = 0;
            uint32_t mapSize = 0;
            bool active = false;
        };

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
        void SyncModules(const std::vector<uint32_t> &modules);
        std::vector<PassInfo *> GetPassInfos() noexcept override;
        std::vector<std::function<void(PassInfo &)>> ModuleBuilders(uint32_t module) const override;
        void AdoptModule(uint32_t module, const std::vector<std::shared_ptr<PassInfo>> &infos) override;
        bool HasModule(uint32_t module) const override { return m_modulePassInfos.contains(module); }
        [[nodiscard]] bool IsInitialized() const { return m_viewportRT != nullptr && !m_boundFrames.empty(); }
        [[nodiscard]] uint32_t GetBuiltShadowCascades() const { return m_builtShadowCascades; }
        [[nodiscard]] uint32_t GetBuiltShadowMapSize() const { return m_builtShadowMapSize; }
        [[nodiscard]] bool NeedsShadowVariantRebuild(uint32_t cascades, uint32_t shadowMapSize) const;
        [[nodiscard]] bool PrepareShadowVariant(uint32_t cascades,
                                                uint32_t shadowMapSize,
                                                StagedShadowVariant &out,
                                                const ShadowPass::ShadowResourceView *stagedShadow = nullptr);
        void CommitShadowVariant(StagedShadowVariant &staged);
        bool RebuildShadowVariant();

    protected:
        virtual std::function<void(PassInfo &)> PipelineBuilder(uint32_t module,
                                                                uint32_t cascades,
                                                                uint32_t shadowMapSize) const;
        virtual std::vector<Define> Defines(uint32_t cascades, uint32_t shadowMapSize) const;
        std::vector<Define> Defines() const;
        virtual bool TargetsReady() const;
        virtual const std::vector<Attachment> &TargetAttachments() const { return m_attachments; }
        void BindSceneDescriptors(PassInfo &info, uint32_t frame);
        void BindEnvironmentDescriptors(PassInfo &info,
                                        uint32_t frame,
                                        const ShadowPass::ShadowResourceView &shadows,
                                        const std::vector<ImageView *> &shadowFallbackViews);
        bool BindModulePassInfosFrame(const std::map<uint32_t, std::shared_ptr<PassInfo>> &passInfos,
                                      uint32_t frame,
                                      const ShadowPass::ShadowResourceView &shadows,
                                      const std::vector<ImageView *> &shadowFallbackViews);
        void BindFrame(uint32_t frame);
        void BindFrameForCascades(uint32_t frame, uint32_t cascades);
        void UpdateDescriptorSetsForCascades(uint32_t cascades);

        std::map<uint32_t, std::shared_ptr<PassInfo>> m_modulePassInfos;
        Image *m_viewportRT = nullptr;
        Image *m_visibility = nullptr;
        Image *m_albedoRT = nullptr; // bound to Ssao when the SSAO target is absent, as LightOpaquePass does
        std::string m_builtDefines;
        bool m_definesMismatch = false;
        uint32_t m_builtShadowCascades = 0;
        uint32_t m_builtShadowMapSize = 0;
        std::vector<bool> m_boundFrames;
        // Its own shadow fallbacks: LightOpaquePass rewrites its copies in its Update, which runs in parallel.
        std::vector<Buffer *> m_shadowFallbackUniforms;
        Image *m_shadowFallbackTexture = nullptr;
        Sampler *m_shadowFallbackSampler = nullptr;
        std::vector<ImageView *> m_shadowFallbackViews;
        std::vector<Buffer *> m_vsmFallbackUniforms;
        Buffer *m_vsmFallbackPageTable = nullptr;
    };

    // OpenPBR forward pass (Phase 6): MaterialX alpha-blend and transmission meshes, shaded by their generated code
    // in a pixel shader (GBufferVS.hlsl + MaterialForward*.slang) and blended over the lit scene far to near, after
    // LightTransparent and Hybrid's ray-traced transparents (they write the viewport and see through these meshes).
    // Material pass 2's bindings, module pipelines and lighting; only the raster pipeline and draws differ.
    class OpenPBRForwardPass : public MaterialShadePass
    {
    public:
        void Init() override;
        void DeclareInputs(RGBuilder &builder) override;
        void DeclareOutputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Destroy() override;

        // The depth of the surfaces that hide what is behind them, when this pass wrote it in the render graph
        // execution under way (it is disabled in scenes without forward meshes); else nullptr.
        Image *GetTransparentDepth() const;

    protected:
        std::function<void(PassInfo &)> PipelineBuilder(uint32_t module,
                                                        uint32_t cascades,
                                                        uint32_t shadowMapSize) const override;
        std::vector<Define> Defines(uint32_t cascades, uint32_t shadowMapSize) const override;
        bool TargetsReady() const override;
        const std::vector<Attachment> &TargetAttachments() const override { return m_attachments; }

    private:
        std::vector<Attachment> m_attachments;
        Image *m_depthStencilRT = nullptr;
        Image *m_velocityRT = nullptr;
        Image *m_coverageRT = nullptr;
        Image *m_transparentDepthRT = nullptr;
        Image *m_opaqueDepthRT = nullptr;              // the scene depth before the forward draws, for depth of field
        uint64_t m_transparentDepthFrame = UINT64_MAX; // SceneRendererHost::GetRenderedFrames() when last written
    };
} // namespace pe
