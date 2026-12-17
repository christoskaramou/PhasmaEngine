#include "Render/SceneRenderGraph.h"
#include "API/Command.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/Shader.h"
#include "Project/ProjectSelection.h"
#include "Render/ScenePerception.h"
#include "Render/SceneRendererHost.h"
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
#include "RenderPasses/AtmospherePass.h"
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
            // Replace deferred specular before Hybrid and forward glass composite over it
            // and before forward coverage changes the deferred transparency mask.
            {SceneRenderGraphPassId::Atmosphere, 820, "Atmosphere", &SceneRenderGraphPassComponents::atmosphere},
            {SceneRenderGraphPassId::SSR, 750, "SSR", &SceneRenderGraphPassComponents::ssr},
            {SceneRenderGraphPassId::OpenPBRForward, 805, "OpenPBRForward",
             &SceneRenderGraphPassComponents::openpbrForward},
            // After Hybrid's transparent trace and the MaterialX forward pass, which both write glass over the viewport:
            // a line in front of any glass draws over it, one behind it fails its depth (as behind legacy glass).
            {SceneRenderGraphPassId::Lines, 806, "Lines", &SceneRenderGraphPassComponents::lines},
            {SceneRenderGraphPassId::RayTracing, 800, "RayTracing", &SceneRenderGraphPassComponents::rayTracing},
            {SceneRenderGraphPassId::RTDepthResolve, 810, "RTDepthResolve", &SceneRenderGraphPassComponents::rtDepthResolve},
            {SceneRenderGraphPassId::ParticleCompute, 900, "ParticleCompute",
             &SceneRenderGraphPassComponents::particleCompute},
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
            case SceneRenderGraphPassId::Atmosphere:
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
            if (component == components.atmosphere)
                return isPassEnabled(SceneRenderGraphPassId::Atmosphere);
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
        // SceneRendererCore::IsPassEnabled routes a failed TAA initialization to Upsample.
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
                // Keep the resolve target alive: downstream passes still need this frame at display size.
                if (desc.id == SceneRenderGraphPassId::Upsample)
                {
                    static_cast<UpsamplePass *>(component)->UseBlitFallback();
                    Log::Error(std::string("[Render] 'Upsample' using copy or blit: ") + error.what());
                    return true;
                }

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
        if (passId == SceneRenderGraphPassId::Particle && SceneUsesHDR())
            return 1600;

        if (!SceneUsesHDR())
        {
            if (passId == SceneRenderGraphPassId::Tonemap)
                return 1600;
            if (passId == SceneRenderGraphPassId::Sharpen)
                return 1550; // after TAA (1300) and Upsample (1500), before Tonemap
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
        if (components.particle && isPassEnabled(SceneRenderGraphPassId::Particle))
        {
            auto *particle = static_cast<ParticlePass *>(components.particle);
            const bool defaults = Settings::Get<SceneSettings>().render_pass_orders.empty();
            particle->SetOrderGraph(defaults && components.tonemap ? nullptr : &renderGraph);
        }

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
        CreateSceneRenderGraphPassComponent<AtmospherePass>(renderPassComponents);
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
        const uint32_t releaseAfter = std::max(kSceneRenderGraphPassReleaseFrames, RHII.GetFrameSlotCount() + 1);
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
        scenePasses.atmosphere = GetGlobalComponent<AtmospherePass>();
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

    namespace
    {
        using Pass = SceneRenderGraphPassId;

        std::string TierLabel(int tier)
        {
            constexpr const char *names[] = {"Low", "Medium", "High", "Ultra", "Custom"};
            if (tier != static_cast<int>(ResolveQualityTier(tier)))
                return "Invalid (" + std::to_string(tier) + ")";

            return names[tier];
        }

        const char *BloomGate(const PostProcessProfile &profile)
        {
            if (profile.bloom_strength == 0.f)
                return "Zero bloom strength";
            if (ActivePostProcessBlend().bloom <= 0.f)
                return "Zero bloom volume blend";

            return nullptr;
        }

        struct QualityReport
        {
            const SceneSettings &gs = Settings::Get<SceneSettings>();
            SceneRendererHost *host = GetActiveSceneRendererHost();
            Scene *scene = host && host->GetDisplayRT() ? GetActiveScene() : nullptr;
            const PostProcessProfile &pp = scene ? ActivePostProcessProfile()
                                                 : static_cast<const PostProcessProfile &>(gs);
            std::vector<RenderQualityStatus> rows;

            bool Scheduled(Pass id) const
            {
                return scene && host->IsPassEnabled(id);
            }

            std::string Missing(Pass id, const char *gate) const
            {
                if (!host)
                    return "No active renderer";
                if (!host->GetDisplayRT())
                    return "Renderer targets inactive";
                if (!scene)
                    return "No active scene";
                if (IsSceneRenderGraphPassUnavailable(id))
                {
                    for (const auto &desc : kSceneRenderGraphPasses)
                    {
                        if (desc.id == id)
                            return std::string(desc.name) + ": Web shader unavailable";
                    }
                }
                if (gate && *gate)
                    return gate;

                return "Pass not scheduled";
            }

            RenderQualityStatus &Add(const char *key, Pass id, bool requested, const char *gate, std::string detail)
            {
                const bool on = Scheduled(id);
                auto &row = rows.emplace_back();
                row.feature = key;
                row.requested = requested ? "On" : "Off";
                row.effective = on ? "On" : "Off";
                if (on)
                    row.detail = std::move(detail);
                else if (requested || !scene)
                    row.reason = Missing(id, gate);

                return row;
            }

            void Post(const char *key, Pass id, bool requested, bool active, const char *gate,
                      std::string detail, int baseTier = 0, int tier = 0, bool scalable = true)
            {
                auto &row = Add(key, id, requested, gate, std::move(detail));
                const bool on = Scheduled(id);
                if (scalable && requested)
                    row.requested = TierLabel(baseTier);
                if (scalable && on)
                    row.effective = TierLabel(static_cast<int>(ResolveQualityTier(tier)));

                if (!scene)
                    return;

                if (active && !on)
                    row.reason = Missing(id, gate);
                if (active != on && on)
                    row.reason = "Previous schedule still active";

                const bool overrideTier = scalable && active && baseTier != tier;
                if (requested != active || overrideTier)
                {
                    if (!active && !on)
                        row.reason.clear();

                    if (!row.reason.empty())
                        row.reason += "; ";

                    const bool pathOverride = id == Pass::TAA || id == Pass::MotionBlur || id == Pass::SSR;
                    if (pathOverride && IsPathTracing(gs.render_mode) && Scheduled(Pass::RayTracing))
                        row.reason += "Path tracing";
                    else
                        row.reason += &pp == &DisabledPostProcessProfile() ? "Scene Settings inactive" : "Post-process volume";
                }

                if (scalable && on && tier != static_cast<int>(ResolveQualityTier(tier)))
                {
                    if (!row.reason.empty())
                        row.reason += "; ";

                    row.reason += TierLabel(tier) + " tier defaults to High";
                }
            }

            template <class T>
            void CheckVariant(Pass id)
            {
                if (!Scheduled(id))
                    return;

                auto *pass = GetGlobalComponent<T>();
                if (!pass || pass->MatchesQuality(pp))
                    return;

                auto &row = rows.back();
                row.effective = "Previous variant";
                row.reason = "Requested shader variant not active";
                row.detail.clear();
                if constexpr (std::is_same_v<T, BloomStage<4>>)
                {
                    if (!pass->HasResolveInputs())
                        row.effective = "Off";
                }
            }

            void Exposure()
            {
                auto &row = rows.emplace_back();
                row.feature = "auto_exposure";
                row.requested = gs.auto_exposure ? TierLabel(gs.auto_exposure_quality) : "Off";
                row.effective = "Off";

                const auto note = [&](const std::string &reason)
                {
                    if (!row.reason.empty())
                        row.reason += "; ";

                    row.reason += reason;
                };

                const auto s = EffectiveAutoExposure(pp);
                const auto base = EffectiveAutoExposure(gs);
                const bool limits = base.lowPercent != s.lowPercent || base.highPercent != s.highPercent ||
                                    base.minEV != s.minEV || base.maxEV != s.maxEV;
                const bool rates = base.brighten != s.brighten || base.darken != s.darken;
                const bool tier = gs.auto_exposure_quality != pp.auto_exposure_quality || base.stride != s.stride;
                if (gs.auto_exposure != pp.auto_exposure || (pp.auto_exposure && (limits || rates || tier)))
                    note(&pp == &DisabledPostProcessProfile() ? "Scene Settings inactive" : "Post-process volume");

                if (!pp.auto_exposure)
                    return;

                auto *pass = Scheduled(Pass::Tonemap) ? GetGlobalComponent<TonemapPass>() : nullptr;
                if (!pass)
                    note(Missing(Pass::Tonemap, "Tonemap requires HDR or tonemapping"));
                else if (!pass->HasMeter())
                    note(pass->MeterFailure().empty() ? "Awaiting Tonemap execution" : pass->MeterFailure());
                else
                    ExposureDetail(row, s);
            }

            void ExposureDetail(RenderQualityStatus &row, const AutoExposureSettings &s)
            {
                const auto tier = ResolveQualityTier(pp.auto_exposure_quality);
                row.effective = TierLabel(static_cast<int>(tier));
                row.detail = "stride " + std::to_string(s.stride) + " px";
                if (static_cast<int>(tier) != pp.auto_exposure_quality)
                {
                    if (!row.reason.empty())
                        row.reason += "; ";

                    row.reason += TierLabel(pp.auto_exposure_quality) + " tier defaults to High";
                }

                const bool percentile = pp.auto_exposure_low_percent != s.lowPercent ||
                                        pp.auto_exposure_high_percent != s.highPercent;
                const bool bounds = pp.auto_exposure_min_ev != s.minEV || pp.auto_exposure_max_ev != s.maxEV;
                const bool speed = pp.auto_exposure_brighten != s.brighten || pp.auto_exposure_darken != s.darken;
                const bool stride = tier == QualityTier::Custom && pp.auto_exposure_stride != s.stride;
                if (percentile || bounds || speed || stride)
                    row.detail += "; settings adjusted to valid range";
            }

            void ResolveAA()
            {
                Exposure();
                Post("taa", Pass::TAA, gs.taa, pp.taa, nullptr, TAAQualityDetail(pp), gs.taa_quality, pp.taa_quality);
                CheckVariant<TAAPass>(Pass::TAA);
                const char *taaGate = Scheduled(Pass::TAA) ? "TAA handles reconstruction" : "TAA selected but unavailable";
                Post("upsample", Pass::Upsample, true, true, pp.taa ? taaGate : nullptr,
                     UpsampleQualityDetail(pp), gs.upsample_quality, pp.upsample_quality);

                if (Scheduled(Pass::Upsample))
                {
                    if (pp.taa && IsSceneRenderGraphPassUnavailable(Pass::TAA))
                        rows.back().reason = taaGate;

                    auto *pass = GetGlobalComponent<UpsamplePass>();
                    if (pass && pass->BypassesCopy())
                    {
                        auto &row = rows.back();
                        row.effective = "Bypass";
                        row.reason = "Native LDR; Sharpen reads the viewport directly";
                        row.detail = "No copy";
                    }
                    else if (pass && pass->UsesCopy())
                    {
                        auto &row = rows.back();
                        row.effective = "Copy";
                        row.reason = pp.taa ? "TAA unavailable; matching dimensions and format"
                                            : "Matching dimensions and format";
                        row.detail = "Unfiltered copy";
                    }
                    else if (pass && pass->UsesBlitFallback())
                    {
                        auto &row = rows.back();
                        row.effective = "Blit";
                        row.reason = "Upsample shader unavailable";
                        row.detail = "Linear blit";
                    }
                    else
                        CheckVariant<UpsamplePass>(Pass::Upsample);
                }

                auto fxaa = FXAAQualityDetail(pp, Scheduled(Pass::TAA));
                if (Scheduled(Pass::TAA))
                    fxaa += " stacked with TAA";

                Post("fxaa", Pass::FXAA, gs.fxaa, pp.fxaa, nullptr, fxaa, gs.fxaa_quality, pp.fxaa_quality);
                if (!pp.fxaa && pp.taa && Scheduled(Pass::FXAA) && IsSceneRenderGraphPassUnavailable(Pass::TAA))
                    rows.back().reason = "TAA unavailable; spatial anti-aliasing";

                CheckVariant<FXAAPass>(Pass::FXAA);
                Post("cas_sharpening", Pass::Sharpen, gs.cas_sharpening, pp.cas_sharpening, nullptr,
                     "CAS after reconstruction", 0, 0, false);
            }

            void Effects(const char *rasterGate)
            {
                const int levels = EffectiveBloomLevels(pp);
                Pass bloom = Pass::BloomV;
                for (Pass stage : {Pass::BloomBF, Pass::BloomDown2, Pass::BloomDown3, Pass::BloomDown4, Pass::BloomH})
                {
                    if ((stage == Pass::BloomDown3 && levels < 3) || (stage == Pass::BloomDown4 && levels < 4))
                        continue;

                    if (!Scheduled(stage))
                    {
                        bloom = stage;
                        break;
                    }
                }

                Post("bloom", bloom, gs.bloom, pp.bloom, BloomGate(pp),
                     std::to_string(levels) + " levels", gs.bloom_quality, pp.bloom_quality);
                CheckVariant<BloomStage<4>>(bloom);
                Post("dof", Pass::DOF, gs.dof, pp.dof, nullptr, DOFQualityDetail(pp), gs.dof_quality, pp.dof_quality);
                if (pp.dof && IsPathTracing(gs.render_mode) && Scheduled(Pass::RayTracing))
                {
                    rows.back().effective = "Path tracing";
                    rows.back().detail = "Thin lens for perspective cameras";
                    rows.back().reason.clear();
                }

                Post("motion_blur", Pass::MotionBlur, gs.motion_blur, pp.motion_blur, nullptr,
                     MotionBlurQualityDetail(pp), gs.motion_blur_quality, pp.motion_blur_quality);

                if (rasterGate && Scheduled(Pass::MotionBlur))
                    rows.back().detail += "; traced primary-hit velocity and depth";

#if defined(PE_ANDROID)
                const char *aoGate = rasterGate ? rasterGate : "GTAO uses SSAO on Android";
                Post("ssao", Pass::SSAO, gs.ssao || gs.gtao, pp.ssao || pp.gtao, rasterGate, SSAOQualityDetail(pp),
                     gs.ssao_quality, pp.ssao_quality);
#else
                const char *aoGate = rasterGate;
                const char *ssaoGate = aoGate;
                if (!aoGate && pp.gtao)
                    ssaoGate = Scheduled(Pass::GTAO) ? "GTAO takes priority" : "GTAO selected but unavailable";

                Post("ssao", Pass::SSAO, gs.ssao, pp.ssao, ssaoGate, SSAOQualityDetail(pp),
                     gs.ssao_quality, pp.ssao_quality);
#endif
                Post("gtao", Pass::GTAO, gs.gtao, pp.gtao, aoGate, GTAOQualityDetail(pp),
                     gs.gtao_quality, pp.gtao_quality);
            }

            void SSRQuality(const char *gate)
            {
                const int steps = EffectiveSSRMaxSteps(pp);
                const float thickness = EffectiveSSRThickness(pp);
                Post("ssr_quality", Pass::SSR, gs.ssr, pp.ssr, gate,
                     "5-" + std::to_string(steps) + " march steps, thickness " + std::to_string(thickness),
                     gs.ssr_quality, pp.ssr_quality);

                auto &row = rows.back();
                row.requested = TierLabel(gs.ssr_quality);
                if (!pp.ssr || !Scheduled(Pass::SSR))
                {
                    if (row.reason.empty())
                        row.reason = "SSR disabled";

                    return;
                }

                if (ResolveQualityTier(pp.ssr_quality) == QualityTier::Ultra && Scheduled(Pass::TAA))
                    row.detail += ", stochastic GGX with TAA";

                const bool custom = pp.ssr_quality == static_cast<int>(QualityTier::Custom);
                const bool stepsOverride = custom && gs.ssr_max_steps != pp.ssr_max_steps;
                const bool thicknessOverride = gs.ssr_thickness != pp.ssr_thickness &&
                                               !(std::isnan(gs.ssr_thickness) && std::isnan(pp.ssr_thickness));
                if (gs.ssr == pp.ssr && gs.ssr_quality == pp.ssr_quality && (stepsOverride || thicknessOverride))
                {
                    if (!row.reason.empty())
                        row.reason += "; ";

                    row.reason += "Post-process volume";
                }

                if (custom && steps != pp.ssr_max_steps)
                {
                    if (!row.reason.empty())
                        row.reason += "; ";

                    row.reason += "Custom steps adjusted from " + std::to_string(pp.ssr_max_steps);
                }

                if (thickness != pp.ssr_thickness)
                {
                    if (!row.reason.empty())
                        row.reason += "; ";

                    row.reason += "Thickness adjusted from " + std::to_string(pp.ssr_thickness);
                }
            }

            void ScreenProbeQuality(const char *gate)
            {
                auto &row = Add("screen_probes_quality", Pass::ScreenProbes, true, gate, {});
                row.requested = TierLabel(gs.screen_probes_quality);
                if (!Scheduled(Pass::ScreenProbes))
                    return;

                const auto *screen = GetGlobalComponent<ScreenProbePass>();
                if (!screen || !screen->GetFilteredSH())
                {
                    row.effective = "Off";
                    row.reason = "Screen probe grid unavailable";
                    return;
                }

                const auto &grid = screen->GetData();
                const int spacing = static_cast<int>(grid.prevCamPos.w);
                const auto tier = ResolveQualityTier(gs.screen_probes_quality);
                row.effective = TierLabel(static_cast<int>(tier));
                row.detail = std::to_string(spacing) + " px, " + std::to_string(grid.tilesX) + " x " +
                             std::to_string(grid.tilesY) + " tiles, " + std::to_string(grid.adaptiveRows) + " adaptive rows";
                if (const auto *volume = GetGlobalComponent<GlobalIlluminationPass>())
                    row.detail += ", " + std::to_string(volume->GetProbeData().rayCount) + " rays/world probe";

                if (spacing != EffectiveScreenProbeSpacing(gs))
                {
                    row.effective = TierLabel(static_cast<int>(QualityTier::Custom));
                    row.reason = "Active grid differs from requested spacing (device limits or pending update)";
                }
                else if (row.requested != row.effective)
                    row.reason = row.requested + " tier defaults to High";
                else if (tier == QualityTier::Custom && spacing != gs.screen_probe_spacing)
                    row.reason = "Custom spacing adjusted from " + std::to_string(gs.screen_probe_spacing) + " px";
            }

            void ReflectionQuality(const char *gate)
            {
                if (!gs.rt_reflections)
                    gate = "RT reflections off";

                auto &row = Add("rt_reflections_quality", Pass::Reflections, true, gate, {});
                row.requested = TierLabel(gs.rt_reflections_quality);
                if (!Scheduled(Pass::Reflections))
                    return;

                const auto tier = ResolveQualityTier(gs.rt_reflections_quality);
                const auto budget = EffectiveReflectionBudget(gs);
                row.effective = TierLabel(static_cast<int>(tier));
                row.detail = std::to_string(budget.maxDistance) + " world units, " +
                             std::to_string(budget.samples) + " spatial taps including centre";
                if (row.requested != row.effective)
                    row.reason = row.requested + " tier defaults to High";
                else if (tier == QualityTier::Custom)
                {
                    if (budget.maxDistance != gs.rt_reflections_max_distance || budget.samples != gs.rt_reflections_samples)
                    {
                        row.reason = "Custom budget adjusted from " + std::to_string(gs.rt_reflections_max_distance) +
                                     " world units, " + std::to_string(gs.rt_reflections_samples) + " spatial taps";
                    }
                }
            }

            void OpenPBRQuality()
            {
                if (!gs.openpbr)
                    return;

                auto &row = rows.emplace_back();
                row.feature = "openpbr_env_quality";
                row.requested = TierLabel(gs.openpbr_env_quality);
                row.effective = "Off";
                if (!scene || !SceneUsesOpenPBR())
                {
                    row.reason = scene ? "Legacy materials: desktop barycentrics, quad derivatives and seven attachments required"
                                       : Missing(Pass::MaterialShade, nullptr);
                    return;
                }

                const bool shading = Scheduled(Pass::MaterialShade) || Scheduled(Pass::OpenPBRForward);
                if (!shading && !Scheduled(Pass::RayTracing))
                {
                    row.reason = "No active OpenPBR shading pass";
                    return;
                }

                const auto tier = ResolveQualityTier(gs.openpbr_env_quality);
                const int samples = EffectiveOpenPBREnvSamples(gs);
                row.effective = TierLabel(static_cast<int>(tier));
                row.detail = std::to_string(samples) + " environment samples per lobe";
                if (row.requested != row.effective)
                    row.reason = "Invalid tier defaults to High";
                else if (tier == QualityTier::Custom && samples != gs.openpbr_env_samples)
                    row.reason = "Custom samples limited to 1-512";
            }

            void SkyQuality(const char *key, bool enabled, int tier, int custom, const char *singleStep)
            {
                // One scheduled pass serves three independently enabled effects.
                if (!enabled)
                {
                    rows.push_back({key, "Off", "Off", {}, {}});
                    return;
                }

                const int steps = AtmospherePass::StepCount(tier, custom);
                const char *gate = SceneSettingsActive() ? nullptr : "Scene Settings inactive";
                const std::string detail = steps == 1 ? singleStep : std::to_string(steps) + " steps";
                Post(key, Pass::Atmosphere, true, true, gate, detail, tier, tier);
                if (!Scheduled(Pass::Atmosphere))
                    return;

                auto &row = rows.back();
                if (tier == static_cast<int>(QualityTier::Custom) && custom != steps)
                    row.reason = "Custom steps limited to 1-32";

                if (row.feature == "atmosphere" && steps >= 10 && !Scheduled(Pass::Shadow))
                {
                    if (!row.reason.empty())
                        row.reason += "; ";
                    row.reason += "No cascade map; unshadowed air";
                }
            }

            void Lighting(bool raster, bool rt, const char *rasterGate)
            {
                const char *rtGate = nullptr;
                if (scene && !RHII.GetCaps().rayTracing)
                    rtGate = "Ray tracing unsupported by active device/API";
                else if (scene && !scene->GetTLAS())
                    rtGate = "No ray tracing geometry (TLAS)";

                auto &mode = Add("render_mode", Pass::RayTracing, true, rtGate, "Scheduled passes");
                const RenderMode requested = gs.requested_render_mode;
                if (requested == RenderMode::Raster)
                    mode.requested = "Raster";
                else if (requested == RenderMode::Hybrid)
                    mode.requested = "Hybrid";
                else if (requested == RenderMode::RayTracing)
                    mode.requested = "RayTracing";
                else if (requested == RenderMode::PathTracing)
                    mode.requested = "PathTracing";
                else if (requested == RenderMode::LivePathTracing)
                    mode.requested = "LivePathTracing";
                else
                    mode.requested = "Invalid (" + std::to_string(static_cast<int>(requested)) + ")";

                const bool pathTracing = rt && IsPathTracing(gs.render_mode);
                const char *pathMode = gs.render_mode == RenderMode::LivePathTracing ? "LivePathTracing" : "PathTracing";
                const char *fullMode = pathTracing ? pathMode : "RayTracing";
                mode.effective = rt ? (raster ? "Hybrid" : fullMode) : (raster ? "Raster" : "Off");
                if (requested > RenderMode::LivePathTracing)
                    mode.reason = "Invalid render mode";
                else if (!rt && !raster)
                    mode.reason = Missing(Pass::LightOpaque, nullptr);
                else if (mode.requested == mode.effective)
                    mode.reason.clear();
                else if (rt)
                    mode.reason = "Scheduled mode differs from settings";

                auto &gi = Add("global_illumination", Pass::GlobalIllumination, gs.global_illumination, rtGate,
                               Scheduled(Pass::ScreenProbes) ? "GI with screen probes" : "GI without screen probes");

                if (pathTracing)
                {
                    gi.reason = "Path tracing replaces probes";
                    gi.detail = "Indirect lighting traced per pixel";
                }
                else if (!gs.global_illumination && Scheduled(Pass::GlobalIllumination))
                {
                    gi.effective = "Off";
                    gi.detail = "Probes serve specular only";
                }

                if (raster && gs.global_illumination && !Scheduled(Pass::GlobalIllumination))
                {
                    auto *opaque = GetGlobalComponent<LightOpaquePass>();
                    if (opaque && opaque->GetBakedProbes())
                    {
                        gi.effective = "Baked";
                        gi.detail = "Static irradiance and distance probes";
                    }
                    else if (Scheduled(Pass::SSR) && SSRPass::NeedsScreenBounce())
                    {
                        gi.effective = "Screen bounce";
                        gi.detail = "Visible diffuse receivers only";
                    }
                    else
                        gi.reason += "; no usable scene bake";
                }

                const char *reflectionGate = gs.NeedsProbeTracing() ? rtGate : "GI and standalone tracing off";
                ScreenProbeQuality(rasterGate ? rasterGate : reflectionGate);
                auto &specular = Add("rt_reflections", Pass::Reflections, gs.rt_reflections,
                                     rasterGate ? rasterGate : reflectionGate, "Traced reflections");
                if (raster && gs.rt_reflections && reflectionGate)
                    specular.detail = pp.ssr && Scheduled(Pass::SSR) ? "Screen-space fallback" : "Environment fallback";

                ReflectionQuality(rasterGate ? rasterGate : reflectionGate);

                const char *ssrGate = rasterGate;
                if (raster && !reflectionGate && gs.rt_reflections)
                {
                    ssrGate = Scheduled(Pass::Reflections) ? "Traced reflections replace SSR"
                                                           : "Traced reflections selected but unavailable";
                }

                Post("ssr", Pass::SSR, gs.ssr, pp.ssr, ssrGate, "Screen space", 0, 0, false);
                if (!pp.ssr)
                    rows.back().effective = "Off";

                SSRQuality(ssrGate);
                if (!pp.ssr)
                    rows.back().effective = "Off";

                SkyQuality("atmosphere", gs.atmosphere, gs.atmosphere_quality, gs.atmosphere_steps, "Analytic haze");
                SkyQuality("clouds", gs.clouds, gs.clouds_quality, gs.clouds_steps, "Single cloud layer");
                SkyQuality("shafts", gs.shafts, gs.shafts_quality, gs.shafts_steps, "1 occlusion sample");

                const char *vsmGate = scene ? VirtualShadowMapsOffReason() : nullptr;
                if (!SceneSettingsActive())
                    vsmGate = "Scene Settings inactive";

                auto &vsm = Add("virtual_shadow_maps", Pass::VirtualShadowMap, gs.virtual_shadow_maps,
                                rasterGate ? rasterGate : vsmGate, "Virtual shadow pages");
                if (gs.virtual_shadow_maps && Scheduled(Pass::Shadow) && !Scheduled(Pass::VirtualShadowMap))
                    vsm.effective = "Shadow maps";

                const auto pages = EffectiveVsmPageBudget(gs);
                Post("vsm_quality", Pass::VirtualShadowMap, gs.virtual_shadow_maps, gs.virtual_shadow_maps,
                     rasterGate ? rasterGate : vsmGate, std::to_string(pages) + " new static pages/frame",
                     gs.vsm_quality, gs.vsm_quality);
            }
        };
    } // namespace

    std::vector<RenderQualityStatus> GetRenderQualityReport()
    {
        QualityReport report;
        const bool raster = report.Scheduled(Pass::LightOpaque);
        const bool rt = report.Scheduled(Pass::RayTracing);
        const char *rasterGate = rt && !raster ? "Full ray tracing (no raster lighting)" : nullptr;

        report.ResolveAA();
        report.Effects(rasterGate);
        report.OpenPBRQuality();
        report.Lighting(raster, rt, rasterGate);
        return std::move(report.rows);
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

        hasRayTracingGeometry = hasRayTracingGeometry && RHII.GetCaps().rayTracing;
        const bool renderRaster = !IsFullRayTracing(gs.render_mode) || !hasRayTracingGeometry;
        const bool renderRayTracing = (gs.render_mode != RenderMode::Raster) && hasRayTracingGeometry;
        const bool traceSkins = renderRayTracing || (gs.NeedsProbeTracing() && hasRayTracingGeometry);
        const bool bounce = !hasRayTracingGeometry && SSRPass::NeedsScreenBounce();
        const bool renderSSR = (pp.ssr || bounce) && renderRaster;
        // As in Unreal, Lumen reflections (ReflectionPass, on with GI unless rt_reflections is off) replace
        // screen-space reflections. Off, lighting keeps its cubemap specular (LightPass ActiveReflections).
        const bool lumenReflections = gs.NeedsProbeTracing() && gs.rt_reflections && hasRayTracingGeometry;
#if defined(PE_ANDROID)
        const bool gtaoEnabled = false;
        const bool ssaoEnabled = pp.ssao || pp.gtao;
#else
        const bool gtaoEnabled = pp.gtao;
        const bool ssaoEnabled = pp.ssao && !gtaoEnabled;
#endif
        const bool renderGTAO = gtaoEnabled && renderRaster;
        const bool renderSSAO = ssaoEnabled && renderRaster;
        const bool probeGizmoToggled = gs.draw_gi_probes || gs.draw_screen_probes;
        const bool showProbes = gs.global_illumination && gs.NeedsProbeTracing();
        const bool probeGizmos = showProbes && hasRayTracingGeometry && probeGizmoToggled;
        const bool editorOverlays = gs.draw_aabbs || gs.draw_grid || probeGizmos;
        // Full RT supplies motion and depth, but TAA still reads the G-buffer's emissive and transparency masks.
        const bool needGBuffer = renderRaster || pp.taa;
        const bool pathTracing = renderRayTracing && IsPathTracing(gs.render_mode);
        const bool postDof = pp.dof && !pathTracing;
        const bool needDepth = needGBuffer || postDof || editorOverlays;

        const bool sky = settingsActive && (gs.atmosphere || gs.clouds || gs.shafts);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Atmosphere, sky);

        const bool bloom = pp.bloom && !BloomGate(pp);
        const int levels = EffectiveBloomLevels(pp);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomBF, bloom);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomDown2, bloom);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomDown3, bloom && levels >= 3);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomDown4, bloom && levels >= 4);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomH, bloom);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::BloomV, bloom);

        const bool wantsVsm = settingsActive && renderRaster && gs.shadows && gs.virtual_shadow_maps;
        bool useVsm = false;
        if (wantsVsm)
        {
            const auto *vsm = GetGlobalComponent<VirtualShadowMapPass>();
            useVsm = PrepareVirtualShadowMaps(kVsmAtlasSize, vsm && vsm->GetPhysicalAtlas());
        }

        if (UsesDx12RenderOrchestration())
        {
            const bool dx12RayTracing = renderRayTracing;
            const bool dx12RenderRaster = renderRaster || !dx12RayTracing;
            const bool dx12RtOnly = dx12RayTracing && !dx12RenderRaster;
            const bool dx12RenderTAA = pp.taa && (dx12RenderRaster || dx12RtOnly);
            const bool dx12NeedDepth = needGBuffer || editorOverlays;

            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Culling, true);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::OpenPBRSkinning, skinning && (dx12NeedDepth || traceSkins));
            SetPassEnabled(passEnabled,
                           SceneRenderGraphPassId::Shadow,
                           settingsActive && gs.shadows && dx12RenderRaster && !useVsm);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::VirtualShadowMap, useVsm && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::CullPhase1, gs.occlusion_culling && dx12NeedDepth);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Depth, dx12NeedDepth);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::DepthPyramid, gs.occlusion_culling && dx12NeedDepth);
            // Phase 2 + late depth gate on needDepth (not renderRaster): whenever the depth prepass
            // draws set A only, set B must be added back so depth-only consumers (DOF/motion/etc) see
            // a complete depth buffer.
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::OcclusionCulling, gs.occlusion_culling && dx12NeedDepth);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::DepthLate, gs.occlusion_culling && dx12NeedDepth);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::GBufferOpaque, needGBuffer);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::ClusterVisResolve,
                           SceneUsesClusterVisBuffer() && needGBuffer);
            SetPassEnabled(passEnabled,
                           SceneRenderGraphPassId::VoxelHiZ,
                           gs.occlusion_culling && dx12NeedDepth && hasArenaVoxels);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::SSAO, ssaoEnabled && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::GTAO, gtaoEnabled && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::ForwardPlusLightCulling,
                           gs.forward_plus && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::LightOpaque, dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::GlobalIllumination, gs.NeedsProbeTracing() && hasRayTracingGeometry);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::ScreenProbes, gs.NeedsProbeTracing() && hasRayTracingGeometry && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Reflections, lumenReflections && dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::GBufferTransparent, dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::LightTransparent, dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Lines, dx12RenderRaster);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::RayTracing, dx12RayTracing);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::RTDepthResolve, dx12RtOnly);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::ParticleCompute, true);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Particle, true);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::SSR, renderSSR && dx12RenderRaster && !lumenReflections);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::FXAA, pp.fxaa);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Aabbs, gs.draw_aabbs);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::TAA, dx12RenderTAA);
            // One sharpening stage after whichever resolve ran (TAA or Upsample; exactly one always does).
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Sharpen, pp.cas_sharpening);
            SetPassEnabled(passEnabled,
                           SceneRenderGraphPassId::Upsample,
                           (!pp.taa && dx12RenderRaster) || (dx12RtOnly && !dx12RenderTAA));
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::Tonemap, SceneUsesHDR() || pp.tonemapping);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::ColorGrading, pp.color_grading);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::DOF, postDof);
            SetPassEnabled(passEnabled, SceneRenderGraphPassId::MotionBlur, pp.motion_blur);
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
        // Phase 2 + late depth gate on needDepth (not renderRaster): whenever the depth prepass draws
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
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::GlobalIllumination, gs.NeedsProbeTracing() && hasRayTracingGeometry);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::ScreenProbes, gs.NeedsProbeTracing() && hasRayTracingGeometry && renderRaster);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Reflections, lumenReflections && renderRaster);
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
        // One sharpening stage after whichever resolve ran (TAA or Upsample).
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Sharpen, pp.cas_sharpening);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Upsample, !pp.taa);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Tonemap, SceneUsesHDR() || pp.tonemapping);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::ColorGrading, pp.color_grading);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::DOF, postDof);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::MotionBlur, pp.motion_blur);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::Grid, gs.draw_grid);
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::ProbeGizmos, probeGizmos);
        // Outline composites into "viewport" (x-ray mask, no depth) before TAA/Upsample, so it works
        // over either the raster or the ray-traced image -- gate on "did any color producer write
        // viewport", not raster-only, else full RT (renderRaster == false) silently drops the outline.
        SetPassEnabled(passEnabled, SceneRenderGraphPassId::SelectionOutline,
                       gs.selection_outline && (renderRaster || renderRayTracing));

        SetPassEnabled(passEnabled, SceneRenderGraphPassId::OpenPBRSkinning, skinning && (needDepth || traceSkins));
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
        if (components.screenProbes && isPassEnabled(SceneRenderGraphPassId::ScreenProbes))
            static_cast<ScreenProbePass *>(components.screenProbes)->SyncGrid();

        // Publish one immutable fallback for quality reporting and all parallel lighting updates.
        if (components.lightOpaque)
            static_cast<LightOpaquePass *>(components.lightOpaque)->SyncBakedProbes();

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

        // Publish shadow cascades, then reflection descriptor readiness, before lighting reads them.
        for (auto *pass : {components.shadow, components.reflections})
        {
            if (!pass || !ShouldUpdateSceneRenderGraphPass(components, isPassEnabled, pass))
                continue;

            for (auto &rc : renderPassComponents)
            {
                if (rc == pass)
                {
                    rc->Update();
                    break;
                }
            }
        }

        std::vector<std::shared_future<void>> futures;
        futures.reserve(renderPassComponents.size());
        for (auto &rc : renderPassComponents)
        {
            if (rc == components.shadow || rc == components.reflections)
                continue;

            if (!ShouldUpdateSceneRenderGraphPass(components, isPassEnabled, rc))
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
