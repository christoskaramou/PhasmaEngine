#include "Render/SceneRenderGraph.h"
#include "API/Command.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/Shader.h"
#include "Project/ProjectSelection.h"
#include "Render/ScenePerception.h"
#include "Render/SceneRenderTargets.h"
#include "Render/ScriptRenderPasses.h"
#include "RenderPasses/AabbsPass.h"
#include "RenderPasses/BloomPass.h"
#include "RenderPasses/ClusterVisResolvePass.h"
#include "RenderPasses/CullPhase1Pass.h"
#include "RenderPasses/CullingPass.h"
#include "RenderPasses/ColorGradingPass.h"
#include "RenderPasses/DOFPass.h"
#include "RenderPasses/DepthLatePass.h"
#include "RenderPasses/DepthPass.h"
#include "RenderPasses/DepthPyramidPass.h"
#include "RenderPasses/VoxelHiZPyramidPass.h"
#include "RenderPasses/FXAAPass.h"
#include "RenderPasses/ForwardPlusLightCullingPass.h"
#include "RenderPasses/GTAOPass.h"
#include "RenderPasses/GbufferPass.h"
#include "RenderPasses/GridPass.h"
#include "RenderPasses/LightPass.h"
#include "RenderPasses/GlobalIlluminationPass.h"
#include "RenderPasses/LinesPass.h"
#include "RenderPasses/MotionBlurPass.h"
#include "RenderPasses/OcclusionCullingPass.h"
#include "RenderPasses/ParticleComputePass.h"
#include "RenderPasses/ParticlePass.h"
#include "RenderPasses/ProbeGizmosPass.h"
#include "RenderPasses/RTDepthResolvePass.h"
#include "RenderPasses/RayTracingPass.h"
#include "RenderPasses/ReflectionPass.h"
#include "RenderPasses/ScreenProbePass.h"
#include "RenderPasses/SelectionOutlinePass.h"
#include "RenderPasses/SSAOPass.h"
#include "RenderPasses/SSRPass.h"
#include "RenderPasses/ShadowPass.h"
#include "RenderPasses/SharpenPass.h"
#include "RenderPasses/TAAPass.h"
#include "RenderPasses/TonemapPass.h"
#include "RenderPasses/UpsamplePass.h"
#include "RenderPasses/VirtualShadowMapPass.h"
#include "RenderPasses/VisibilityDebugPass.h"
#include "RenderPasses/MaterialThinPass.h"
#include "RenderPasses/OpenPBRSkinningPass.h"
#include "Scene/HingeField.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Scene/OpenPBRMaterial.h"

namespace pe
{
    namespace
    {
        struct SceneRenderGraphPassDesc
        {
            SceneRenderGraphPassId id;
            uint32_t order;
            const char *name;
            IRenderPassComponent *SceneRenderGraphPassComponents::*component;
        };

        constexpr SceneRenderGraphPassDesc kSceneRenderGraphPasses[] = {
            {SceneRenderGraphPassId::OpenPBRSkinning, 90, "OpenPBRSkinning", &SceneRenderGraphPassComponents::openpbrSkinning},
            {SceneRenderGraphPassId::Culling, 50, "Culling", &SceneRenderGraphPassComponents::culling},
            {SceneRenderGraphPassId::Shadow, 100, "Shadow", &SceneRenderGraphPassComponents::shadow},
            {SceneRenderGraphPassId::CullPhase1, 180, "CullPhase1", &SceneRenderGraphPassComponents::cullPhase1},
            {SceneRenderGraphPassId::Depth, 200, "Depth", &SceneRenderGraphPassComponents::depth},
            {SceneRenderGraphPassId::DepthPyramid, 250, "DepthPyramid", &SceneRenderGraphPassComponents::depthPyramid},
            {SceneRenderGraphPassId::OcclusionCulling, 260, "CullPhase2", &SceneRenderGraphPassComponents::occlusionCulling},
            {SceneRenderGraphPassId::DepthLate, 270, "DepthLate", &SceneRenderGraphPassComponents::depthLate},
            {SceneRenderGraphPassId::GBufferOpaque, 300, "GBufferOpaque", &SceneRenderGraphPassComponents::gbufferOpaque},
            {SceneRenderGraphPassId::ClusterVisResolve, 303, "ClusterVisResolve", &SceneRenderGraphPassComponents::clusterVisResolve},
            {SceneRenderGraphPassId::VoxelHiZ, 310, "VoxelHiZ", &SceneRenderGraphPassComponents::voxelHiZPyramid},
            {SceneRenderGraphPassId::SSAO, 400, "SSAO", &SceneRenderGraphPassComponents::ssao},
            {SceneRenderGraphPassId::GTAO, 400, "GTAO", &SceneRenderGraphPassComponents::gtao},
            {SceneRenderGraphPassId::VisibilityDebug, 305, "VisibilityDebug", &SceneRenderGraphPassComponents::visibilityDebug},
            {SceneRenderGraphPassId::MaterialThin, 307, "MaterialThin", &SceneRenderGraphPassComponents::materialThin},
            {SceneRenderGraphPassId::ForwardPlusLightCulling, 450, "ForwardPlusLightCulling",
             &SceneRenderGraphPassComponents::forwardPlusLightCulling},
            {SceneRenderGraphPassId::VirtualShadowMap, 450, "VirtualShadowMap",
             &SceneRenderGraphPassComponents::virtualShadowMap},
            {SceneRenderGraphPassId::LightOpaque, 500, "LightOpaque", &SceneRenderGraphPassComponents::lightOpaque},
            {SceneRenderGraphPassId::MaterialShade, 510, "MaterialShade", &SceneRenderGraphPassComponents::materialShade},
            {SceneRenderGraphPassId::GlobalIllumination, 460, "GlobalIllumination", &SceneRenderGraphPassComponents::globalIllumination},
            {SceneRenderGraphPassId::ScreenProbes, 470, "ScreenProbes", &SceneRenderGraphPassComponents::screenProbes},
            {SceneRenderGraphPassId::Reflections, 480, "Reflections", &SceneRenderGraphPassComponents::reflections},
            {SceneRenderGraphPassId::GBufferTransparent, 600, "GBufferTransparent",
             &SceneRenderGraphPassComponents::gbufferTransparent},
            {SceneRenderGraphPassId::LightTransparent, 700, "LightTransparent",
             &SceneRenderGraphPassComponents::lightTransparent},
            {SceneRenderGraphPassId::OpenPBRForward, 805, "OpenPBRForward",
             &SceneRenderGraphPassComponents::openpbrForward},
            // After Hybrid's transparent trace and the MaterialX forward pass, which both write glass over the viewport:
            // a line in front of any glass draws over it, one behind it fails its depth (as behind legacy glass).
            {SceneRenderGraphPassId::Lines, 806, "Lines", &SceneRenderGraphPassComponents::lines},
            {SceneRenderGraphPassId::RayTracing, 800, "RayTracing", &SceneRenderGraphPassComponents::rayTracing},
            {SceneRenderGraphPassId::RTDepthResolve, 810, "RTDepthResolve", &SceneRenderGraphPassComponents::rtDepthResolve},
            {SceneRenderGraphPassId::ParticleCompute, 900, "ParticleCompute",
             &SceneRenderGraphPassComponents::particleCompute},
            {SceneRenderGraphPassId::SSR, 1000, "SSR", &SceneRenderGraphPassComponents::ssr},
            {SceneRenderGraphPassId::Aabbs, 1200, "Aabbs", &SceneRenderGraphPassComponents::aabbs},
            {SceneRenderGraphPassId::TAA, 1300, "TAA", &SceneRenderGraphPassComponents::taa},
            {SceneRenderGraphPassId::Upsample, 1500, "Upsample", &SceneRenderGraphPassComponents::upsample},
            {SceneRenderGraphPassId::Tonemap, 2150, "Tonemap", &SceneRenderGraphPassComponents::tonemap},
            {SceneRenderGraphPassId::Sharpen, 2160, "Sharpen", &SceneRenderGraphPassComponents::sharpen},
            {SceneRenderGraphPassId::FXAA, 2170, "FXAA", &SceneRenderGraphPassComponents::fxaa},
            {SceneRenderGraphPassId::BloomBF, 1700, "BloomBF", &SceneRenderGraphPassComponents::bloomBrightFilter},
            {SceneRenderGraphPassId::BloomDown2, 1720, "BloomDown2", &SceneRenderGraphPassComponents::bloomDown2},
            {SceneRenderGraphPassId::BloomDown3, 1740, "BloomDown3", &SceneRenderGraphPassComponents::bloomDown3},
            {SceneRenderGraphPassId::BloomDown4, 1760, "BloomDown4", &SceneRenderGraphPassComponents::bloomDown4},
            {SceneRenderGraphPassId::BloomH, 1800, "BloomH",
             &SceneRenderGraphPassComponents::bloomGaussianBlurHorizontal},
            {SceneRenderGraphPassId::BloomV, 1900, "BloomV",
             &SceneRenderGraphPassComponents::bloomGaussianBlurVertical},
            {SceneRenderGraphPassId::ColorGrading, 2180, "ColorGrading", &SceneRenderGraphPassComponents::colorGrading},
            {SceneRenderGraphPassId::DOF, 2000, "DOF", &SceneRenderGraphPassComponents::dof},
            {SceneRenderGraphPassId::MotionBlur, 2100, "MotionBlur", &SceneRenderGraphPassComponents::motionBlur},
            {SceneRenderGraphPassId::Grid, 2200, "Grid", &SceneRenderGraphPassComponents::grid},
            {SceneRenderGraphPassId::ProbeGizmos, 2210, "ProbeGizmos", &SceneRenderGraphPassComponents::probeGizmos},
            {SceneRenderGraphPassId::Particle, 2300, "Particle", &SceneRenderGraphPassComponents::particle},
            // Before TAA (1300): the temporal resolve de-jitters the outline with the scene.
            {SceneRenderGraphPassId::SelectionOutline, 1250, "SelectionOutline",
             &SceneRenderGraphPassComponents::selectionOutline},
        };

        bool UsesDx12RenderOrchestration()
        {
            return RHII.GetApi() == PE_GRAPHICS_API_DX12;
        }

        void SetPassEnabled(std::span<bool> passEnabled, SceneRenderGraphPassId passId, bool enabled)
        {
            passEnabled[static_cast<size_t>(passId)] = enabled;
        }

        template <class T>
        void CreateSceneRenderGraphPassComponent(OrderedMap<size_t, IRenderPassComponent *> &renderPassComponents)
        {
            renderPassComponents[ID::GetTypeID<T>()] = CreateGlobalComponent<T>();
        }

        template <class T>
        void SetPassScene(IRenderPassComponent *component, Scene &scene)
        {
            if (component)
                static_cast<T *>(component)->SetScene(&scene);
        }

        // The passes a game switches with render settings (screen-space effects and shadows), all of which the web
        // profile supports.
        // ponytail: an explicit list; passes outside it (culling, ray tracing, OpenPBR) have variants the web
        // profile cannot compile. Add a pass here when a browser game misses its shader.
        bool IsWebSettingsPass(SceneRenderGraphPassId id)
        {
            switch (id)
            {
            case SceneRenderGraphPassId::Shadow:
            case SceneRenderGraphPassId::SSAO:
            case SceneRenderGraphPassId::GTAO:
            case SceneRenderGraphPassId::SSR:
            case SceneRenderGraphPassId::FXAA:
            case SceneRenderGraphPassId::TAA:
            case SceneRenderGraphPassId::Sharpen:
            case SceneRenderGraphPassId::Upsample:
            case SceneRenderGraphPassId::Tonemap:
            case SceneRenderGraphPassId::ColorGrading:
            case SceneRenderGraphPassId::BloomBF:
            case SceneRenderGraphPassId::BloomDown2:
            case SceneRenderGraphPassId::BloomDown3:
            case SceneRenderGraphPassId::BloomDown4:
            case SceneRenderGraphPassId::BloomH:
            case SceneRenderGraphPassId::BloomV:
            case SceneRenderGraphPassId::DOF:
            case SceneRenderGraphPassId::MotionBlur:
                return true;
            default:
                return false;
            }
        }

        // The overlays only the editor switches on, baked for the web editor (bake_web_shaders.py --editor).
        bool IsWebEditorPass(SceneRenderGraphPassId id)
        {
            return id == SceneRenderGraphPassId::Grid || id == SceneRenderGraphPassId::Aabbs;
        }

        void InitSceneRenderGraphPassComponent(IRenderPassComponent *component, CommandBuffer *cmd)
        {
            component->Init();
            for (PassInfo *passInfo : component->GetPassInfos())
            {
                if (passInfo)
                    passInfo->DestroyShaders();
            }
            component->UpdatePassInfo();
            component->CreateUniforms(cmd);
        }

        bool ShouldUpdateSceneRenderGraphPass(const SceneRenderGraphPassComponents &components,
                                              const SceneRenderGraphPassCondition &isPassEnabled,
                                              IRenderPassComponent *component)
        {
            if (!component || !component->IsEnabled())
                return false;

            if (component == components.openpbrSkinning)
                return isPassEnabled(SceneRenderGraphPassId::OpenPBRSkinning);
            if (component == components.culling)
                return isPassEnabled(SceneRenderGraphPassId::Culling);
            if (component == components.shadow)
                return isPassEnabled(SceneRenderGraphPassId::Shadow);
            if (component == components.cullPhase1)
                return isPassEnabled(SceneRenderGraphPassId::CullPhase1);
            if (component == components.depth)
                return isPassEnabled(SceneRenderGraphPassId::Depth);
            if (component == components.depthPyramid)
                return isPassEnabled(SceneRenderGraphPassId::DepthPyramid);
            if (component == components.voxelHiZPyramid)
                return isPassEnabled(SceneRenderGraphPassId::VoxelHiZ);
            if (component == components.occlusionCulling)
                return isPassEnabled(SceneRenderGraphPassId::OcclusionCulling);
            if (component == components.depthLate)
                return isPassEnabled(SceneRenderGraphPassId::DepthLate);
            if (component == components.gbufferOpaque)
                return isPassEnabled(SceneRenderGraphPassId::GBufferOpaque);
            if (component == components.clusterVisResolve)
                return isPassEnabled(SceneRenderGraphPassId::ClusterVisResolve);
            if (component == components.gbufferTransparent)
                return isPassEnabled(SceneRenderGraphPassId::GBufferTransparent);
            if (component == components.ssao)
                return isPassEnabled(SceneRenderGraphPassId::SSAO);
            if (component == components.gtao)
                return isPassEnabled(SceneRenderGraphPassId::GTAO);
            if (component == components.forwardPlusLightCulling)
                return isPassEnabled(SceneRenderGraphPassId::ForwardPlusLightCulling);
            if (component == components.virtualShadowMap)
                return isPassEnabled(SceneRenderGraphPassId::VirtualShadowMap);
            if (component == components.lightOpaque)
                return isPassEnabled(SceneRenderGraphPassId::LightOpaque);
            if (component == components.lightTransparent)
                return isPassEnabled(SceneRenderGraphPassId::LightTransparent);
            if (component == components.lines)
                return isPassEnabled(SceneRenderGraphPassId::Lines);
            if (component == components.globalIllumination)
                return isPassEnabled(SceneRenderGraphPassId::GlobalIllumination);
            if (component == components.screenProbes)
                return isPassEnabled(SceneRenderGraphPassId::ScreenProbes);
            if (component == components.reflections)
                return isPassEnabled(SceneRenderGraphPassId::Reflections);
            if (component == components.rayTracing)
                return isPassEnabled(SceneRenderGraphPassId::RayTracing);
            if (component == components.rtDepthResolve)
                return isPassEnabled(SceneRenderGraphPassId::RTDepthResolve);
            if (component == components.particleCompute || component == components.particle)
                return isPassEnabled(SceneRenderGraphPassId::ParticleCompute) ||
                       isPassEnabled(SceneRenderGraphPassId::Particle);
            if (component == components.ssr)
                return isPassEnabled(SceneRenderGraphPassId::SSR);
            if (component == components.fxaa)
                return isPassEnabled(SceneRenderGraphPassId::FXAA);
            if (component == components.aabbs)
                return isPassEnabled(SceneRenderGraphPassId::Aabbs);
            if (component == components.taa)
                return isPassEnabled(SceneRenderGraphPassId::TAA);
            if (component == components.sharpen)
                return isPassEnabled(SceneRenderGraphPassId::Sharpen);
            if (component == components.upsample)
                return isPassEnabled(SceneRenderGraphPassId::Upsample);
            if (component == components.tonemap)
                return isPassEnabled(SceneRenderGraphPassId::Tonemap);
            if (component == components.colorGrading)
                return isPassEnabled(SceneRenderGraphPassId::ColorGrading);
            if (component == components.bloomDown2 || component == components.bloomDown3 ||
                component == components.bloomDown4 ||
                component == components.bloomBrightFilter || component == components.bloomGaussianBlurHorizontal ||
                component == components.bloomGaussianBlurVertical)
            {
                return isPassEnabled(SceneRenderGraphPassId::BloomBF) ||
                       isPassEnabled(SceneRenderGraphPassId::BloomH) ||
                       isPassEnabled(SceneRenderGraphPassId::BloomV);
            }
            if (component == components.dof)
                return isPassEnabled(SceneRenderGraphPassId::DOF);
            if (component == components.motionBlur)
                return isPassEnabled(SceneRenderGraphPassId::MotionBlur);
            if (component == components.grid)
                return isPassEnabled(SceneRenderGraphPassId::Grid);
            if (component == components.probeGizmos)
                return isPassEnabled(SceneRenderGraphPassId::ProbeGizmos);
            if (component == components.selectionOutline)
                return isPassEnabled(SceneRenderGraphPassId::SelectionOutline);

            if (component == components.visibilityDebug)
                return isPassEnabled(SceneRenderGraphPassId::VisibilityDebug);

            if (component == components.materialThin)
                return isPassEnabled(SceneRenderGraphPassId::MaterialThin);

            if (component == components.materialShade)
                return isPassEnabled(SceneRenderGraphPassId::MaterialShade);

            if (component == components.openpbrForward)
                return isPassEnabled(SceneRenderGraphPassId::OpenPBRForward);

            return true;
        }

        // Passes whose shader the browser's bake lacks: off for the rest of the session (IsSceneRenderGraphPassUnavailable).
        std::array<bool, kSceneRenderGraphPassCount> s_unavailablePasses{};

        void ReleaseSceneRenderGraphPassComponent(IRenderPassComponent *component)
        {
            // Before Destroy, which may free secondary pass infos.
            for (PassInfo *info : component->GetPassInfos())
            {
                if (info)
                    CommandBuffer::RetirePipelines(*info);
            }

            // Consumers rebind by comparing pointers: a resource re-created next frame must not land at a
            // freed address while another frame's descriptors still name it.
            RHII.SetDeferDestroy(true);
            component->Destroy();
            RHII.SetDeferDestroy(false);

            // A released pass is skipped by shader reload, like one never initialized.
            for (PassInfo *info : component->GetPassInfos())
            {
                if (info)
                    info->DestroyShaders();
            }
        }

        // Runs a step that creates a pass's shaders. In the browser a module missing from the bake would abort the
        // page; instead the pass is released and stays off, and the editor and game keep running without it.
        // ponytail: passes that only run alongside it (Sharpen after TAA, for example) are not switched with it. The
        // upgrade is to revert the setting that enabled it.
        template <class Step>
        bool RunPassShaderStep(const SceneRenderGraphPassDesc &desc, IRenderPassComponent *component, Step &&step)
        {
            try
            {
                step();
                return true;
            }
            catch (const ShaderVariantMissingError &error)
            {
                ReleaseSceneRenderGraphPassComponent(component);
                CommandBuffer::ClearFramebufferCache();
                s_unavailablePasses[static_cast<size_t>(desc.id)] = true;
                Log::Error(std::string("[Render] '") + desc.name +
                           "' is off for this session: this page's shader bake lacks a module it needs. " +
                           error.what());
                return false;
            }
        }
    } // namespace

    bool IsSceneRenderGraphPassUnavailable(SceneRenderGraphPassId passId)
    {
        return s_unavailablePasses[static_cast<size_t>(passId)];
    }

    std::string SceneRenderGraphPassOrderKey(RenderGraph::PassID passId, const std::string &name)
    {
        return passId >= kScriptRenderPassIdBase ? "script:" + name : name;
    }

    uint32_t GetSceneRenderGraphPassOrder(RenderGraph::PassID passId, const std::string &name, uint32_t defaultOrder)
    {
        const auto &orders = Settings::Get<SceneSettings>().render_pass_orders;
        const auto it = orders.find(SceneRenderGraphPassOrderKey(passId, name));
        return it != orders.end() ? it->second : defaultOrder;
    }

    uint32_t DefaultSceneRenderGraphPassOrder(SceneRenderGraphPassId passId)
    {
        if (!SceneUsesHDR())
        {
            if (passId == SceneRenderGraphPassId::Tonemap)
                return 1600;
            if (passId == SceneRenderGraphPassId::Sharpen)
                return 1400;
            if (passId == SceneRenderGraphPassId::FXAA)
                return 1100;
            if (passId == SceneRenderGraphPassId::ColorGrading)
                return 1950;
        }
        for (const SceneRenderGraphPassDesc &desc : kSceneRenderGraphPasses)
            if (desc.id == passId)
                return desc.order;
        return 0;
    }

    void AddSceneRenderGraphPasses(RenderGraph &renderGraph,
                                   const SceneRenderGraphPassComponents &components,
                                   SceneRenderGraphPassCondition isPassEnabled)
    {
        for (const SceneRenderGraphPassDesc &desc : kSceneRenderGraphPasses)
        {
            auto condition = [isPassEnabled, passId = desc.id]()
            {
                return isPassEnabled(passId);
            };
            renderGraph.AddPass(static_cast<RenderGraph::PassID>(desc.id),
                                GetSceneRenderGraphPassOrder(static_cast<RenderGraph::PassID>(desc.id), desc.name,
                                                             DefaultSceneRenderGraphPassOrder(desc.id)),
                                desc.name,
                                condition,
                                components.*desc.component);
        }
    }

    void CreateSceneRenderGraphPassComponents(OrderedMap<size_t, IRenderPassComponent *> &renderPassComponents,
                                              bool includeRayTracingPass)
    {
        CreateSceneRenderGraphPassComponent<CullingPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<OpenPBRSkinningPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<ShadowPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<CullPhase1Pass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<DepthPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<DepthPyramidPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<VoxelHiZPyramidPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<OcclusionCullingPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<DepthLatePass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<GbufferOpaquePass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<ClusterVisResolvePass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<GbufferTransparentPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<SSAOPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<GTAOPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<ForwardPlusLightCullingPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<VirtualShadowMapPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<LightOpaquePass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<LightTransparentPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<LinesPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<ParticleComputePass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<ParticlePass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<SSRPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<FXAAPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<AabbsPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<TAAPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<SharpenPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<UpsamplePass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<TonemapPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<ColorGradingPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<BloomStage<0>>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<BloomStage<1>>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<BloomStage<2>>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<BloomStage<3>>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<BloomStage<4>>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<BloomStage<5>>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<DOFPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<MotionBlurPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<GridPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<ProbeGizmosPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<SelectionOutlinePass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<VisibilityDebugPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<MaterialThinPass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<MaterialShadePass>(renderPassComponents);
        CreateSceneRenderGraphPassComponent<OpenPBRForwardPass>(renderPassComponents);
        if (includeRayTracingPass)
        {
            CreateSceneRenderGraphPassComponent<GlobalIlluminationPass>(renderPassComponents);
            CreateSceneRenderGraphPassComponent<ScreenProbePass>(renderPassComponents);
            CreateSceneRenderGraphPassComponent<ReflectionPass>(renderPassComponents);
            CreateSceneRenderGraphPassComponent<RayTracingPass>(renderPassComponents);
            CreateSceneRenderGraphPassComponent<RTDepthResolvePass>(renderPassComponents);
        }
    }

    void InitEnabledSceneRenderGraphPassComponents(const SceneRenderGraphPassComponents &components,
                                                   SceneRenderGraphPassCondition isPassEnabled,
                                                   std::span<bool> passInitialized,
                                                   std::span<uint32_t> passLastEnabledFrame,
                                                   CommandBuffer *cmd)
    {
        PE_ASSERT(passInitialized.size() >= kSceneRenderGraphPassCount &&
                      passLastEnabledFrame.size() >= kSceneRenderGraphPassCount,
                  "Scene render graph pass init state span is too small");

        // The web shader bake initialises the settings-driven passes once: the browser player cannot compile a
        // shader, so a pass the game only switches on later (a settings menu, a level) must be in the bake
        // already. A pass that stays disabled is released again by ReleaseDisabledSceneRenderGraphPassComponents.
        static const bool bakeDisabledPasses = ReadRuntimeBakeWebShaders();
        static const bool bakeEditorPasses = ReadRuntimeBakeWebEditorShaders();
        static std::array<bool, kSceneRenderGraphPassCount> baked{};

        // The object-id shaders belong to no pass; the editor bake compiles them here, once.
        static std::once_flag perceptionBake;
        if (bakeDisabledPasses && bakeEditorPasses)
            std::call_once(perceptionBake, BakeWebEditorPerceptionShaders);

        const uint32_t frame = RHII.GetFrameCounter();
        for (const SceneRenderGraphPassDesc &desc : kSceneRenderGraphPasses)
        {
            const size_t index = static_cast<size_t>(desc.id);
            const bool bakePass = IsWebSettingsPass(desc.id) || (bakeEditorPasses && IsWebEditorPass(desc.id));
            const bool bakeNow = bakeDisabledPasses && !baked[index] && bakePass;
            baked[index] = true;
            if (!isPassEnabled(desc.id) && !bakeNow)
                continue;

            passLastEnabledFrame[index] = frame;
            if (passInitialized[index])
                continue;

            IRenderPassComponent *component = components.*desc.component;
            if (!component)
                continue;

            const auto init = [&]()
            {
                InitSceneRenderGraphPassComponent(component, cmd);
            };
            if (RunPassShaderStep(desc, component, init))
                passInitialized[index] = true;
        }
    }

    void ReleaseDisabledSceneRenderGraphPassComponents(const SceneRenderGraphPassComponents &components,
                                                       std::span<bool> passInitialized,
                                                       std::span<const uint32_t> passLastEnabledFrame)
    {
        PE_ASSERT(passInitialized.size() >= kSceneRenderGraphPassCount &&
                      passLastEnabledFrame.size() >= kSceneRenderGraphPassCount,
                  "Scene render graph pass init state span is too small");

        // Each frame waits for the frame that used its command buffer before recording, so once more frames than
        // there are in flight have started since a pass last ran, the GPU is done with everything it owns.
        const uint32_t releaseAfter = std::max(kSceneRenderGraphPassReleaseFrames, RHII.GetSwapchainImageCount() + 1);
        const uint32_t frame = RHII.GetFrameCounter();
        bool released = false;
        for (const SceneRenderGraphPassDesc &desc : kSceneRenderGraphPasses)
        {
            const size_t index = static_cast<size_t>(desc.id);
            if (!passInitialized[index] || frame - passLastEnabledFrame[index] <= releaseAfter)
                continue;

            if (IRenderPassComponent *component = components.*desc.component)
                ReleaseSceneRenderGraphPassComponent(component);

            passInitialized[index] = false;
            released = true;
        }

        // Cached framebuffers are keyed by attachment view pointers, which the released images no longer own.
        if (released)
            CommandBuffer::ClearFramebufferCache();
    }

    void ResizeInitializedSceneRenderGraphPassComponents(const SceneRenderGraphPassComponents &components,
                                                         std::span<bool> passInitialized,
                                                         uint32_t width,
                                                         uint32_t height,
                                                         bool rebuildPipelines)
    {
        PE_ASSERT(passInitialized.size() >= kSceneRenderGraphPassCount,
                  "Scene render graph pass init state span is too small");

        for (const SceneRenderGraphPassDesc &desc : kSceneRenderGraphPasses)
        {
            const size_t index = static_cast<size_t>(desc.id);
            if (!passInitialized[index])
                continue;

            IRenderPassComponent *component = components.*desc.component;
            if (!component)
            {
                passInitialized[index] = false;
                continue;
            }

            component->Resize(width, height);
            const auto infos = component->GetPassInfos();
            const bool selfManagedResize = desc.id == SceneRenderGraphPassId::Depth ||
                                           desc.id == SceneRenderGraphPassId::DepthLate ||
                                           desc.id == SceneRenderGraphPassId::ClusterVisResolve;
            const bool usesSceneColor = !selfManagedResize &&
                                        (desc.id == SceneRenderGraphPassId::TAA ||
                                         std::any_of(infos.begin(), infos.end(), [](const PassInfo *info)
                                                     { return info && (!info->colorFormats.empty() || info->acceleration.rayGen); }));
            if (rebuildPipelines && usesSceneColor)
            {
                const auto rebuild = [&]()
                {
                    for (PassInfo *info : infos)
                    {
                        if (info)
                            info->DestroyShaders();
                    }

                    component->UpdatePassInfo();
                    component->UpdateDescriptorSets();
                };
                if (!RunPassShaderStep(desc, component, rebuild))
                    passInitialized[index] = false;
            }
        }
    }

    void DestroyInitializedSceneRenderGraphPassComponents(const SceneRenderGraphPassComponents &components,
                                                          std::span<bool> passInitialized)
    {
        PE_ASSERT(passInitialized.size() >= kSceneRenderGraphPassCount,
                  "Scene render graph pass init state span is too small");

        for (const SceneRenderGraphPassDesc &desc : kSceneRenderGraphPasses)
        {
            const size_t index = static_cast<size_t>(desc.id);
            if (!passInitialized[index])
                continue;

            if (IRenderPassComponent *component = components.*desc.component)
                component->Destroy();
            passInitialized[index] = false;
        }
    }

    SceneRenderGraphPassComponents GetGlobalSceneRenderGraphPassComponents()
    {
        SceneRenderGraphPassComponents scenePasses{};
        scenePasses.culling = GetGlobalComponent<CullingPass>();
        scenePasses.openpbrSkinning = GetGlobalComponent<OpenPBRSkinningPass>();
        scenePasses.shadow = GetGlobalComponent<ShadowPass>();
        scenePasses.cullPhase1 = GetGlobalComponent<CullPhase1Pass>();
        scenePasses.depth = GetGlobalComponent<DepthPass>();
        scenePasses.depthPyramid = GetGlobalComponent<DepthPyramidPass>();
        scenePasses.voxelHiZPyramid = GetGlobalComponent<VoxelHiZPyramidPass>();
        scenePasses.occlusionCulling = GetGlobalComponent<OcclusionCullingPass>();
        scenePasses.depthLate = GetGlobalComponent<DepthLatePass>();
        scenePasses.gbufferOpaque = GetGlobalComponent<GbufferOpaquePass>();
        scenePasses.clusterVisResolve = GetGlobalComponent<ClusterVisResolvePass>();
        scenePasses.ssao = GetGlobalComponent<SSAOPass>();
        scenePasses.gtao = GetGlobalComponent<GTAOPass>();
        scenePasses.forwardPlusLightCulling = GetGlobalComponent<ForwardPlusLightCullingPass>();
        scenePasses.virtualShadowMap = GetGlobalComponent<VirtualShadowMapPass>();
        scenePasses.lightOpaque = GetGlobalComponent<LightOpaquePass>();
        scenePasses.gbufferTransparent = GetGlobalComponent<GbufferTransparentPass>();
        scenePasses.lightTransparent = GetGlobalComponent<LightTransparentPass>();
        scenePasses.lines = GetGlobalComponent<LinesPass>();
        scenePasses.globalIllumination = GetGlobalComponent<GlobalIlluminationPass>();
        scenePasses.screenProbes = GetGlobalComponent<ScreenProbePass>();
        scenePasses.reflections = GetGlobalComponent<ReflectionPass>();
        scenePasses.rayTracing = GetGlobalComponent<RayTracingPass>();
        scenePasses.rtDepthResolve = GetGlobalComponent<RTDepthResolvePass>();
        scenePasses.particleCompute = GetGlobalComponent<ParticleComputePass>();
        scenePasses.particle = GetGlobalComponent<ParticlePass>();
        scenePasses.ssr = GetGlobalComponent<SSRPass>();
        scenePasses.fxaa = GetGlobalComponent<FXAAPass>();
        scenePasses.aabbs = GetGlobalComponent<AabbsPass>();
        scenePasses.taa = GetGlobalComponent<TAAPass>();
        scenePasses.sharpen = GetGlobalComponent<SharpenPass>();
        scenePasses.upsample = GetGlobalComponent<UpsamplePass>();
        scenePasses.tonemap = GetGlobalComponent<TonemapPass>();
        scenePasses.colorGrading = GetGlobalComponent<ColorGradingPass>();
        scenePasses.bloomBrightFilter = GetGlobalComponent<BloomStage<0>>();
        scenePasses.bloomDown2 = GetGlobalComponent<BloomStage<1>>();
        scenePasses.bloomDown3 = GetGlobalComponent<BloomStage<2>>();
        scenePasses.bloomDown4 = GetGlobalComponent<BloomStage<3>>();
        scenePasses.bloomGaussianBlurHorizontal = GetGlobalComponent<BloomStage<4>>();
        scenePasses.bloomGaussianBlurVertical = GetGlobalComponent<BloomStage<5>>();
        scenePasses.dof = GetGlobalComponent<DOFPass>();
        scenePasses.motionBlur = GetGlobalComponent<MotionBlurPass>();
        scenePasses.grid = GetGlobalComponent<GridPass>();
        scenePasses.probeGizmos = GetGlobalComponent<ProbeGizmosPass>();
        scenePasses.selectionOutline = GetGlobalComponent<SelectionOutlinePass>();
        scenePasses.visibilityDebug = GetGlobalComponent<VisibilityDebugPass>();
        scenePasses.materialThin = GetGlobalComponent<MaterialThinPass>();
        scenePasses.materialShade = GetGlobalComponent<MaterialShadePass>();
        scenePasses.openpbrForward = GetGlobalComponent<OpenPBRForwardPass>();
        return scenePasses;
    }

    void UpdateSceneRenderGraphPassStates(std::span<bool> passEnabled, bool hasRayTracingGeometry)
    {
        PE_ASSERT(passEnabled.size() >= kSceneRenderGraphPassCount, "Scene render graph pass state span is too small");

        std::fill(passEnabled.begin(), passEnabled.end(), false);

        // The master switch + active post-process profile were resolved at the top of
        // Scene::UpdateCameras() THIS frame, before cameras computed projection jitter from
        // ActivePostProcessProfile().taa. Read the already-resolved state here (re-resolving would
        // let the camera and this gating disagree on the frame a volume is crossed / the node toggled).
        // Master-switch scope: when inactive (node disabled / deleted / absent) the active profile is
        // all-off (kills post-process) and shadows are dropped below. Performance/debug toggles
        // (culling, Forward+, grid, AABBs) are independent of it and keep reading gs.
        const bool settingsActive = SceneSettingsActive();

        Scene *activeScene = GetActiveScene();
        if (activeScene)
            activeScene->SyncOpenPBRSkinningBuffers();

        const bool skinning = activeScene && activeScene->GetOpenPBRSkinningBuffer(RHII.GetFrameIndex());
        const bool hasArenaVoxels = activeScene && activeScene->HasArenaVoxels();
        const bool materialModules = SceneUsesOpenPBR() && activeScene && !activeScene->GetOpenPBRModules().empty();
        const bool forwardModules = SceneUsesOpenPBR() &&
                                    activeScene &&
                                    !activeScene->GetOpenPBRForwardModules().empty();
        const auto &gs = Settings::Get<SceneSettings>();
        const auto &pp = ActivePostProcessProfile();

        const bool renderRaster = (gs.render_mode != RenderMode::RayTracing) || !hasRayTracingGeometry;
        const bool renderRayTracing = (gs.render_mode != RenderMode::Raster) && hasRayTracingGeometry;
        const bool needVelocity = SceneNeedsVelocityRT(hasRayTracingGeometry);
        const bool renderSSR = pp.ssr && renderRaster;
        // As in Unreal, Lumen reflections (ReflectionPass, on with GI) replace screen-space reflections.
        const bool lumenReflections = gs.global_illumination && hasRayTracingGeometry;
#if defined(PE_ANDROID)
        // LightPass forces m_ubo.ssao = 0 on Android until native AO passes are validated there; skip GTAO compute too.
        const bool gtaoEnabled = false;
#else
        const bool gtaoEnabled = pp.gtao;
#endif
        const bool renderGTAO = gtaoEnabled && renderRaster;
        const bool renderSSAO = pp.ssao && !gtaoEnabled && renderRaster;
        const bool probeGizmoToggled = gs.draw_gi_probes || gs.draw_screen_probes;
        const bool probeGizmos = gs.global_illumination && hasRayTracingGeometry && probeGizmoToggled;
        const bool editorOverlays = gs.draw_aabbs || gs.draw_grid || probeGizmos;
        const bool needDepth = renderRaster || needVelocity || pp.dof || pp.motion_blur || editorOverlays;
        const bool needGBuffer = renderRaster || needVelocity || renderSSR || renderSSAO || renderGTAO;

        const bool useVsm = SceneUsesVirtualShadowMaps() && settingsActive;

        if (UsesDx12RenderOrchestration())
        {
            const bool dx12RayTracing = renderRayTracing;
            const bool dx12RenderRaster = renderRaster || !dx12RayTracing;
            const bool dx12RtOnly = dx12RayTracing && !dx12RenderRaster;
            const bool dx12RenderTAA = pp.taa && (dx12RenderRaster || dx12RtOnly);
            const bool dx12NeedVelocity = needVelocity;
            const bool dx12NeedDepth = dx12RenderRaster || dx12NeedVelocity || editorOverlays;
            const bool dx12NeedGBuffer = dx12RenderRaster || dx12NeedVelocity;

            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Culling, true);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::OpenPBRSkinning, skinning && dx12NeedDepth);
            SetPassEnabled(passEnabled,
                           SceneRenderGraphPassId::Shadow,
                           settingsActive && gs.shadows && dx12RenderRaster && !useVsm);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::VirtualShadowMap, useVsm && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::CullPhase1, gs.occlusion_culling && dx12NeedDepth);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Depth, dx12NeedDepth);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::DepthPyramid, gs.occlusion_culling && dx12NeedDepth);
            // Phase 2 + late depth gate on needDepth (not needGBuffer): whenever the depth prepass
            // draws set A only, set B must be added back so depth-only consumers (DOF/motion/etc) see
            // a complete depth buffer. needGBuffer is a subset of needDepth, so this never under-runs.
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::OcclusionCulling, gs.occlusion_culling && dx12NeedDepth);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::DepthLate, gs.occlusion_culling && dx12NeedDepth);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::GBufferOpaque, dx12NeedGBuffer);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::ClusterVisResolve,
                           SceneUsesClusterVisBuffer() && dx12NeedGBuffer);
            SetPassEnabled(passEnabled,
                           SceneRenderGraphPassId::VoxelHiZ,
                           gs.occlusion_culling && dx12NeedDepth && hasArenaVoxels);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::SSAO, pp.ssao && !gtaoEnabled && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::GTAO, gtaoEnabled && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::ForwardPlusLightCulling,
                           gs.forward_plus && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::LightOpaque, dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::GlobalIllumination, gs.global_illumination && hasRayTracingGeometry);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::ScreenProbes, gs.global_illumination && hasRayTracingGeometry && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Reflections, gs.global_illumination && hasRayTracingGeometry && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::GBufferTransparent, dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::LightTransparent, dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Lines, dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::RayTracing, dx12RayTracing);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::RTDepthResolve, dx12RtOnly);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::ParticleCompute, dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Particle, dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::SSR, pp.ssr && dx12RenderRaster && !lumenReflections);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::FXAA, pp.fxaa && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Aabbs, gs.draw_aabbs);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::TAA, dx12RenderTAA);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Sharpen, dx12RenderTAA && pp.cas_sharpening);
            SetPassEnabled(passEnabled,
                           SceneRenderGraphPassId::Upsample,
                           (!pp.taa && dx12RenderRaster) || (dx12RtOnly && !dx12RenderTAA));
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Tonemap, SceneUsesHDR() || pp.tonemapping);
            SetPassEnabled(passEnabled,
                           SceneRenderGraphPassId::ColorGrading,
                           pp.color_grading && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomBF, pp.bloom && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomDown2, pp.bloom && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomDown3, pp.bloom && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomDown4, pp.bloom && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomH, pp.bloom && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomV, pp.bloom && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::DOF, pp.dof && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::MotionBlur, pp.motion_blur && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Grid, gs.draw_grid);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::ProbeGizmos, probeGizmos);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::SelectionOutline,
                           gs.selection_outline && (dx12RenderRaster || dx12RayTracing));

            SetPassEnabled(passEnabled, SceneRenderGraphPassId::VisibilityDebug, SceneUsesOpenPBRDebug() && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::MaterialThin,
                           materialModules && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::MaterialShade,
                           materialModules && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::OpenPBRForward,
                           forwardModules && dx12RenderRaster);

            return;
        }

        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Culling, true);
        SetPassEnabled(passEnabled,
                       SceneRenderGraphPassId::Shadow,
                       settingsActive && gs.shadows && renderRaster && !useVsm);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::VirtualShadowMap, useVsm && renderRaster);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::CullPhase1, gs.occlusion_culling && needDepth);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Depth, needDepth);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::DepthPyramid, gs.occlusion_culling && needDepth);
        // Phase 2 + late depth gate on needDepth (not needGBuffer): whenever the depth prepass draws
        // set A only, set B must be added back so depth-only consumers see a complete depth buffer.
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::OcclusionCulling, gs.occlusion_culling && needDepth);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::DepthLate, gs.occlusion_culling && needDepth);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::GBufferOpaque, needGBuffer);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::ClusterVisResolve,
                       SceneUsesClusterVisBuffer() && needGBuffer);
        SetPassEnabled(passEnabled,
                       SceneRenderGraphPassId::VoxelHiZ,
                       gs.occlusion_culling && needDepth && hasArenaVoxels);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::SSAO, renderSSAO);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::GTAO, renderGTAO);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::ForwardPlusLightCulling, gs.forward_plus && renderRaster);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::LightOpaque, renderRaster);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::GlobalIllumination, gs.global_illumination && hasRayTracingGeometry);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::ScreenProbes, gs.global_illumination && hasRayTracingGeometry && renderRaster);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Reflections, gs.global_illumination && hasRayTracingGeometry && renderRaster);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::GBufferTransparent, renderRaster);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::LightTransparent, renderRaster);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Lines, renderRaster);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::RayTracing, renderRayTracing);
        // Full RT only: raster never writes depth that frame, so the ray-traced primary-hit depth
        // must be stamped in for the depth-testing overlays (grid, lines, selection outline).
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::RTDepthResolve, renderRayTracing && !renderRaster);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::ParticleCompute, true);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Particle, true);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::SSR, renderSSR && !lumenReflections);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::FXAA, pp.fxaa);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Aabbs, gs.draw_aabbs);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::TAA, pp.taa);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Sharpen, pp.taa && pp.cas_sharpening);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Upsample, !pp.taa);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Tonemap, SceneUsesHDR() || pp.tonemapping);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::ColorGrading, pp.color_grading);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomBF, pp.bloom);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomDown2, pp.bloom);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomDown3, pp.bloom);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomDown4, pp.bloom);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomH, pp.bloom);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomV, pp.bloom);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::DOF, pp.dof);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::MotionBlur, pp.motion_blur);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Grid, gs.draw_grid);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::ProbeGizmos, probeGizmos);
        // Outline composites into "viewport" (x-ray mask, no depth) before TAA/Upsample, so it works
        // over either the raster or the ray-traced image -- gate on "did any color producer write
        // viewport", not raster-only, else full RT (renderRaster == false) silently drops the outline.
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::SelectionOutline,
                       gs.selection_outline && (renderRaster || renderRayTracing));

        SetPassEnabled(passEnabled, SceneRenderGraphPassId::OpenPBRSkinning, skinning && needDepth);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::VisibilityDebug, SceneUsesOpenPBRDebug() && renderRaster);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::MaterialThin,
                       materialModules && renderRaster);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::MaterialShade,
                       materialModules && renderRaster);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::OpenPBRForward,
                       forwardModules && renderRaster);
    }

    void UpdateSceneRenderGraphPassComponents(const OrderedMap<size_t, IRenderPassComponent *> &renderPassComponents,
                                              const SceneRenderGraphPassComponents &components,
                                              const SceneRenderGraphPassCondition &isPassEnabled)
    {
        // Pipeline creation follows dirty-built module IDs before concurrent descriptor updates.
        if (Scene *scene = GetActiveScene())
        {
            if (components.depthPyramid)
            {
                const bool enabled = ShouldUpdateSceneRenderGraphPass(components, isPassEnabled, components.depthPyramid);
                static_cast<DepthPyramidPass *>(components.depthPyramid)->SyncPingPongTarget(*scene, enabled);
            }

            if (components.depth)
            {
                const bool enabled = ShouldUpdateSceneRenderGraphPass(components, isPassEnabled, components.depth);
                static_cast<DepthPass *>(components.depth)->SyncMaskModules(*scene, enabled);
            }

            if (components.depthLate)
            {
                const bool enabled = ShouldUpdateSceneRenderGraphPass(components, isPassEnabled, components.depthLate);
                static_cast<DepthLatePass *>(components.depthLate)->SyncMaskModules(*scene, enabled);
            }

            if (components.shadow)
            {
                const bool enabled = ShouldUpdateSceneRenderGraphPass(components, isPassEnabled, components.shadow);
                static_cast<ShadowPass *>(components.shadow)->SyncMaskModules(*scene, enabled);
            }

            if (components.virtualShadowMap)
            {
                auto *vsm = static_cast<VirtualShadowMapPass *>(components.virtualShadowMap);
                vsm->SyncMaskModules(*scene, ShouldUpdateSceneRenderGraphPass(components, isPassEnabled, vsm));
            }
        }

        // Publish shadow cascades before consumers (LightPass, ReflectionPass, RayTracingPass) read them concurrently.
        IRenderPassComponent *updatedShadow = nullptr;
        if (components.shadow && ShouldUpdateSceneRenderGraphPass(components, isPassEnabled, components.shadow))
        {
            for (auto &rc : renderPassComponents)
            {
                if (rc == components.shadow)
                {
                    rc->Update();
                    updatedShadow = rc;
                    break;
                }
            }
        }

        std::vector<std::shared_future<void>> futures;
        futures.reserve(renderPassComponents.size());
        for (auto &rc : renderPassComponents)
        {
            if (rc == updatedShadow || !ShouldUpdateSceneRenderGraphPass(components, isPassEnabled, rc))
                continue;

            futures.push_back(ThreadPool::Update.Enqueue([rc]()
                                                         { rc->Update(); }));
        }

        for (auto &future : futures)
            future.wait();
    }

    void SetSceneRenderGraphPassScene(const SceneRenderGraphPassComponents &components, Scene &scene)
    {
        SetPassScene<CullingPass>(components.culling, scene);
        SetPassScene<ShadowPass>(components.shadow, scene);
        SetPassScene<VirtualShadowMapPass>(components.virtualShadowMap, scene);
        SetPassScene<CullPhase1Pass>(components.cullPhase1, scene);
        SetPassScene<DepthPass>(components.depth, scene);
        SetPassScene<DepthPyramidPass>(components.depthPyramid, scene);
        SetPassScene<OcclusionCullingPass>(components.occlusionCulling, scene);
        SetPassScene<DepthLatePass>(components.depthLate, scene);
        SetPassScene<GbufferOpaquePass>(components.gbufferOpaque, scene);
        SetPassScene<ClusterVisResolvePass>(components.clusterVisResolve, scene);
        SetPassScene<VoxelHiZPyramidPass>(components.voxelHiZPyramid, scene);
        SetPassScene<GbufferTransparentPass>(components.gbufferTransparent, scene);
        SetPassScene<GlobalIlluminationPass>(components.globalIllumination, scene);
        SetPassScene<ScreenProbePass>(components.screenProbes, scene);
        SetPassScene<ReflectionPass>(components.reflections, scene);
        SetPassScene<RayTracingPass>(components.rayTracing, scene);
        SetPassScene<RTDepthResolvePass>(components.rtDepthResolve, scene);
        SetPassScene<ParticleComputePass>(components.particleCompute, scene);
        SetPassScene<ParticlePass>(components.particle, scene);
        SetPassScene<GridPass>(components.grid, scene);
        SetPassScene<ProbeGizmosPass>(components.probeGizmos, scene);
        SetPassScene<AabbsPass>(components.aabbs, scene);
        SetPassScene<LinesPass>(components.lines, scene);
        SetPassScene<SelectionOutlinePass>(components.selectionOutline, scene);
    }
} // namespace pe
