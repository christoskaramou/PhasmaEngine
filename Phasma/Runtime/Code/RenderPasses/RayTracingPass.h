#pragma once

#include "Scene/OpenPBRShapes.h"

namespace pe
{
    class Camera;
    class Scene;
    class Image;
    class ImageView;
    class Buffer; // Forward declaration
    class AccelerationStructure;
    class Descriptor;
    class GlobalIlluminationPass;
    class Sampler;

    struct RayTracingPassUBO
    {
        mat4 invViewProj;
        mat4 invView;
        mat4 invProj;
        vec4 camPos;
        uint32_t shadows;
        uint32_t use_Disney_PBR;
        float ibl_intensity;
        uint32_t IBL;
        uint32_t renderMode; // 0=Raster, 1=Hybrid, 2=RayTracing, 3=PathTracing, 4=LivePathTracing
        uint32_t orthographicCamera;
        uint32_t linear_color;    // decode authored colours at hits
        uint32_t env_samples;     // MaterialX hits: openpbr_env_samples (RTCommon cb_envSamples)
        uint32_t frame;           // RTCommon cb_frame: the frame counter sun-disk samples step with
        float sunTanHalfAngle;    // tan of half sun_angular_diameter (RTCommon TraceSunShadow; 0 = hard)
        uint32_t physicalFalloff; // physical_point_falloff (RTCommon cb_physicalFalloff)
        uint32_t shadowMaps;      // RTCommon cb_shadowMaps: ReflectionPass shadows the sun from the cascaded maps
        vec4 lens;                // aperture radius and focus distance in metres; zero distance selects centre autofocus
        vec4 camForward;
        vec4 cascadeViewZ;
        vec4 cascadeTexel;
        vec4 shadowParams; // normal bias, PCF radius in texels, 1 / map size, cascade count
        mat4 shadowCascades[4];
        vec2 jitterDelta;
        uint32_t primaryMotion;
        uint32_t pathSample;
    };

    static_assert(offsetof(RayTracingPassUBO, lens) == 256);
    static_assert(offsetof(RayTracingPassUBO, pathSample) == 604);
    static_assert(sizeof(RayTracingPassUBO) == 608);

    class RayTracingPass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override final;
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void DeclareOutputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;

        std::vector<PassInfo *> GetPassInfos() noexcept override;
        void SyncPathTracingMode();
        uint32_t GetPathSampleCount() const;

        void SetScene(Scene *scene) { m_scene = scene; }

        // A hit build's outcome: the pipeline, or the hit group (index into OpenPBRHitSet::groups) that failed.
        struct HitBuildResult
        {
            std::shared_ptr<PassInfo> info;
            size_t failedGroup = SIZE_MAX;
            std::string error;
        };

        // One hit group per MaterialX shape group after the legacy group (OpenPBRHitSet). SyncHitModules rebuilds at
        // once; PrepareHitBuild returns a build that touches no pass state, for a worker thread, and AdoptHitBuild swaps
        // its result in unless the pass was rebuilt or released since it was prepared.
        void SyncHitModules(const OpenPBRHitSet &set);
        std::function<HitBuildResult()> PrepareHitBuild(const OpenPBRHitSet &set) const;
        bool AdoptHitBuild(const std::shared_ptr<PassInfo> &info, const OpenPBRHitSet &set, uint64_t generation);
        // The same hit groups for another module list (a module whose shape they already hold, or one gone): only the
        // slot table changes. False when the groups differ, which needs a build.
        bool RetargetHitSet(const OpenPBRHitSet &set);
        const OpenPBRHitSet &GetHitSet() const { return m_hitSet; }
        uint64_t GetHitGeneration() const { return m_hitGeneration; }

        // Main thread. A failed group with several shapes builds them alone next time; a lone shape's modules are rejected.
        static void HandleHitGroupFailure(const OpenPBRHitSet &set, size_t group, const std::string &error);

    protected:
        static void DeclareSkinningInput(RGBuilder &builder);

        void BuildTracePipeline();
        void UpdateShapeSlots();

        float m_reflectionMaxDistance = 0.f;
        bool m_probeTracing = false;
        bool m_screenProbes = false;                 // probe tracing for ScreenProbePass
        bool m_reflections = false;                  // probe tracing for ReflectionPass
        std::vector<ImageView *> m_boundShadowViews; // ReflectionPass: the depth maps set 1 binding 10 holds, if live
        static std::vector<ImageView *> MappedShadowViews();

        // Ray tracing pipelines bind descriptor sets (VulkanPipelineImpl), written in place: a rebind during the session
        // marks every frame stale and each frame rewrites only its own sets in its Update, before recording, when its
        // previous use has finished (as for its uniforms). Rewriting them all at once lost the device while frames still
        // read them (a slider drag on a glass sphere's transmission in Full RT, 2026-11-06).
        void RebindDescriptorSets();
        void RebindStaleFrame();
        virtual bool PrepareDerivedDescriptorUpdate() { return true; }
        virtual bool UpdateDerivedDescriptorSets(uint32_t frame) { return true; }
        bool UpdatesFrame(uint32_t frame) const { return m_descriptorFrame == UINT32_MAX || frame == m_descriptorFrame; }
        uint32_t m_descriptorFrame = UINT32_MAX; // the one frame UpdateDescriptorSets writes; UINT32_MAX: all (idle GPU)
        uint32_t m_staleDescriptorFrames = ~0u;
        uint32_t m_traceWidth = 0;  // zero uses the full target width
        uint32_t m_traceHeight = 0; // rays traced per column; 0: the display image's height
        Buffer *m_giFallbackUniform = nullptr;
        Scene *m_scene = nullptr;
        Image *m_display = nullptr;
        Image *m_primaryVelocity = nullptr;
        ::PeFormat m_velocityFormat = PE_FORMAT_UNDEFINED;
        Image *m_rtDepth = nullptr;              // primary-hit depth for RTDepthResolvePass (full RT mode)
        AccelerationStructure *m_tlas = nullptr; // used to check if tlas is updated
        struct FrameBindings
        {
            Buffer *lightStorage = nullptr;
            uint64_t skinningId = 0;
            uint64_t meshInfoId = 0;
        };

        std::vector<FrameBindings> m_frameBindings;
        std::vector<Buffer *> m_uniforms;
        uint64_t m_lastGeometryVersion = 0;
        OpenPBRHitSet m_hitSet;                 // the MaterialX hit groups after the legacy group, in SBT order
        Buffer *m_shapeSlots = nullptr;         // MaterialHitHead's pe_shapeSlots for m_hitSet
        uint64_t m_hitGeneration = 0;           // bumped by every rebuild and release: older prepared builds are stale
        Buffer *m_boundMaterialBytes = nullptr; // the hit groups' bindings follow a repacked buffer or a rebuilt sky
        Image *m_boundEnvRadiance = nullptr;

    private:
        // The sun's cascaded maps for reflection hits: `live` is empty while they are not drawn.
        struct HitShadowMaps
        {
            std::vector<ImageView *> live;
            std::vector<ImageView *> bound;
            Sampler *sampler = nullptr;
        };

        static FrameBindings CurrentFrameBindings(Scene &scene, uint32_t frame);
        bool SceneSetReady(Scene &scene, Descriptor *set0, uint32_t frame) const;
        bool LightingSetReady(Scene &scene, Descriptor *set1, uint32_t frame, HitShadowMaps &shadowMaps) const;
        bool FindHitShadowMaps(Descriptor *set1, HitShadowMaps &maps) const;
        void WriteSceneSet(Scene &scene, Descriptor *set0, uint32_t frame);
        void WriteLightingSet(Scene &scene, Descriptor *set1, uint32_t frame, const HitShadowMaps &shadowMaps);
        void WriteProbeSet(Descriptor *set2, Buffer *uniform, const GlobalIlluminationPass *gi);
        void BindProbeVolume(uint32_t frame);
        void SetShadowMapUniforms(RayTracingPassUBO &ubo, const std::vector<ImageView *> &shadowViews) const;
        void SetLensUniform(RayTracingPassUBO &ubo) const;
        void BarrierSceneBuffers(CommandBuffer *cmd, uint32_t frame);
        void BarrierLiveHistory(CommandBuffer *cmd);

        void CreatePathHistory();
        void ReleasePathHistory();
        void BuildLiveResolve();
        void UpdateLiveResolve();
        void ResolveLivePath(CommandBuffer *cmd);
        bool LiveCameraCut(Scene &scene, const RayTracingPassUBO &ubo);

        std::shared_ptr<PassInfo> m_liveResolve;
        Image *m_guides[3]{};
        Image *m_colors[2]{};
        Image *m_geometry[2]{};
        Image *m_reservoirs[2]{};
        uint32_t m_livePanelCount = 0;
        uint32_t m_nextHistory = 0;
        uint32_t m_linearColor = 0;
        uint64_t m_liveGeometryId = 0;
        uint32_t m_liveMeshCount = 0;
        const Camera *m_pathCamera = nullptr;
        mat4 m_pathProjection{};
        mat4 m_pathView{};
        vec4 m_pathLens{};

        void UpdatePathHistory(Scene &scene, RayTracingPassUBO &ubo);

        struct PathInputs
        {
            Scene *scene;
            uint32_t generation;
            uint64_t geometry;
            uint64_t transforms;
            uint64_t meshConstants;
            uint64_t gi;
            bool openPBR;
            bool ibl;
            bool shadows;
            bool disney;
            uint64_t sky;
            uint64_t radiance;
            uint64_t irradiance;
            uint64_t cameraAndShading;

            bool operator==(const PathInputs &) const = default;
        };

        Image *m_pathHistory = nullptr;
        PathInputs m_pathInputs{};
        uint32_t m_pathSamples = 0;
        uint64_t m_pathFrame = 0; // GetRenderedFrames() after the last traced sample
    };
} // namespace pe
