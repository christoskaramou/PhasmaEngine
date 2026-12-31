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
        uint32_t padding = 0;
        mat4 viewProj = mat4(1.0f);
    };

    class Image;
    class ImageView;
    class Buffer;
    class Camera;
    class CommandBuffer;
    class Descriptor;
    class Sampler;
    class SceneRendererHost;
    struct Define;
    struct PostProcessProfile;

    // The AO target LightPass samples (nullptr when AO is off) and its cb_ssao flags; SSRPass mirrors both.
    Image *ActiveAmbientOcclusionTarget(SceneRendererHost &renderer, const PostProcessProfile &pp);
    uint32_t EncodeAmbientOcclusionFlags(const PostProcessProfile &pp, const Image *aoRT);

    // The lighting shaders' compile-time shadow settings (SHADOWMAP_CASCADES, SHADOWMAP_SIZE).
    struct ShadowConfig
    {
        uint32_t cascades = 0;
        uint32_t mapSize = 0;

        bool operator==(const ShadowConfig &) const = default;
    };

    // Zeroed stand-ins for the shadow maps and light tiles that are off this frame.
    struct LightingFallbacks
    {
        // Fills `views` with what stands in for Lighting.hlsl's Shadow[] at this cascade count.
        void EnsureShadows(std::vector<ImageView *> &views, uint32_t cascades);
        void EnsureForwardPlus();
        void Destroy();

        std::string namePrefix;
        std::vector<Buffer *> shadowUniforms;
        Image *shadowTexture = nullptr;
        Sampler *shadowSampler = nullptr;
        std::vector<Buffer *> vsmUniforms;
        Buffer *vsmPageTable = nullptr;
        std::vector<Buffer *> tileData;
        std::vector<Buffer *> lightIndices;
    };

    // What each frame slot's descriptors point at, so Update rebinds only what moved and only in its own slot.
    struct LightingBindings
    {
        void Clear() noexcept;

        std::vector<ImageView *> shadowFallbackViews;
        std::vector<Image *> ambientOcclusion;
        std::vector<Buffer *> lightStorage;
        std::vector<Buffer *> tileLists;
        std::vector<bool> cascadeShadows;
        std::vector<bool> virtualShadows;
        std::vector<ShadowAtlasBinding> shadowAtlas;
        std::vector<bool> shadowSetValid;
        bool forwardPlus = true;
        bool complete = false;
    };

    struct LightingTarget
    {
        void Reset() noexcept;

        std::shared_ptr<PassInfo> passInfo;
        LightingBindings bindings;
    };

    // Replacement pipelines for a shadow setting change, built and bound before ShadowPass swaps its maps.
    struct StagedLightingShadowVariant
    {
        StagedLightingShadowVariant() = default;
        StagedLightingShadowVariant(const StagedLightingShadowVariant &) = delete;
        StagedLightingShadowVariant &operator=(const StagedLightingShadowVariant &) = delete;
        StagedLightingShadowVariant(StagedLightingShadowVariant &&other) noexcept = default;
        StagedLightingShadowVariant &operator=(StagedLightingShadowVariant &&other) noexcept;
        ~StagedLightingShadowVariant() { Reset(); }

        void Reset() noexcept;
        [[nodiscard]] bool Ready() const { return active && lighting.passInfo && lighting.bindings.complete; }

        LightingTarget lighting;
        LightingTarget clusterFullscreen;
        std::array<LightingTarget, 3> clusterBuckets;
        ShadowConfig config;
        bool active = false;
    };

    struct LightingFrame;

    // A full-screen lighting pass over the G-buffer (LightingPS.hlsl): its targets, uniform, descriptors and
    // shadow-variant swap. LightOpaquePass and LightTransparentPass add what each of them draws.
    class GbufferLightingPass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;

        [[nodiscard]] bool IsInitialized() const { return !m_uniforms.empty() && m_uniforms.front() != nullptr; }
        [[nodiscard]] bool AreDescriptorsBound() const { return m_bindings.complete; }
        void SetDescriptorsBound(bool bound) { m_bindings.complete = bound; }
        [[nodiscard]] uint32_t GetBuiltShadowCascades() const { return m_builtConfig.cascades; }
        [[nodiscard]] uint32_t GetBuiltShadowMapSize() const { return m_builtConfig.mapSize; }
        [[nodiscard]] bool NeedsShadowVariantRebuild(uint32_t cascades, uint32_t shadowMapSize) const;
        [[nodiscard]] bool PrepareShadowVariant(uint32_t cascades,
                                                uint32_t shadowMapSize,
                                                StagedLightingShadowVariant &out,
                                                const ShadowPass::ShadowResourceView *stagedShadow = nullptr);
        virtual void CommitShadowVariant(StagedLightingShadowVariant &staged);
        bool RebuildShadowVariant();

    protected:
        GbufferLightingPass(const char *name, const char *pipelineName, bool transparent);

        // Null on success, else why the variant cannot be used.
        virtual const char *StageShadowVariant(const ShadowPass::ShadowResourceView &shadows,
                                               StagedLightingShadowVariant &out);

        LightingFrame ResolveFrame() const;
        void UpdateLighting(const LightingFrame &frame);
        void WriteUniform(const LightingFrame &frame);

        bool InputsReady() const;
        void BindDescriptors(PassInfo &passInfo,
                             LightingBindings &bindings,
                             uint32_t cascades,
                             const ShadowPass::ShadowResourceView &shadows);
        void BindGbufferSet(Descriptor &set, uint32_t frame);
        [[nodiscard]] bool NeedsFullBind(const LightingBindings &bindings, uint32_t frame) const;
        void RefreshShadowSet(PassInfo &passInfo, LightingBindings &bindings, const LightingFrame &frame);
        bool RefreshAmbientOcclusion(Descriptor &set, LightingBindings &bindings, uint32_t frame);
        void DeclareGbufferInputs(RGBuilder &builder);

        const char *m_name;
        const char *m_pipelineName;
        bool m_transparent;
        std::vector<Buffer *> m_uniforms;
        Image *m_normalRT = nullptr;
        Image *m_albedoRT = nullptr;
        Image *m_srmRT = nullptr;
        Image *m_emissiveRT = nullptr;
        Image *m_viewportRT = nullptr;
        Image *m_depthStencilRT = nullptr;
        Image *m_ssaoRT = nullptr;
        Image *m_transparencyRT = nullptr;
        LightingFallbacks m_fallbacks;
        LightingBindings m_bindings;
        LightPassUBO m_ubo;
        ShadowConfig m_builtConfig;
    };

    class LightOpaquePass : public GbufferLightingPass
    {
    public:
        LightOpaquePass() : GbufferLightingPass("LightOpaque", "lighting_opaque_pipeline", false) {}

        void Init() override;
        void UpdatePassInfo() override;
        void UpdateDescriptorSets() override;
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Destroy() override;
        std::vector<PassInfo *> GetPassInfos() noexcept override;
        void CommitShadowVariant(StagedLightingShadowVariant &staged) override;

        void SyncBakedProbes();
        Image *GetBakedProbes() const { return m_bakedProbes; }
        Buffer *GetBakedUniform() const { return m_bakedUniform; }

    protected:
        const char *StageShadowVariant(const ShadowPass::ShadowResourceView &shadows,
                                       StagedLightingShadowVariant &out) override;

    private:
        friend class MaterialShadePass; // reads m_uniforms (written only in Init)

        struct ClusterClassifyInputs
        {
            Image *visibility = nullptr;
            Buffer *meshConstants = nullptr;
            Buffer *tileList = nullptr;

            bool operator==(const ClusterClassifyInputs &) const = default;
        };

        struct MeshCoverage
        {
            Scene *scene = nullptr;
            uint64_t geometryVersion = ~0ull;
            bool openPBR = false;
            bool clusterGeometry = false;
            bool hasNonClustered = true;
            bool hasSkinnedOpaque = false;
        };

        void EnsureClusterTileBuffers();
        void EnsureClusterPipelines();
        void BindClusterTarget(LightingTarget &target,
                               uint32_t cascades,
                               const ShadowPass::ShadowResourceView &shadows);
        bool BindClusterInputs(LightingTarget &target);
        bool BindClusterGeometry(Descriptor &set, uint32_t frame);
        void RefreshClusterTarget(LightingTarget &target, const LightingFrame &frame);
        void UpdateClusterShading(const LightingFrame &frame);
        ClusterClassifyInputs CurrentClassifyInputs() const;
        bool ClusterClassifyReady() const;
        void BindClusterClassify(uint32_t frame);
        [[nodiscard]] bool HasNonClusteredOpaqueMeshes(Scene *scene);
        void RefreshMeshCoverage(Scene &scene);
        void ClassifyClusterTiles(CommandBuffer *cmd, bool skipLightingPass);
        void ShadeClusterTiles(CommandBuffer *cmd, uint32_t verticesOffset, bool skipLightingPass);

        Image *m_bakedProbes = nullptr;
        Buffer *m_bakedUniform = nullptr;
        Scene *m_bakedScene = nullptr;
        uint32_t m_bakedGeneration = 0;
        std::filesystem::path m_bakedPath;
        Image *m_visibilityRT = nullptr;
        LightingTarget m_clusterFullscreen;
        std::array<LightingTarget, 3> m_clusterBuckets;
        std::shared_ptr<PassInfo> m_clusterClassifyResetPassInfo;
        std::shared_ptr<PassInfo> m_clusterClassifyPassInfo;
        std::vector<ClusterClassifyInputs> m_clusterClassifyBound; // per frame slot
        Buffer *m_clusterTileIndirectBuffer = nullptr;
        Buffer *m_clusterTileListBuffer = nullptr;
        uint32_t m_clusterTileListCapacity = 0u;
        bool m_clusterTileBucketsReady = false;
        bool m_preparedClusterVisShade = false;
        MeshCoverage m_meshCoverage;
    };

    class LightTransparentPass : public GbufferLightingPass
    {
    public:
        LightTransparentPass() : GbufferLightingPass("LightTransparent", "lighting_transparent_pipeline", true) {}

        void Composite(CommandBuffer *cmd, bool layer);
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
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
            StagedShadowVariant(StagedShadowVariant &&other) noexcept = default;
            StagedShadowVariant &operator=(StagedShadowVariant &&other) noexcept;
            ~StagedShadowVariant() { Reset(); }

            void Reset() noexcept;

            std::map<uint32_t, std::shared_ptr<PassInfo>> modulePassInfos;
            std::vector<ImageView *> shadowFallbackViews;
            std::vector<bool> boundFrames;
            std::string builtDefines;
            ShadowConfig config;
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
        [[nodiscard]] uint32_t GetBuiltShadowCascades() const { return m_builtConfig.cascades; }
        [[nodiscard]] uint32_t GetBuiltShadowMapSize() const { return m_builtConfig.mapSize; }
        [[nodiscard]] bool NeedsShadowVariantRebuild(uint32_t cascades, uint32_t shadowMapSize) const;
        [[nodiscard]] bool PrepareShadowVariant(uint32_t cascades,
                                                uint32_t shadowMapSize,
                                                StagedShadowVariant &out,
                                                const ShadowPass::ShadowResourceView *stagedShadow = nullptr);
        void CommitShadowVariant(StagedShadowVariant &staged);
        bool RebuildShadowVariant();

    protected:
        virtual std::function<void(PassInfo &)> PipelineBuilder(uint32_t module, const ShadowConfig &config) const;
        virtual std::vector<Define> Defines(const ShadowConfig &config) const;
        virtual bool TargetsReady() const;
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
        const char *StageShadowVariant(const ShadowPass::ShadowResourceView &shadows, StagedShadowVariant &out);

        std::map<uint32_t, std::shared_ptr<PassInfo>> m_modulePassInfos;
        Image *m_viewportRT = nullptr;
        Image *m_visibility = nullptr;
        Image *m_albedoRT = nullptr; // bound to Ssao when the SSAO target is absent, as LightOpaquePass does
        std::string m_builtDefines;
        bool m_definesMismatch = false;
        ShadowConfig m_builtConfig;
        std::vector<bool> m_boundFrames;
        // Its own shadow fallbacks: LightOpaquePass rewrites its copies in its Update, which runs in parallel.
        LightingFallbacks m_fallbacks{.namePrefix = "MaterialShade"};
        std::vector<ImageView *> m_shadowFallbackViews;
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
        std::function<void(PassInfo &)> PipelineBuilder(uint32_t module, const ShadowConfig &config) const override;
        std::vector<Define> Defines(const ShadowConfig &config) const override;
        bool TargetsReady() const override;

    private:
        void SetForwardConstants(CommandBuffer *cmd, const Scene &scene, const Camera &camera) const;
        void BeginDraws(CommandBuffer *cmd, const char *name, std::vector<Attachment> &attachments) const;
        void BindModule(CommandBuffer *cmd, Scene &scene, uint32_t module, PassInfo &info) const;

        Image *m_depthStencilRT = nullptr;
        Image *m_velocityRT = nullptr;
        Image *m_coverageRT = nullptr;
        Image *m_transparentDepthRT = nullptr;
        Image *m_opaqueDepthRT = nullptr;              // the scene depth before the forward draws, for depth of field
        uint64_t m_transparentDepthFrame = UINT64_MAX; // SceneRendererHost::GetRenderedFrames() when last written
    };
} // namespace pe
