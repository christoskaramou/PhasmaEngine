#include "Render/SceneRendererCore.h"
#include "Render/ScenePerception.h"
#include "Base/Timer.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "Render/RenderPassShaderReload.h"
#include "Render/SceneScreenshot.h"
#include "Render/SceneSky.h"
#include "Render/SceneRendererHost.h"
#include "Render/ScriptRenderPasses.h"
#include "Scene/MaterialReflection.h"
#include "Scene/OpenPBRMaterial.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "RenderPasses/RayTracingPass.h"
#include "RenderPasses/MaterialThinPass.h"
#include "RenderPasses/LightPass.h"
#include "RenderPasses/DepthPass.h"
#include "RenderPasses/DepthLatePass.h"
#include "RenderPasses/ShadowPass.h"
#include "RenderPasses/VirtualShadowMapPass.h"

namespace pe
{
    Image *SceneRendererCore::CreateRenderTarget(const std::string &name,
                                                 ::PeFormat format,
                                                 PeImageUsageFlags usage,
                                                 bool useRenderTargetScale,
                                                 bool useMips,
                                                 vec4 clearColor)
    {
        return CreateSceneRenderTarget(m_renderTargets, name, format, usage, useRenderTargetScale, useMips, clearColor);
    }

    Image *SceneRendererCore::CreateDepthStencilTarget(const std::string &name,
                                                       ::PeFormat format,
                                                       PeImageUsageFlags usage,
                                                       bool useRenderTargetScale,
                                                       float clearDepth,
                                                       uint32_t clearStencil)
    {
        return CreateSceneDepthStencilTarget(m_depthStencilTargets,
                                             name,
                                             format,
                                             usage,
                                             useRenderTargetScale,
                                             clearDepth,
                                             clearStencil);
    }

    Image *SceneRendererCore::GetRenderTarget(const std::string &name) const
    {
        if (m_frameDisplayOverride && name == "display")
            return m_frameDisplayOverride;
        return GetSceneRenderTarget(m_renderTargets, name);
    }

    Image *SceneRendererCore::GetRenderTarget(size_t hash) const
    {
        if (m_frameDisplayOverride && hash == static_cast<size_t>(StringHash("display")))
            return m_frameDisplayOverride;
        return GetSceneRenderTarget(m_renderTargets, hash);
    }

    bool SceneRendererCore::DestroyRenderTarget(const std::string &name)
    {
        return DestroySceneRenderTarget(m_renderTargets, name);
    }

    Image *SceneRendererCore::GetDepthStencilTarget(const std::string &name) const
    {
        return GetSceneRenderTarget(m_depthStencilTargets, name);
    }

    Image *SceneRendererCore::GetDepthStencilTarget(size_t hash) const
    {
        return GetSceneRenderTarget(m_depthStencilTargets, hash);
    }

    Image *SceneRendererCore::CreateFSSampledImage(const std::string &name, Image *source)
    {
        return CreateSceneFSSampledImage(name, source);
    }

    void SceneRendererCore::CreateRenderTargets(bool hasRayTracingGeometry)
    {
        m_colorFormatChanged = m_colorFormatChanged ||
                               (m_viewportRT && (m_hdr != SceneRequestsHDR() ||
                                                 m_openpbr != SceneUsesOpenPBR() ||
                                                 m_visibilityBuffer != SceneUsesVisibilityBuffer()));

        if (m_openpbr != SceneUsesOpenPBR())
            SyncOpenPBREnvironment();

        m_hdr = SceneRequestsHDR();
        m_openpbr = SceneUsesOpenPBR();
        m_visibilityBuffer = SceneUsesVisibilityBuffer();

        const auto oldFormat = m_displayRT ? m_displayRT->GetFormat() : PE_FORMAT_UNDEFINED;
        const SceneRenderTargets targets =
            CreateDefaultSceneRenderTargets(m_renderTargets, m_depthStencilTargets, hasRayTracingGeometry);
        m_depthStencil = targets.depthStencil;
        m_viewportRT = targets.viewport;
        m_displayRT = targets.display;
        if (oldFormat != PE_FORMAT_UNDEFINED && oldFormat != m_displayRT->GetFormat())
            m_colorFormatChanged = true;
        m_screenshotRT = nullptr;
        m_renderTargetScale = Settings::Get<SceneSettings>().render_scale;
        SetDynamicResolutionTarget(m_targetFps);
    }

    void SceneRendererCore::DestroyRenderTargets()
    {
        DestroySceneRenderTargets(m_renderTargets, m_depthStencilTargets);
        m_depthStencil = nullptr;
        m_viewportRT = nullptr;
        m_displayRT = nullptr;
        m_screenshotRT = nullptr;
        m_renderTargetScale = 0.0f;
        SetDynamicResolutionTarget(0);
    }

    void SceneRendererCore::SetDynamicResolutionTarget(unsigned fps)
    {
        m_targetFps = fps;
        m_sampleSeconds = 0;
        m_cappedSeconds = 0;
        m_sampleCount = 0;
        m_lastSampleFrame = m_renderedFrames;
    }

    bool SceneRendererCore::NeedsRenderScaleResize()
    {
        if (!m_displayRT)
            return false;

        auto &scale = Settings::Get<SceneSettings>().render_scale;
        if (m_renderTargetScale != scale || m_hdr != SceneRequestsHDR())
            return true;

        if (!m_targetFps || m_lastSampleFrame == m_renderedFrames)
            return false;

        m_lastSampleFrame = m_renderedFrames;
        const auto &timer = FrameTimer::Instance();
        const double seconds = timer.GetDelta();
        const bool background = timer.GetBackgroundCap() && !SDL_GetKeyboardFocus();
        if (background || !std::isfinite(seconds) || seconds <= 0)
        {
            SetDynamicResolutionTarget(m_targetFps);
            return false;
        }

        // Target recreation drains the GPU. Ignore warmup and require sustained pressure or headroom.
        if (++m_sampleCount <= 8)
            return false;

        // Cap a stall's influence on load, not the elapsed time of the sampling window.
        m_sampleSeconds += seconds;
        m_cappedSeconds += std::min(seconds, 2.0 / m_targetFps);
        if (m_sampleSeconds < 1.0 || m_sampleCount < 24)
            return false;

        const double load = m_cappedSeconds * m_targetFps / (m_sampleCount - 8);
        SetDynamicResolutionTarget(m_targetFps);
        if (load > 1.1 && scale > 0.5f)
            scale = std::max(0.5f, scale - 0.0625f);
        else if (load < 0.8)
            scale = std::min(kMaxRenderScale, scale + 0.0625f);

        return m_renderTargetScale != scale;
    }

    bool SceneRendererCore::SyncOptionalRenderTargets(bool hasRayTracingGeometry)
    {
        if (!SyncOptionalSceneRenderTargets(m_renderTargets, hasRayTracingGeometry))
            return false;

        // The visibility target switches shader variants: Resize must rebuild pipelines, not only descriptors.
        if (m_openpbr != SceneUsesOpenPBR())
        {
            SyncOpenPBREnvironment();
            m_openpbr = SceneUsesOpenPBR();
            m_colorFormatChanged = true;
        }

        if (m_visibilityBuffer != SceneUsesVisibilityBuffer())
        {
            m_visibilityBuffer = SceneUsesVisibilityBuffer();
            m_colorFormatChanged = true;
        }

        return true;
    }

    void SceneRendererCore::BlitToSwapchain(CommandBuffer *cmd, Image *src, uint32_t imageIndex)
    {
        BlitSceneImageToSwapchain(cmd, src, imageIndex);
    }

    void SceneRendererCore::LoadSky(CommandBuffer *cmd)
    {
        LoadDefaultSceneSky(cmd, m_skyBox, m_ibl_brdf_lut);
    }

    void SceneRendererCore::ReloadSkyFromSettings()
    {
        RHII.WaitDeviceIdle();

        Queue *queue = RHII.GetMainQueue();
        CommandBuffer *cmd = queue->AcquireCommandBuffer();
        cmd->Begin();
        LoadConfiguredSceneSkybox(cmd, m_skyBox);
        cmd->End();
        queue->Submit(1, &cmd, nullptr, nullptr);
        cmd->Wait();
        cmd->Return();
    }

    // Turning OpenPBR on reloads the sky: its environment pyramid is built from the HDR file's own equirect, which the
    // legacy load drops once the cube exists.
    void SceneRendererCore::SyncOpenPBREnvironment()
    {
        if (!m_skyBox.IsLoaded())
            return;

        if (SceneUsesOpenPBR())
        {
            ReloadSkyFromSettings();
            return;
        }

        RHII.WaitDeviceIdle();
        m_skyBox.DestroyOpenPBREnvironment();
    }

    void SceneRendererCore::DestroySky()
    {
        DestroyDefaultSceneSky(m_skyBox, m_ibl_brdf_lut);
    }

    void SceneRendererCore::CreateRenderPassComponents(bool includeRayTracingPass, CommandBuffer *cmd)
    {
        (void)cmd;
        ApplyWebProfileSettings(); // the passes size themselves from num_cascades
        CreateSceneRenderGraphPassComponents(m_renderPassComponents, includeRayTracingPass);
    }

    void SceneRendererCore::DestroyRenderPassComponents()
    {
        // The worker creates pipelines on the device: let it stop after its current pass first.
        if (m_rtHitBuild.done.valid())
        {
            m_rtHitBuild.cancel->store(true);
            FinishRTHitBuild();
        }

        // No owners: the build is dropped and its PassInfos retired.
        if (m_moduleBuild.done.valid())
        {
            m_moduleBuild.cancel->store(true);
            FinishModuleBuild({});
        }

        DestroyInitializedSceneRenderGraphPassComponents(m_scenePasses, m_renderGraphPassInitialized);
        DestroyScenePerception();
        ReleaseOpenPBRMaterialSources();
    }

    void SceneRendererCore::ResizeRenderPassComponents(uint32_t width, uint32_t height, bool hasRayTracingGeometry)
    {
        pe::UpdateSceneRenderGraphPassStates(m_renderGraphPassEnabled, hasRayTracingGeometry);
        ResizeInitializedSceneRenderGraphPassComponents(m_scenePasses, m_renderGraphPassInitialized, width, height, m_colorFormatChanged);
        m_colorFormatChanged = false;
        InitEnabledRenderPassComponents(nullptr);
    }

    void SceneRendererCore::CacheGlobalComponents()
    {
        m_scenePasses = GetGlobalSceneRenderGraphPassComponents();
    }

    void SceneRendererCore::UpdateRenderGraphPassStates(bool hasRayTracingGeometry, CommandBuffer *cmd)
    {
        pe::UpdateSceneRenderGraphPassStates(m_renderGraphPassEnabled, hasRayTracingGeometry);

        // Setting toggles pass no command buffer; lazily initable passes must tolerate nullptr here. A pass
        // disabled for long enough is destroyed and initializes again when re-enabled.
        InitEnabledRenderPassComponents(cmd);
        ReleaseDisabledSceneRenderGraphPassComponents(m_scenePasses,
                                                      m_renderGraphPassInitialized,
                                                      m_renderGraphPassLastEnabledFrame);

        constexpr auto shadow = SceneRenderGraphPassId::Shadow;
        if (m_renderGraphPassInitialized[static_cast<size_t>(shadow)])
            static_cast<ShadowPass *>(m_scenePasses.shadow)->SyncLocalTargets(IsPassEnabled(shadow));

        // Pipelines follow the modules the scene's material bytes hold (rebuilt by the byte packing, not per frame).
        static const std::vector<uint32_t> noModules;
        const Scene *scene = GetActiveScene();
        const std::vector<uint32_t> &modules = SceneUsesOpenPBR() && scene ? scene->GetOpenPBRModules() : noModules;

        if (m_renderGraphPassInitialized[static_cast<size_t>(SceneRenderGraphPassId::MaterialThin)])
            static_cast<MaterialThinPass *>(m_scenePasses.materialThin)->SyncModules(modules);

        if (m_renderGraphPassInitialized[static_cast<size_t>(SceneRenderGraphPassId::MaterialShade)])
            static_cast<MaterialShadePass *>(m_scenePasses.materialShade)->SyncModules(modules);

        if (Scene *active = GetActiveScene())
        {
            const RenderMode mode = Settings::Get<SceneSettings>().render_mode;
            const bool hybrid = mode == RenderMode::Hybrid && RHII.GetCaps().rayTracing;
            active->SetOpenPBRForwardRaster(SceneUsesOpenPBR(), SceneUsesOpenPBR() && hybrid);
        }

        if (m_renderGraphPassInitialized[static_cast<size_t>(SceneRenderGraphPassId::OpenPBRForward)])
        {
            const bool openpbr = SceneUsesOpenPBR() && scene;
            const std::vector<uint32_t> &forward = openpbr ? scene->GetOpenPBRForwardModules() : noModules;
            static_cast<OpenPBRForwardPass *>(m_scenePasses.openpbrForward)->SyncModules(forward);
        }

        SyncModulePipelines();
        // Change the primary variant before adopting asynchronous hit builds from the previous mode.
        if (m_renderGraphPassInitialized[static_cast<size_t>(SceneRenderGraphPassId::RayTracing)])
            static_cast<RayTracingPass *>(m_scenePasses.rayTracing)->SyncPathTracingMode();

        SyncRTHitModules();
    }

    namespace
    {
        // Changes when any owner rebuilds or releases its module pipelines, or the owners change.
        uint64_t GenerationSum(const std::vector<std::pair<ModulePipelines *, const std::vector<uint32_t> *>> &owners)
        {
            uint64_t sum = 0;
            for (const auto &[owner, modules] : owners)
                sum += owner->GetModuleGeneration() + 1;

            return sum;
        }
    } // namespace

    SceneRendererCore::ModuleOwners SceneRendererCore::GetModuleOwners() const
    {
        const Scene *scene = GetActiveScene();
        if (!SceneUsesOpenPBR() || !scene)
            return {};

        auto initialized = [this](SceneRenderGraphPassId id)
        { return m_renderGraphPassInitialized[static_cast<size_t>(id)]; };

        ModuleOwners owners;
        if (initialized(SceneRenderGraphPassId::MaterialThin))
            owners.push_back({static_cast<MaterialThinPass *>(m_scenePasses.materialThin), &scene->GetOpenPBRModules()});
        if (initialized(SceneRenderGraphPassId::MaterialShade))
            owners.push_back({static_cast<MaterialShadePass *>(m_scenePasses.materialShade), &scene->GetOpenPBRModules()});
        if (initialized(SceneRenderGraphPassId::OpenPBRForward))
        {
            owners.push_back({static_cast<OpenPBRForwardPass *>(m_scenePasses.openpbrForward),
                              &scene->GetOpenPBRForwardModules()});
        }

        // The mask owners sync later in the frame (UpdateSceneRenderGraphPassComponents); those that did last frame want
        // the scene's mask modules.
        auto *vsm = static_cast<VirtualShadowMapPass *>(m_scenePasses.virtualShadowMap);
        OpenPBRMask *masks[] = {
            m_scenePasses.depth ? &static_cast<DepthPass *>(m_scenePasses.depth)->GetMasks() : nullptr,
            m_scenePasses.depthLate ? &static_cast<DepthLatePass *>(m_scenePasses.depthLate)->GetMasks() : nullptr,
            m_scenePasses.shadow ? &static_cast<ShadowPass *>(m_scenePasses.shadow)->GetMasks() : nullptr,
            vsm ? &vsm->GetMasks() : nullptr,
            vsm ? &vsm->GetDynamicMasks() : nullptr,
        };
        for (OpenPBRMask *mask : masks)
        {
            if (mask && mask->IsActive())
                owners.push_back({mask, &scene->GetOpenPBRMaskModules()});
        }

        return owners;
    }

    // A new MaterialX module's raster pipelines (thin, shade, forward, masks) build on a worker: cold, they took about 5 s
    // per module on DX12 and 24 s on Vulkan, all on the main thread before (2026-10-25). One job runs at a time and builds
    // one module, so the shader cache never compiles a file twice at once and modules appear one by one. Every pass takes
    // a module in the same frame or none does: until then its opaque meshes keep the legacy G-buffer and lighting, and
    // its alpha-cut and forward meshes do not draw.
    void SceneRendererCore::SyncModulePipelines()
    {
        const ModuleOwners owners = GetModuleOwners();
        const bool buildDone = m_moduleBuild.done.valid() &&
                               m_moduleBuild.done.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        if (buildDone)
            FinishModuleBuild(owners);

        if (!m_moduleBuild.done.valid())
            StartModuleBuild(owners);
    }

    // A module is ready once every pass that wants it holds its pipelines. Failed and rejected modules render legacy
    // and are not waited for; the ray-traced hit groups build as one job, so they only report that they are building.
    OpenPBRBuildProgress SceneRendererCore::GetOpenPBRBuildProgress() const
    {
        std::map<uint32_t, bool> modules;
        for (const auto &[owner, wanted] : GetModuleOwners())
        {
            for (uint32_t module : *wanted)
            {
                if (m_failedModules.contains(module) || GetOpenPBRModule(module).rejected)
                    continue;

                auto [it, inserted] = modules.emplace(module, true);
                it->second = it->second && owner->HasModule(module);
            }
        }

        OpenPBRBuildProgress progress;
        progress.total = static_cast<uint32_t>(modules.size());
        progress.ready = static_cast<uint32_t>(std::count_if(modules.begin(), modules.end(), [](const auto &module)
                                                             { return module.second; }));
        progress.hitsBuilding = m_rtHitBuild.done.valid();
        return progress;
    }

    void SceneRendererCore::StartModuleBuild(const ModuleOwners &owners)
    {
        // The first module some pass lacks; a failed one waits until a pass rebuilds, and a rejected one (here or by
        // the RT hit build) until the scene's repack drops it.
        const uint64_t generations = GenerationSum(owners);
        std::optional<uint32_t> next;
        for (const auto &[owner, modules] : owners)
        {
            for (uint32_t module : *modules)
            {
                const auto failed = m_failedModules.find(module);
                const bool retry = failed == m_failedModules.end() || failed->second != generations;
                if (!next && !owner->HasModule(module) && retry && !GetOpenPBRModule(module).rejected)
                    next = module;
            }
        }

        if (!next)
            return;

        ModuleBuild build;
        build.module = *next;
        const OpenPBRPassSources group = GetOpenPBRPassSources(GetOpenPBRModule(build.module));
        build.groupKey = group.key;
        build.groupMembers = group.members;
        std::vector<std::function<void(PassInfo &)>> builders;
        for (const auto &[owner, modules] : owners)
        {
            if (owner->HasModule(build.module) || std::find(modules->begin(), modules->end(), build.module) == modules->end())
                continue;

            std::vector<std::function<void(PassInfo &)>> ownerBuilders = owner->ModuleBuilders(build.module);
            build.owners.push_back(owner);
            build.generations.push_back(owner->GetModuleGeneration());
            build.counts.push_back(ownerBuilders.size());
            builders.insert(builders.end(), ownerBuilders.begin(), ownerBuilders.end());
        }

        // Compute pipelines bind outside render passes, and graphics ones do under dynamic rendering (always on DX12):
        // then the frame's bind finds them in the cache.
        const bool nullPassKey = RHII.GetApi() == PE_GRAPHICS_API_DX12 ||
                                 (RHII.GetCaps().dynamicRendering && Settings::Get<SceneSettings>().dynamic_rendering);
        build.cancel = std::make_shared<std::atomic<bool>>(false);
        auto buildAll = [builders = std::move(builders), cancel = build.cancel, nullPassKey]
        {
            ModuleBuild::Result result;
            try
            {
                for (const auto &builder : builders)
                {
                    if (cancel->load())
                        break;

                    // Held before building, so the main thread retires a failed build's partial PassInfo too.
                    PassInfo &info = *result.infos.emplace_back(std::make_shared<PassInfo>());
                    builder(info);
                    if (info.pCompShader || nullPassKey)
                        CommandBuffer::GetPipeline(nullptr, info);
                }
            }
            catch (const std::exception &e)
            {
                result.error = e.what();
            }
            catch (...)
            {
                result.error = "unknown error";
            }

            return result;
        };
        build.done = ThreadPool::General.Enqueue(std::move(buildAll));
        PE_INFO("[OpenPBR] module pipelines queued: module %u, %zu passes", build.module, build.owners.size());
        m_moduleBuild = std::move(build);
    }

    void SceneRendererCore::FinishModuleBuild(const ModuleOwners &owners)
    {
        const ModuleBuild &build = m_moduleBuild;
        const ModuleBuild::Result &result = build.done.get();
        bool current = result.error.empty() &&
                       result.infos.size() == std::accumulate(build.counts.begin(), build.counts.end(), size_t(0));
        for (size_t i = 0; current && i < build.owners.size(); i++)
        {
            const auto wanted = std::find_if(owners.begin(), owners.end(), [&](const auto &owner)
                                             { return owner.first == build.owners[i]; });
            current = wanted != owners.end() &&
                      std::find(wanted->second->begin(), wanted->second->end(), build.module) != wanted->second->end() &&
                      build.owners[i]->GetModuleGeneration() == build.generations[i] &&
                      !build.owners[i]->HasModule(build.module);
        }

        if (current)
        {
            auto first = result.infos.begin();
            for (size_t i = 0; i < build.owners.size(); i++)
            {
                build.owners[i]->AdoptModule(build.module, {first, first + build.counts[i]});
                first += build.counts[i];
            }

            PE_INFO("[OpenPBR] module pipelines adopted: module %u", build.module);
            RHII.SavePipelineCache();
        }
        else
        {
            // A stale build is queued again by this frame's sync; a failed one only after a pass rebuilds.
            for (const auto &info : result.infos)
                RetireModulePassInfo(info);

            if (result.error.empty())
            {
                PE_INFO("[OpenPBR] module pipelines dropped: module %u (stale)", build.module);
            }
            else if (build.groupMembers > 1)
            {
                // Any member can break a combined group: this frame's sync builds the module's shape alone.
                MarkOpenPBRGroupBroken(build.groupKey);
                PE_WARN("[OpenPBR] shape group %s failed to compile; its modules build alone", build.groupKey.c_str());
                PE_INFO("[OpenPBR] module pipelines dropped: module %u (group compile failed)", build.module);
            }
            else
            {
                // Warns once and sends the module's meshes to legacy shading; the scene's next repack drops it.
                m_failedModules[build.module] = GenerationSum(owners);
                RejectOpenPBRModule(GetOpenPBRModule(build.module), result.error);

                // Every "queued" line ends in one "adopted" or "dropped": test harnesses wait on the count.
                PE_INFO("[OpenPBR] module pipelines dropped: module %u (compile failed)", build.module);
            }
        }

        m_moduleBuild = {};
    }

    namespace
    {
        // TLAS hit-group offsets index every pass's SBT: a module selects its MaterialX group only where every pass runs it
        // in the same group, compiled from the same text.
        OpenPBRHitSet CommonHitSet(const std::vector<RayTracingPass *> &passes)
        {
            const OpenPBRHitSet &first = passes.front()->GetHitSet();
            OpenPBRHitSet common;
            common.groups = first.groups;
            for (size_t i = 0; i < first.modules.size(); i++)
            {
                const uint32_t group = first.moduleGroups[i];
                const auto agrees = [&](const RayTracingPass *pass)
                {
                    const OpenPBRHitSet &set = pass->GetHitSet();
                    return set.HitGroup(first.modules[i]) == 1u + group && set.groups[group] == first.groups[group];
                };

                if (!std::all_of(passes.begin(), passes.end(), agrees))
                    continue;

                common.modules.push_back(first.modules[i]);
                common.moduleGroups.push_back(group);
            }

            return common;
        }

        // Every pass holds the first one's set.
        bool HitSetsAgree(const std::vector<RayTracingPass *> &passes)
        {
            return std::all_of(passes.begin(), passes.end(), [&](const RayTracingPass *pass)
                               { return pass->GetHitSet() == passes.front()->GetHitSet(); });
        }
    } // namespace

    // RT hit groups follow the scene's modules while OpenPBR is effective and its sky (bound by module hits) exists: one
    // hit group per shape group the modules are in (OpenPBRHitSet). A new list builds the RT passes' pipelines on a
    // worker: cold slangc and driver compiles of per-module groups took 90 s for four modules on DX12 and 410 s on Vulkan
    // (2026-10-21), all of it on the main thread before. Instances select a MaterialX group only where every pass runs
    // their module in the same group, so they keep the legacy hit until then. Without modules the groups go at once
    // (legacy-only pipelines are cheap, and module groups bind the sky). The first RT pass to trace refits the instances
    // before any ray reads them.
    void SceneRendererCore::SyncRTHitModules()
    {
        static const std::vector<uint32_t> noModules;
        static const OpenPBRHitSet noHits;
        Scene *scene = GetActiveScene();
        const bool openpbrSky = m_skyBox.GetOpenPBRRadiance() && m_skyBox.GetOpenPBRIrradiance();
        const bool hits = SceneUsesOpenPBR() && openpbrSky && scene;
        const std::vector<uint32_t> &visibility = hits ? scene->GetOpenPBRModules() : noModules;
        const std::vector<uint32_t> &forward = hits ? scene->GetOpenPBRForwardModules() : noModules;

        // Visibility and forward meshes' modules (alpha-blend and Transmission meshes run their graph at camera hits too).
        // A module rejected since the scene's last repack leaves its list at the next one: build nothing for it meanwhile.
        std::vector<uint32_t> modules;
        for (const std::vector<uint32_t> *list : {&visibility, &forward})
        {
            for (uint32_t module : *list)
            {
                const bool listed = std::find(modules.begin(), modules.end(), module) != modules.end();
                if (!listed && !GetOpenPBRModule(module).rejected)
                    modules.push_back(module);
            }
        }

        const std::pair<SceneRenderGraphPassId, IRenderPassComponent *> rayTracers[] = {
            {SceneRenderGraphPassId::RayTracing, m_scenePasses.rayTracing},
            {SceneRenderGraphPassId::GlobalIllumination, m_scenePasses.globalIllumination},
            {SceneRenderGraphPassId::ScreenProbes, m_scenePasses.screenProbes},
            {SceneRenderGraphPassId::Reflections, m_scenePasses.reflections},
        };
        std::vector<RayTracingPass *> passes;
        for (const auto &[id, pass] : rayTracers)
        {
            if (pass && m_renderGraphPassInitialized[static_cast<size_t>(id)])
                passes.push_back(static_cast<RayTracingPass *>(pass));
        }

        // Before adopting: a build still in flight is stale once its passes drop their groups.
        if (modules.empty())
        {
            // ponytail: the worker checks between passes, so the pass it is building still finishes (minutes cold);
            // pass the flag into BuildTracePassInfo's module loop if that wait ever matters.
            if (m_rtHitBuild.done.valid())
                m_rtHitBuild.cancel->store(true);

            for (RayTracingPass *pass : passes)
                pass->SyncHitModules(noHits);
        }

        const bool buildDone = m_rtHitBuild.done.valid() &&
                               m_rtHitBuild.done.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        if (buildDone)
            FinishRTHitBuild();

        // A build is due when a pass lacks the list, or the passes' sets disagree (one built while the shape list grew).
        bool agree = HitSetsAgree(passes);
        const bool due = !passes.empty() && (!agree || passes.front()->GetHitSet().modules != modules);
        if (!modules.empty() && !m_rtHitBuild.done.valid() && due)
        {
            StartRTHitBuild(passes, modules);
            agree = HitSetsAgree(passes); // a retarget may have changed them
        }

        if (!scene)
            return;

        // Passes that agree hand the scene their set as is, with no copy unless it changed.
        if (passes.empty())
            scene->SetRTHitModules(noHits);
        else if (agree)
            scene->SetRTHitModules(passes.front()->GetHitSet());
        else
            scene->SetRTHitModules(CommonHitSet(passes));
    }

    void SceneRendererCore::StartRTHitBuild(const std::vector<RayTracingPass *> &passes,
                                            const std::vector<uint32_t> &modules)
    {
        // Every pass builds from one set, so their SBTs agree once all adopt it. A pass whose groups already hold every
        // shape (a module of a known shape) only takes the new list, with no compile.
        RTHitBuild build;
        build.set = MakeOpenPBRHitSet(modules);
        std::vector<std::function<RayTracingPass::HitBuildResult()>> prepared;
        size_t retargeted = 0;
        for (RayTracingPass *pass : passes)
        {
            if (pass->GetHitSet() == build.set)
                continue;

            if (pass->RetargetHitSet(build.set))
            {
                retargeted++;
                continue;
            }

            build.passes.push_back(pass);
            build.generations.push_back(pass->GetHitGeneration());
            prepared.push_back(pass->PrepareHitBuild(build.set));
        }

        if (retargeted > 0)
        {
            PE_INFO("[RT] hit groups kept: %zu MaterialX modules in %zu shape groups, %zu passes",
                    modules.size(),
                    build.set.groups.size(),
                    retargeted);
        }

        if (prepared.empty())
            return;

        // One worker builds the passes in turn, so the any-hits they share compile once.
        build.cancel = std::make_shared<std::atomic<bool>>(false);
        auto buildAll = [prepared = std::move(prepared), cancel = build.cancel]
        {
            std::vector<RayTracingPass::HitBuildResult> results;
            for (const auto &buildPass : prepared)
                results.push_back(cancel->load() ? RayTracingPass::HitBuildResult{} : buildPass());

            return results;
        };
        build.done = ThreadPool::General.Enqueue(std::move(buildAll));
        PE_INFO("[RT] hit group build started: %zu MaterialX modules in %zu shape groups, %zu passes",
                modules.size(),
                build.set.groups.size(),
                build.passes.size());
        m_rtHitBuild = std::move(build);
    }

    void SceneRendererCore::FinishRTHitBuild()
    {
        const RTHitBuild &build = m_rtHitBuild;
        const std::vector<RayTracingPass::HitBuildResult> &results = build.done.get();
        size_t adopted = 0;
        std::vector<size_t> failedGroups;
        for (size_t i = 0; i < results.size(); i++)
        {
            const RayTracingPass::HitBuildResult &result = results[i];
            if (result.info && build.passes[i]->AdoptHitBuild(result.info, build.set, build.generations[i]))
                adopted++;

            // Not adopted: this frame's sync builds the set anew, without what failed (once per group, not per pass).
            const bool reported = std::find(failedGroups.begin(), failedGroups.end(), result.failedGroup) != failedGroups.end();
            if (result.failedGroup != SIZE_MAX && !reported)
            {
                failedGroups.push_back(result.failedGroup);
                RayTracingPass::HandleHitGroupFailure(build.set, result.failedGroup, result.error);
            }
        }

        // The driver compiled the groups just now: keep them for the next launch even if this one never exits cleanly.
        if (adopted > 0)
            RHII.SavePipelineCache();

        // Test harnesses read the group count: the legacy group plus one per shape group.
        PE_INFO("[RT] hit group build finished: %zu of %zu passes adopted, %zu hit groups",
                adopted,
                results.size(),
                1 + build.set.groups.size());
        m_rtHitBuild = {};
    }

    bool SceneRendererCore::IsPassEnabled(SceneRenderGraphPassId passId) const
    {
        if (IsSceneRenderGraphPassUnavailable(passId))
            return false;

        // TAA initializes first. Keep spatial reconstruction and replace its AA when the bake lacks TAA.
        const bool fallback = passId == SceneRenderGraphPassId::Upsample || passId == SceneRenderGraphPassId::FXAA;
        if (fallback && IsSceneRenderGraphPassUnavailable(SceneRenderGraphPassId::TAA))
            return m_renderGraphPassEnabled[static_cast<size_t>(SceneRenderGraphPassId::TAA)] ||
                   m_renderGraphPassEnabled[static_cast<size_t>(passId)];

        return m_renderGraphPassEnabled[static_cast<size_t>(passId)];
    }

    void SceneRendererCore::SetPassDeferred(SceneRenderGraphPassId passId, bool deferred)
    {
        m_renderGraphPassDeferred[static_cast<size_t>(passId)] = deferred;
    }

    bool SceneRendererCore::IsPassDeferred(SceneRenderGraphPassId passId) const
    {
        return m_renderGraphPassDeferred[static_cast<size_t>(passId)];
    }

    void SceneRendererCore::AddScenePassesToRenderGraph()
    {
        m_renderPassOrdersRevision = Settings::Get<SceneSettings>().render_pass_orders_revision;
        AddSceneRenderGraphPasses(m_renderGraph,
                                  m_scenePasses,
                                  [this](SceneRenderGraphPassId passId)
                                  { return IsPassEnabled(passId) && !IsPassDeferred(passId); });

        // Deferred passes run in their normal graph order, just later in the frame: the player
        // executes this graph after compositing its UI so display-space post covers the whole
        // image. Own graph, so RenderGraph still issues each pass's declared input barriers.
        m_deferredRenderGraph.Clear();
        AddSceneRenderGraphPasses(m_deferredRenderGraph,
                                  m_scenePasses,
                                  [this](SceneRenderGraphPassId passId)
                                  { return IsPassEnabled(passId) && IsPassDeferred(passId); });
        // Its images come from the main graph, so its reads and loads have no writer here: nothing to report.
        m_deferredRenderGraph.Compile(false);

        // RenderGraph::Compile sorts script registrations among the built-in passes.
        const std::vector<ScriptRenderPass> &scriptPasses = GetScriptRenderPasses();
        auto scriptDefaultOrder = [&](size_t i)
        {
            return scriptPasses[i].order == kScriptRenderPassUnplacedOrder ? kScriptRenderPassUnplacedOrder + static_cast<uint32_t>(i) * 10u
                                                                           : scriptPasses[i].order;
        };
        for (size_t i = 0; i < scriptPasses.size(); i++)
        {
            std::string passName = scriptPasses[i].name;
            const auto passId = static_cast<RenderGraph::PassID>(kScriptRenderPassIdBase + i);
            std::function<void(RGBuilder &)> declare;
            if (!scriptPasses[i].reads.empty() || !scriptPasses[i].writes.empty())
            {
                declare = [reads = scriptPasses[i].reads, writes = scriptPasses[i].writes](RGBuilder &builder)
                {
                    SceneRendererHost *host = GetActiveSceneRendererHost();
                    if (!host)
                        return;
                    const auto image = [host](const std::string &name)
                    {
                        Image *found = host->GetRenderTarget(name);
                        return found ? found : host->GetDepthStencilTarget(name);
                    };
                    for (const std::string &name : reads)
                        builder.Read(image(name));
                    for (const std::string &name : writes)
                    {
                        if (Image *target = image(name); target && PeFormatHasDepth(target->GetFormat()))
                            builder.OutputDepth(target, true);
                        else
                            builder.OutputColor(target, true);
                    }
                };
            }

            // Bind this declaration to its registration without retaining Lua across reload.
            // Pin only during execution: a callback can remove or replace itself.
            const auto callback = std::weak_ptr{scriptPasses[i].execute};
            auto active = [callback]()
            {
                return !callback.expired();
            };
            auto record = [callback](CommandBuffer *cmd)
            {
                if (auto execute = callback.lock(); execute && *execute)
                    (*execute)(cmd);
            };

            const auto order = GetSceneRenderGraphPassOrder(passId, passName, scriptDefaultOrder(i));
            m_renderGraph.AddPass(passId, order, passName, std::move(active), std::move(record), std::move(declare));
        }

        // Saved sort numbers that break the frame (a read before its writer, a column clash) render with the default
        // order instead; the saved numbers are kept. Build time only, and only when the pipeline overrides orders.
        if (!Settings::Get<SceneSettings>().render_pass_orders.empty())
        {
            std::unordered_map<RenderGraph::PassID, uint32_t> defaults;
            std::unordered_map<RenderGraph::PassID, uint32_t> saved;
            for (const RenderGraph::Pass &pass : m_renderGraph.GetPasses())
            {
                saved[pass.id] = pass.order;
                defaults[pass.id] = pass.id >= kScriptRenderPassIdBase
                                        ? scriptDefaultOrder(pass.id - kScriptRenderPassIdBase)
                                        : DefaultSceneRenderGraphPassOrder(static_cast<SceneRenderGraphPassId>(pass.id));
            }
            RenderGraph atDefaults = m_renderGraph;
            atDefaults.SetPassOrders(defaults);
            if (const auto added = atDefaults.NewProblems(saved); !added.empty())
            {
                PE_WARN("[Pipeline] Saved pass order is not valid (%s); rendering with the default order", added.front().text.c_str());
                m_renderGraph.SetPassOrders(defaults);
                m_deferredRenderGraph.SetPassOrders(defaults);
                m_deferredRenderGraph.Compile(false);
            }
        }
    }

    void SceneRendererCore::UpdateRenderPassComponents()
    {
        UpdateSceneRenderGraphPassComponents(m_scenePasses,
                                             [this](SceneRenderGraphPassId passId)
                                             { return IsPassEnabled(passId); });
    }

    void SceneRendererCore::InitEnabledRenderPassComponents(CommandBuffer *cmd)
    {
        InitEnabledSceneRenderGraphPassComponents(
            m_scenePasses,
            [this](SceneRenderGraphPassId passId)
            { return IsPassEnabled(passId); },
            m_renderGraphPassInitialized,
            m_renderGraphPassLastEnabledFrame,
            cmd);
    }

    void SceneRendererCore::SetRenderPassScene(Scene &scene)
    {
        m_scene = &scene;
        SetSceneRenderGraphPassScene(m_scenePasses, scene);
    }

    void SceneRendererCore::ExecuteRenderGraph(CommandBuffer *cmd)
    {
        if (m_scene)
            m_scene->UploadDynamicUniforms(cmd);

        m_renderGraph.Execute(cmd);
        if (m_scene)
            m_scene->CopyClusterPageRequestsReadback(cmd);
        ++m_renderedFrames;
    }

    void SceneRendererCore::ExecuteDeferredRenderGraph(CommandBuffer *cmd)
    {
        m_deferredRenderGraph.Execute(cmd);
    }

    void SceneRendererCore::PollShaders(std::optional<size_t> hash)
    {
        ReloadRenderPassShaders(m_renderPassComponents, hash);
        InvalidateMaterialLayouts(); // a shader file changed: material layouts re-hash their sources
    }

    void SceneRendererCore::CreateFrameResources(uint32_t imageCount,
                                                 std::string_view acquireNamePrefix,
                                                 std::string_view submitNamePrefix,
                                                 PeBarrierSync acquireStageFlags,
                                                 PeBarrierSync submitStageFlags)
    {
        m_cmds.assign(RHII.GetFrameSlotCount(), nullptr);
        CreateSceneFrameSemaphores(m_acquireSemaphores,
                                   m_submitSemaphores,
                                   imageCount,
                                   acquireNamePrefix,
                                   submitNamePrefix,
                                   acquireStageFlags,
                                   submitStageFlags);
    }

    void SceneRendererCore::DestroyFrameResources()
    {
        m_frameDisplayOverride = nullptr;
        WaitSceneFrameCommands(m_cmds);
        m_cmds.clear();

        DestroySceneFrameSemaphores(m_acquireSemaphores);
        DestroySceneFrameSemaphores(m_submitSemaphores);
    }

    void SceneRendererCore::WaitPreviousFrameCommands()
    {
        WaitPreviousSceneFrameCommand(m_cmds);
    }

    void SceneRendererCore::WaitAllFrameCommands()
    {
        WaitSceneFrameCommandsAndCleanup(m_cmds);
    }

    void SceneRendererCore::SubmitAndPresent(const SceneFrameRecordCallback &recordFrame,
                                             const SceneFrameScreenshotCallback &saveScreenshot,
                                             const SceneFrameSubmitLabels &labels)
    {
        SubmitAndPresentSceneFrame(m_cmds, m_acquireSemaphores, m_submitSemaphores, recordFrame, m_screenshotPending, saveScreenshot, labels);
    }

    Image *SceneRendererCore::GetScreenshotRT()
    {
        if (!m_screenshotRT)
            m_screenshotRT = CreateScreenshotTarget(m_renderTargets);

        return m_screenshotRT;
    }

    void SceneRendererCore::SetScreenshotPath(std::string path)
    {
        m_screenshotPath = std::move(path);
    }

    void SceneRendererCore::QueueScreenshotReadback(CommandBuffer *cmd, Image *sourceImage, const std::string &stagingBufferName)
    {
        m_screenshotPending =
            QueueSceneScreenshotReadback(cmd, sourceImage, GetScreenshotRT(), m_screenshotBuffer, m_screenshotRowPitch, stagingBufferName);
    }

    bool SceneRendererCore::SaveScreenshot(std::string *savedPath)
    {
        return SaveSceneScreenshot(m_screenshotBuffer, m_screenshotRT, m_screenshotPath, m_screenshotRowPitch, savedPath);
    }

    void SceneRendererCore::DestroyScreenshotBuffer()
    {
        Buffer::Destroy(m_screenshotBuffer);
        m_screenshotRowPitch = 0;
        m_screenshotPending = false;
    }
} // namespace pe
