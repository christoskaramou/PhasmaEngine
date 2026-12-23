#include "RayTracingPass.h"
#include "GlobalIlluminationPass.h"
#include "ShadowPass.h"
#include "API/AccelerationStructure.h"
#include "Render/SceneRenderTargets.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Camera/Camera.h"
#include "Scene/OpenPBRMaterial.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Render/SceneRendererHost.h"
#include "Skybox/Skybox.h"

namespace pe
{
    namespace
    {
        // What a trace pipeline build reads from its pass, copied so a worker thread can build it.
        struct TraceDesc
        {
            std::string name;
            std::vector<Define> defines;
            std::vector<Define> hitDefines;
            std::vector<std::string> hitSources; // OpenPBRHitGroup::source, in SBT order after the legacy group
        };

        TraceDesc MakeTraceDesc(bool hdr,
                                bool probeTracing,
                                bool screenProbes,
                                bool reflections,
                                bool pathTracing,
                                bool live,
                                ::PeFormat velocityFormat,
                                const OpenPBRHitSet &set)
        {
            TraceDesc desc;
            if (pathTracing)
                desc.defines.push_back({"PATH_TRACING", "1"});
            else if (velocityFormat == PE_FORMAT_R16G16_SFLOAT)
                desc.defines.push_back({"RT_MOTION", "1"});
            else if (velocityFormat == PE_FORMAT_R16G16B16A16_SFLOAT)
                desc.defines.push_back({"RT_MOTION", "2"});
            else if (velocityFormat == PE_FORMAT_R32G32B32A32_SFLOAT)
                desc.defines.push_back({"RT_MOTION", "3"});

            if (live)
                desc.defines.push_back({"LIVE_PATH_TRACING", "1"});

            if (hdr)
                desc.defines.push_back({"HDR_SCENE", "1"});
            if (probeTracing)
                desc.defines.push_back({"GI_PROBES", "1"});
            else
                desc.defines.push_back({"GI_SHADING", "1"});
            if (screenProbes)
                desc.defines.push_back({"SCREEN_PROBES", "1"});
            if (reflections)
                desc.defines.push_back({"REFLECTIONS", "1"});

            if (pathTracing)
                desc.name = live ? "LivePathTracingPipeline" : "PathTracingPipeline";
            else if (screenProbes)
                desc.name = "SP_ProbeTracing";
            else if (reflections)
                desc.name = "LR_Tracing";
            else
                desc.name = probeTracing ? "GI_ProbeTracing" : "RayTracingPipeline";

            // Each MaterialX shape group runs its shapes' graphs at the hit: instances select a group by their SBT offset
            // (WriteRTInstances), and the hit selects its shape through the slot table (UpdateShapeSlots). Group hits read
            // only these defines, so passes that agree on them share one compiled shader (one module's closest-hit
            // compiled cold in about 4 s to DXIL and 22 s to SPIR-V, 2026-10-21); every pass shares the any-hit.
            // SCREEN_PROBES and REFLECTIONS also select this frame's probe atlas (ProbeVolume.hlsl GI_AFTER_UPDATE), as
            // their legacy hits do.
            desc.hitDefines = {{"PE_MATERIAL_HIT", "1"}, {probeTracing ? "GI_PROBES" : "GI_SHADING", "1"}};
            if (pathTracing)
                desc.hitDefines.push_back({"PATH_TRACING", "1"});
            if (live)
                desc.hitDefines.push_back({"LIVE_PATH_TRACING", "1"});
            if (screenProbes)
                desc.hitDefines.push_back({"SCREEN_PROBES", "1"});

            if (reflections)
                desc.hitDefines.push_back({"REFLECTIONS", "1"});

            for (const OpenPBRHitGroup &group : set.groups)
                desc.hitSources.push_back(group.source);

            return desc;
        }

        // SIZE_MAX, or the hit group whose shaders do not compile (with `error`), leaving `info` unbuilt.
        size_t BuildTracePassInfo(PassInfo &info, const TraceDesc &desc, std::string &error)
        {
            const std::string rayTrace = Path::RuntimeAssets + "Shaders/RayTracing/RayTrace.hlsl";
            auto legacy = [&](const char *entry, PeShaderStageFlags stage)
            {
                return Shader::Create({.sourcePath = rayTrace,
                                       .entryPoint = entry,
                                       .stage = stage,
                                       .defines = desc.defines});
            };
            Shader *rayGen = legacy("raygeneration", PE_SHADER_STAGE_RAYGEN_KHR);
            Shader *closestHit = legacy("closesthit", PE_SHADER_STAGE_CLOSEST_HIT_KHR);
            Shader *anyHit = legacy("anyhit", PE_SHADER_STAGE_ANY_HIT_KHR);
            Shader *miss = legacy("miss", PE_SHADER_STAGE_MISS_KHR);

            info.name = desc.name;
            info.acceleration.rayGen = rayGen;
            info.acceleration.miss = {miss};
            info.acceleration.hitGroups = {{.closestHit = closestHit, .anyHit = anyHit}};

            const std::vector<Define> maskDefines = {{"PE_MATERIAL_HIT", "1"}, {"GI_PROBES", "1"}};
            // Not skipped when another pass rejected a module: an adopted group's hits still compile (from the cache)
            // when a resize rebuilds this pipeline in place, before the scene's next list drops the module.
            for (size_t g = 0; g < desc.hitSources.size(); g++)
            {
                HitGroup &group = info.acceleration.hitGroups.emplace_back(); // info frees what compiled
                try
                {
                    group.closestHit = Shader::Create({.sourcePath = desc.hitSources[g],
                                                       .entryPoint = "pe_hit_closest",
                                                       .stage = PE_SHADER_STAGE_CLOSEST_HIT_KHR,
                                                       .defines = desc.hitDefines});
                    group.anyHit = Shader::Create({.sourcePath = desc.hitSources[g],
                                                   .entryPoint = "pe_hit_any",
                                                   .stage = PE_SHADER_STAGE_ANY_HIT_KHR,
                                                   .defines = maskDefines});
                }
                catch (const std::exception &failure)
                {
                    error = failure.what();
                    return g;
                }
            }

            // Camera ray, two continuations (into and out of glass), a mirror ray (RTCommon RT_REFLECTION_MAX_DEPTH), and
            // the reflected hit's shadow ray.
            info.acceleration.maxRecursionDepth = 5;
            info.Update();
            return SIZE_MAX;
        }

        // In-flight frames still use the old pipeline and its descriptor sets: retire both with the frame, as module
        // passes do. A later list with the same shaders must build a pipeline of its own, not reuse one that
        // references the retired pass info.
        void RetirePassInfo(const std::shared_ptr<PassInfo> &info)
        {
            CommandBuffer::RetirePipelines(*info);
            RHII.AddToDeletionQueue([retired = info] {});
        }
    } // namespace

    void RayTracingPass::Init()
    {
        m_scene = nullptr;
        auto *rs = &RequireActiveSceneRendererHost();
        m_display = rs->GetViewportRT();
        m_primaryVelocity = rs->GetRenderTarget("velocity");
        m_velocityFormat = m_primaryVelocity ? m_primaryVelocity->GetFormat() : PE_FORMAT_UNDEFINED;

        // Primary-hit depth for RTDepthResolvePass. Registry targets are destroyed wholesale on
        // resize, so create-by-name here is always fresh-sized.
        m_rtDepth = rs->CreateRenderTarget("rtDepth", PE_FORMAT_R32_SFLOAT);
        if (IsPathTracing(Settings::Get<SceneSettings>().render_mode))
            CreatePathHistory();

        m_uniforms.resize(RHII.GetFrameSlotCount());
        m_staleDescriptorFrames = ~0u;
    }

    void RayTracingPass::CreatePathHistory()
    {
        ImageDesc desc{};
        desc.width = m_display->GetWidth();
        desc.height = m_display->GetHeight();
        desc.format = PE_FORMAT_R32G32B32A32_SFLOAT;
        const bool live = Settings::Get<SceneSettings>().render_mode == RenderMode::LivePathTracing;
        desc.usage = PE_IMAGE_USAGE_STORAGE;
        if (live)
            desc.usage |= PE_IMAGE_USAGE_SAMPLED;

        desc.name = "PathHistory";
        m_pathHistory = Image::Create(desc);
        m_pathHistory->CreateUAV(PE_IMAGE_VIEW_TYPE_2D, 0);
        m_pathSamples = 0;
        if (!live)
            return;

        m_pathHistory->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
        desc.format = PE_FORMAT_R16G16B16A16_SFLOAT;
        auto create = [&](const char *name)
        {
            desc.name = name;
            Image *image = Image::Create(desc);
            image->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
            image->CreateUAV(PE_IMAGE_VIEW_TYPE_2D, 0);
            return image;
        };

        m_guides[0] = create("LiveNormalRough");
        m_guides[1] = create("LiveMotionDepth");
        m_guides[2] = create("LiveAlbedoReactive");
        m_colors[0] = create("LiveColor0");
        m_colors[1] = create("LiveColor1");
        m_geometry[0] = create("LiveGeometry0");
        m_geometry[1] = create("LiveGeometry1");

        // ReSTIR shades every pixel, but persists one rotating representative per 2x2 tile.
        desc.width = (desc.width + 1u) / 2u;
        desc.height = (desc.height + 1u) / 2u;
        desc.format = PE_FORMAT_R32G32B32A32_UINT;
        m_reservoirs[0] = create("LiveReservoir0");
        m_reservoirs[1] = create("LiveReservoir1");
        m_liveResolve = std::make_shared<PassInfo>();
    }

    void RayTracingPass::ReleasePathHistory()
    {
        if (!m_pathHistory)
            return;

        auto retire = [](Image *&image)
        {
            RHII.AddToDeletionQueue([image]() mutable
                                    { Image::Destroy(image); });
            image = nullptr;
        };

        retire(m_pathHistory);
        m_pathSamples = 0;
        if (!m_liveResolve)
            return;

        RetirePassInfo(m_liveResolve);
        m_liveResolve.reset();
        for (auto &guide : m_guides)
            retire(guide);

        for (auto &color : m_colors)
            retire(color);

        for (auto &geometry : m_geometry)
            retire(geometry);

        for (auto &reservoir : m_reservoirs)
            retire(reservoir);
    }

    std::vector<PassInfo *> RayTracingPass::GetPassInfos() noexcept
    {
        if (m_liveResolve)
            return {m_passInfo.get(), m_liveResolve.get()};

        return {m_passInfo.get()};
    }

    void RayTracingPass::SyncPathTracingMode()
    {
        if (m_probeTracing || m_uniforms.empty())
            return;

        const auto mode = Settings::Get<SceneSettings>().render_mode;
        const bool live = mode == RenderMode::LivePathTracing;
        if (IsPathTracing(mode) == (m_pathHistory != nullptr) && live == (m_liveResolve != nullptr))
            return;

        ReleasePathHistory();
        if (IsPathTracing(mode))
            CreatePathHistory();

        RetirePassInfo(m_passInfo);
        m_passInfo = std::make_shared<PassInfo>();
        UpdatePassInfo();
        UpdateDescriptorSets();
    }

    uint32_t RayTracingPass::GetPathSampleCount() const
    {
        if (!m_pathHistory || !IsPathTracing(Settings::Get<SceneSettings>().render_mode))
            return 0;

        return RequireActiveSceneRendererHost().GetRenderedFrames() <= m_pathFrame ? m_pathSamples : 0u;
    }

    void RayTracingPass::UpdatePathHistory(Scene &scene, RayTracingPassUBO &ubo)
    {
        const SkyBox &sky = RequireActiveSceneRendererHost().GetSkyBox();
        auto viewId = [](Image *image) -> uint64_t
        {
            return image && image->GetSRV() ? image->GetSRV()->GetUniqueId() : 0;
        };

        // Before setting frame: only camera and shading inputs, not the changing RNG seed.
        const std::string_view shading(reinterpret_cast<const char *>(&ubo), offsetof(RayTracingPassUBO, camForward));
        const PathInputs inputs{
            &scene,
            scene.GetGeneration(),
            scene.GetGeometryVersion(),
            scene.GetTransformVersion(),
            scene.GetMeshConstantsVersion(),
            scene.GetGiInputVersion(),
            SceneUsesOpenPBR(),
            ubo.IBL != 0,
            ubo.shadows != 0,
            ubo.use_Disney_PBR != 0,
            viewId(sky.GetCubeMap()),
            viewId(sky.GetOpenPBRRadiance()),
            viewId(sky.GetOpenPBRIrradiance()),
            Fnv1a64(shading)};

        const bool environmentChanged = inputs.sky != m_pathInputs.sky ||
                                        inputs.radiance != m_pathInputs.radiance ||
                                        inputs.irradiance != m_pathInputs.irradiance;
        if (environmentChanged)
            RebindDescriptorSets();

        bool reset = inputs != m_pathInputs;
        if (m_liveResolve)
        {
            // GetGeometryVersion also advances on animated material byte uploads, not just rebuilds.
            const uint64_t geometryId = scene.GetBuffer() ? scene.GetBuffer()->GetUniqueId() : 0;
            const bool geometryChanged = geometryId != m_liveGeometryId || scene.GetMeshCount() != m_liveMeshCount;
            const bool sceneChanged = inputs.scene != m_pathInputs.scene || inputs.generation != m_pathInputs.generation;

            // Match SceneLights' packed indices without invalidating reuse for animated light transforms.
            uint32_t panels = 0;
            for (const auto &light : scene.GetAreaLights())
            {
                if (!light.nodeId || scene.IsNodeHierarchyEnabled(light.nodeId))
                    ++panels;
            }

            const bool layoutChanged = sceneChanged || geometryChanged || panels != m_livePanelCount;
            // Keep continuous light and volume fades; discrete switches invalidate both color and reservoirs.
            const bool brdfChanged = inputs.openPBR != m_pathInputs.openPBR || inputs.disney != m_pathInputs.disney;
            const bool lightingChanged = inputs.ibl != m_pathInputs.ibl || inputs.shadows != m_pathInputs.shadows;
            const bool shadingChanged = environmentChanged || brdfChanged || lightingChanged;
            reset = LiveCameraCut(scene, ubo) || layoutChanged || shadingChanged;
            m_livePanelCount = panels;
            m_liveGeometryId = geometryId;
            m_liveMeshCount = scene.GetMeshCount();
        }

        // Rendered frames: the RHI counter also counts a frame the swapchain skipped, which drew nothing to lose.
        const bool missedFrame = RequireActiveSceneRendererHost().GetRenderedFrames() > m_pathFrame;
        if (reset || missedFrame)
            m_pathSamples = 0;

        m_pathInputs = inputs;
        ubo.pathSample = m_pathSamples;
    }

    bool RayTracingPass::LiveCameraCut(Scene &scene, const RayTracingPassUBO &ubo)
    {
        const auto *camera = scene.GetActiveCamera();
        const mat4 projection = camera->GetProjectionNoJitter();
        const bool optics = camera != m_pathCamera || projection != m_pathProjection || ubo.lens != m_pathLens;
        const bool turned = glm::dot(vec3(ubo.invView[2]), vec3(m_pathView[2])) < 0.8f ||
                            glm::dot(vec3(ubo.invView[1]), vec3(m_pathView[1])) < 0.8f;
        const bool jumped = glm::distance(vec3(ubo.invView[3]), vec3(m_pathView[3])) > 5.f;
        const bool colorChanged = m_linearColor != ubo.linear_color;

        m_pathCamera = camera;
        m_pathProjection = projection;
        m_pathView = ubo.invView;
        m_pathLens = ubo.lens;
        m_linearColor = ubo.linear_color;
        return optics || turned || jumped || colorChanged;
    }

    void RayTracingPass::UpdatePassInfo()
    {
        BuildTracePipeline();
        BuildLiveResolve();
    }

    void RayTracingPass::BuildLiveResolve()
    {
        if (m_liveResolve)
        {
            m_liveResolve->name = "LivePathResolve";
            m_liveResolve->pCompShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/RayTracing/LivePathResolve.hlsl",
                                                         .entryPoint = "mainCS",
                                                         .stage = PE_SHADER_STAGE_COMPUTE});
            m_liveResolve->Update();
        }
    }

    void RayTracingPass::BuildTracePipeline()
    {
        m_hitGeneration++;
        m_pathSamples = 0;
        const bool hdr = m_display->GetFormat() == PE_FORMAT_R16G16B16A16_SFLOAT;
        const TraceDesc desc = MakeTraceDesc(
            hdr, m_probeTracing, m_screenProbes, m_reflections,
            m_pathHistory != nullptr, m_liveResolve != nullptr, m_velocityFormat, m_hitSet);
        std::string error;
        const size_t failed = BuildTracePassInfo(*m_passInfo, desc, error);
        if (failed != SIZE_MAX)
        {
            // The scene's next sync builds the set anew on a worker, without what failed.
            HandleHitGroupFailure(m_hitSet, failed, error);
            m_hitSet = {};
        }

        // Throws so shader hot reload restores the previous pipeline.
        PE_ERROR_IF(failed != SIZE_MAX, "[RT] %s: a MaterialX shape group failed to compile", desc.name.c_str());
    }

    // The slot table MaterialHitHead reads by the hit record's module index; the old one outlives frames in flight.
    void RayTracingPass::UpdateShapeSlots()
    {
        if (m_shapeSlots)
            RHII.AddToDeletionQueue([retired = m_shapeSlots]()
                                    { Buffer *buffer = retired; Buffer::Destroy(buffer); });

        m_shapeSlots = nullptr;
        if (m_hitSet.modules.empty())
            return;

        const uint32_t last = *std::max_element(m_hitSet.modules.begin(), m_hitSet.modules.end());
        std::vector<uint32_t> slots(last + 1u, UINT32_MAX);
        for (uint32_t module : m_hitSet.modules)
            slots[module] = GetOpenPBRShapeSlot(GetOpenPBRModule(module));

        m_shapeSlots = Buffer::Create({
            .size = slots.size() * sizeof(uint32_t),
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER,
            .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
            .name = "RT_shape_slots",
        });

        BufferRange range{};
        range.data = slots.data();
        range.size = slots.size() * sizeof(uint32_t);
        range.offset = 0;
        m_shapeSlots->Copy(1, &range, false);
    }

    void RayTracingPass::HandleHitGroupFailure(const OpenPBRHitSet &set, size_t group, const std::string &error)
    {
        const OpenPBRHitGroup &failed = set.groups[group];
        if (failed.members > 1)
        {
            // Any member can break a combined group, as in the raster passes (SceneRendererCore::FinishModuleBuild).
            MarkOpenPBRGroupBroken(failed.key);
            PE_WARN("[RT] shape group %s: hit shaders failed to compile; its shapes build alone", failed.key.c_str());
            return;
        }

        // Warns once per module and sends its meshes to legacy shading; the scene's next repack drops it.
        for (size_t i = 0; i < set.modules.size(); i++)
        {
            if (set.moduleGroups[i] == group)
                RejectOpenPBRModule(GetOpenPBRModule(set.modules[i]), error);
        }
    }

    void RayTracingPass::SyncHitModules(const OpenPBRHitSet &set)
    {
        m_hitGeneration++; // a build prepared for another set is stale now
        if (set == m_hitSet)
            return;

        m_hitSet = set;
        UpdateShapeSlots();
        RetirePassInfo(m_passInfo);
        m_passInfo = std::make_shared<PassInfo>();
        BuildTracePipeline();
        UpdateDescriptorSets();
    }

    std::function<RayTracingPass::HitBuildResult()> RayTracingPass::PrepareHitBuild(const OpenPBRHitSet &set) const
    {
        const bool hdr = m_display->GetFormat() == PE_FORMAT_R16G16B16A16_SFLOAT;
        auto desc = MakeTraceDesc(
            hdr, m_probeTracing, m_screenProbes, m_reflections,
            m_pathHistory != nullptr, m_liveResolve != nullptr, m_velocityFormat, set);
        return [desc = std::move(desc)]
        {
            // Not adopted: the main thread handles the failed group (HandleHitGroupFailure), and the next set builds anew.
            HitBuildResult result;
            auto info = std::make_shared<PassInfo>();
            result.failedGroup = BuildTracePassInfo(*info, desc, result.error);
            if (result.failedGroup != SIZE_MAX)
                return result;

            // Ray tracing binds outside render passes: the frame's bind finds this pipeline in the cache.
            CommandBuffer::GetPipeline(nullptr, *info);
            result.info = info;
            return result;
        };
    }

    bool RayTracingPass::AdoptHitBuild(const std::shared_ptr<PassInfo> &info,
                                       const OpenPBRHitSet &set,
                                       uint64_t generation)
    {
        if (generation != m_hitGeneration)
        {
            RetirePassInfo(info);
            return false;
        }

        RetirePassInfo(m_passInfo);
        m_passInfo = info;
        m_hitSet = set;
        UpdateShapeSlots();
        m_hitGeneration++;
        m_pathSamples = 0;
        UpdateDescriptorSets();
        return true;
    }

    bool RayTracingPass::RetargetHitSet(const OpenPBRHitSet &set)
    {
        if (set.groups != m_hitSet.groups)
            return false;

        m_hitSet = set;
        UpdateShapeSlots();
        m_hitGeneration++;
        m_pathSamples = 0;
        UpdateDescriptorSets();
        return true;
    }

    void RayTracingPass::CreateUniforms(CommandBuffer *cmd)
    {
        for (auto &uniform : m_uniforms)
        {
            uniform = Buffer::Create({
                .size = RHII.AlignUniform(sizeof(RayTracingPassUBO)),
                .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = "RayTracing_uniform_buffer",
            });
            uniform->Map();
            uniform->Zero();
            uniform->Flush();
            uniform->Unmap();
        }

        if (!m_probeTracing)
        {
            m_giFallbackUniform = Buffer::Create({.size = RHII.AlignUniform(GlobalIlluminationPass::kUniformBytes), .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER, .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU, .name = "GI_DisabledUniform"});
            m_giFallbackUniform->Map();
            m_giFallbackUniform->Zero();
            m_giFallbackUniform->Flush();
            m_giFallbackUniform->Unmap();
        }
        UpdateDescriptorSets();
    }

    // ReflectionPass in raster and Hybrid shadows the sun from ShadowPass's maps (RTCommon RT_MappedSunShadow), as the
    // lit frame does; empty when it cannot (Full RT, shadows off or not drawn), so the hits trace instead.
    std::vector<ImageView *> RayTracingPass::MappedShadowViews()
    {
        const auto &gSettings = Settings::Get<SceneSettings>();
        ShadowPass *shadows = GetGlobalComponent<ShadowPass>();
        const bool live = shadows &&
                          gSettings.shadows &&
                          !SceneUsesVirtualShadowMaps() &&
                          SceneSettingsActive() &&
                          shadows->HasLiveResources();
        if (!live || IsFullRayTracing(gSettings.render_mode))
            return {};

        std::vector<ImageView *> views = shadows->GetTextureViews();
        views.resize(std::min<size_t>(gSettings.num_cascades, 4)); // the depth maps; the tint maps follow them
        return views;
    }

    RayTracingPass::FrameBindings RayTracingPass::CurrentFrameBindings(Scene &scene, uint32_t frame)
    {
        const Buffer *skinning = scene.GetOpenPBRSkinningBinding(frame);
        const Buffer *meshInfo = scene.GetMeshInfoBuffer();

        FrameBindings bindings;
        bindings.lightStorage = scene.GetLightStorage(frame);
        bindings.skinningId = skinning ? skinning->GetUniqueId() : 0;
        bindings.meshInfoId = meshInfo ? meshInfo->GetUniqueId() : 0;
        return bindings;
    }

    bool RayTracingPass::SceneSetReady(Scene &scene, Descriptor *set0, uint32_t frame) const
    {
        const bool buffersMissing = (set0->HasBinding(2) && !scene.GetUniforms(frame)) ||
                                    (set0->HasBinding(3) && !scene.GetMeshConstants()) ||
                                    (set0->HasBinding(5) && !scene.GetOpenPBRSkinningBinding(frame)) ||
                                    (set0->HasBinding(6) && !scene.GetBuffer()) ||
                                    (set0->HasBinding(7) && !scene.GetMeshInfoBuffer()) ||
                                    (set0->HasBinding(11) && !scene.GetMaterialTable());
        if (buffersMissing)
            return false;

        if (m_probeTracing || !set0->HasBinding(10))
            return true;

        Image *depth = RequireActiveSceneRendererHost().GetDepthStencilRT();
        return depth && depth->GetSRV();
    }

    // All raytracing shaders share this layout, except probe raygen omits binding 10.
    void RayTracingPass::WriteSceneSet(Scene &scene, Descriptor *set0, uint32_t frame)
    {
        SceneRendererHost &host = RequireActiveSceneRendererHost();
        set0->SetAccelerationStructure(0, scene.GetTLAS());
        if (set0->HasBinding(1))
            set0->SetImageView(1, m_display->GetUAV(0));
        if (set0->HasBinding(2))
            set0->SetBuffer(2, scene.GetUniforms(frame));
        if (set0->HasBinding(3))
            set0->SetBuffer(3, scene.GetMeshConstants());
        set0->SetSampler(4, m_display->GetSampler());
        if (set0->HasBinding(5))
            set0->SetBuffer(5, scene.GetOpenPBRSkinningBinding(frame));
        if (set0->HasBinding(6))
            set0->SetBuffer(6, scene.GetBuffer());
        if (set0->HasBinding(7))
            set0->SetBuffer(7, scene.GetMeshInfoBuffer());
        set0->SetImageView(8, host.GetSkyBox().GetCubeMap()->GetSRV());
        if (set0->HasBinding(9))
            set0->SetImageView(9, host.GetIBL_LUT()->GetSRV());
        if (!m_probeTracing && set0->HasBinding(10))
            set0->SetImageView(10, host.GetDepthStencilRT()->GetSRV());
        if (set0->HasBinding(11))
            set0->SetBuffer(11, scene.GetMaterialTable());
        set0->SetImageViews(12, scene.GetImageViews());
        set0->Update();
    }

    // Placeholders fill the bindings while the maps are not live (cb_shadowMaps 0 keeps the hits from sampling them).
    bool RayTracingPass::FindHitShadowMaps(Descriptor *set1, HitShadowMaps &maps) const
    {
        Image *placeholder = RequireActiveSceneRendererHost().GetIBL_LUT();
        maps.live = MappedShadowViews();
        maps.bound.assign(4, placeholder->GetSRV());
        for (size_t c = 0; c < maps.bound.size() && !maps.live.empty(); ++c)
            maps.bound[c] = maps.live[std::min(c, maps.live.size() - 1)];

        ShadowPass *shadows = GetGlobalComponent<ShadowPass>();
        maps.sampler = maps.live.empty() ? placeholder->GetSampler() : shadows->GetSampler();

        const bool missingView = std::ranges::find(maps.bound, nullptr) != maps.bound.end();
        return !(set1->HasBinding(10) && missingView) && !(set1->HasBinding(11) && !maps.sampler);
    }

    // The MaterialX hit groups' bindings (MaterialHitHead.slang) are in the layout only if a module hit reads them.
    bool RayTracingPass::LightingSetReady(Scene &scene, Descriptor *set1, uint32_t frame, HitShadowMaps &shadowMaps) const
    {
        const bool lightsMissing = (set1->HasBinding(0) && !scene.GetLightUniform(frame)) ||
                                   (set1->HasBinding(2) && !scene.GetLightStorage(frame));
        const bool depthMissing = set1->HasBinding(3) && (!m_rtDepth || !m_rtDepth->GetUAV(0));
        const bool modulesMissing = (set1->HasBinding(4) && !scene.GetMaterialByteBuffer()) ||
                                    (set1->HasBinding(15) && scene.GetOpenPBRSamplers().empty()) ||
                                    (set1->HasBinding(9) && !m_shapeSlots);
        if (lightsMissing || depthMissing || modulesMissing)
            return false;

        const bool readsShadowMaps = set1->HasBinding(10) || set1->HasBinding(11);
        if (readsShadowMaps && !FindHitShadowMaps(set1, shadowMaps))
            return false;

        const SkyBox &sky = RequireActiveSceneRendererHost().GetSkyBox();
        Image *radiance = sky.GetOpenPBRRadiance();
        Image *irradiance = sky.GetOpenPBRIrradiance();
        const bool skyMissing = (set1->HasBinding(5) && (!radiance || !radiance->GetSampler())) ||
                                (set1->HasBinding(7) && (!radiance || !radiance->GetSRV())) ||
                                (set1->HasBinding(8) && (!irradiance || !irradiance->GetSRV()));
        return !skyMissing;
    }

    void RayTracingPass::WriteLightingSet(Scene &scene, Descriptor *set1, uint32_t frame, const HitShadowMaps &shadowMaps)
    {
        if (set1->HasBinding(0))
            set1->SetBuffer(0, scene.GetLightUniform(frame));
        set1->SetBuffer(1, m_uniforms[frame]);
        if (set1->HasBinding(2))
            set1->SetBuffer(2, scene.GetLightStorage(frame));

        if (set1->HasBinding(3))
            set1->SetImageView(3, m_rtDepth->GetUAV(0));

        if (m_pathHistory)
            set1->SetImageView(16, m_pathHistory->GetUAV(0));

        if (m_liveResolve)
        {
            for (uint32_t guide = 0; guide < 3; ++guide)
                set1->SetImageView(17 + guide, m_guides[guide]->GetUAV(0));
        }

        if (set1->HasBinding(14))
            set1->SetImageView(14, m_primaryVelocity->GetUAV(0));

        const SkyBox &sky = RequireActiveSceneRendererHost().GetSkyBox();
        m_boundMaterialBytes = scene.GetMaterialByteBuffer();
        m_boundEnvRadiance = sky.GetOpenPBRRadiance();
        if (set1->HasBinding(4))
            set1->SetBuffer(4, m_boundMaterialBytes);

        if (set1->HasBinding(15))
            set1->SetSamplers(15, scene.GetOpenPBRSamplers());

        if (set1->HasBinding(9))
            set1->SetBuffer(9, m_shapeSlots);

        if (set1->HasBinding(10) || set1->HasBinding(11))
            m_boundShadowViews = shadowMaps.live;
        if (set1->HasBinding(10))
            set1->SetImageViews(10, shadowMaps.bound, {});
        if (set1->HasBinding(11))
            set1->SetSampler(11, shadowMaps.sampler);

        if (set1->HasBinding(5))
            set1->SetSampler(5, m_boundEnvRadiance->GetSampler());
        if (set1->HasBinding(7))
            set1->SetImageView(7, m_boundEnvRadiance->GetSRV());
        if (set1->HasBinding(8))
            set1->SetImageView(8, sky.GetOpenPBRIrradiance()->GetSRV());

        set1->Update();
    }

    // Without a GI pass the probe bindings hold placeholders and `uniform` says there are no probes.
    void RayTracingPass::WriteProbeSet(Descriptor *set2, Buffer *uniform, const GlobalIlluminationPass *gi)
    {
        Image *placeholder = RequireActiveSceneRendererHost().GetIBL_LUT();
        set2->SetBuffer(0, uniform);
        set2->SetImageView(1, gi ? gi->GetIrradianceHistory()->GetSRV() : placeholder->GetSRV());
        set2->SetImageView(2, gi ? gi->GetDistanceHistory()->GetSRV() : placeholder->GetSRV());
        set2->SetSampler(3, placeholder->GetSampler());
        set2->Update();
    }

    void RayTracingPass::UpdateDescriptorSets()
    {
        if (m_descriptorFrame == UINT32_MAX)
            m_staleDescriptorFrames = ~0u;

        // A released pass can receive scene refreshes after its borrowed viewport has been replaced.
        if (m_uniforms.empty())
            return;

        Scene *scenePtr = GetActiveScene();
        if (!scenePtr ||
            !scenePtr->GetTLAS() ||
            !m_passInfo ||
            !m_display ||
            !m_display->GetUAV(0) ||
            !m_display->GetSampler())
        {
            return;
        }

        Scene &scene = *scenePtr;
        auto *rs = &RequireActiveSceneRendererHost();
        auto *skybox = rs->GetSkyBox().GetCubeMap();
        auto *ibl_brdf_lut = rs->GetIBL_LUT();
        if (!skybox || !skybox->GetSRV() || !ibl_brdf_lut || !ibl_brdf_lut->GetSRV() || !ibl_brdf_lut->GetSampler())
            return;

        if (!PrepareDerivedDescriptorUpdate())
            return;

        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
        {
            if (!UpdatesFrame(i) || i >= m_uniforms.size() || !m_uniforms[i])
                continue;

            auto &descriptors = m_passInfo->GetDescriptors(i);
            if (descriptors.empty() || !descriptors[0])
                continue;

            if (descriptors.size() > 1 && !descriptors[1])
                continue;

            if (!m_probeTracing && descriptors.size() > 2 && (!descriptors[2] || !m_giFallbackUniform))
                continue;

            Descriptor *set0 = descriptors[0];
            Descriptor *set1 = descriptors.size() > 1 ? descriptors[1] : nullptr;
            Descriptor *set2 = (!m_probeTracing && descriptors.size() > 2) ? descriptors[2] : nullptr;

            // Validate every required reflected binding before writing descriptors or clearing the stale bit.
            HitShadowMaps shadowMaps;
            if (!SceneSetReady(scene, set0, i) || (set1 && !LightingSetReady(scene, set1, i, shadowMaps)))
                continue;

            WriteSceneSet(scene, set0, i);
            if (set1)
                WriteLightingSet(scene, set1, i, shadowMaps);

            if (set2)
                WriteProbeSet(set2, m_giFallbackUniform, nullptr);

            if (!UpdateDerivedDescriptorSets(i))
                continue;

            m_frameBindings.resize(RHII.GetFrameSlotCount());
            m_frameBindings[i] = CurrentFrameBindings(scene, i);
            m_staleDescriptorFrames &= ~(1u << i);
        }
    }

    void RayTracingPass::RebindDescriptorSets()
    {
        m_staleDescriptorFrames = ~0u;
    }

    void RayTracingPass::RebindStaleFrame()
    {
        const uint32_t frame = RHII.GetFrameIndex();
        if ((m_staleDescriptorFrames & (1u << frame)) == 0u)
            return;

        struct DescriptorFrameGuard
        {
            uint32_t &descriptorFrame;

            ~DescriptorFrameGuard()
            {
                descriptorFrame = UINT32_MAX;
            }
        } guard{m_descriptorFrame};

        m_descriptorFrame = frame;
        UpdateDescriptorSets();
    }

    // Bound views that no longer match (shadows toggled, maps rebuilt) trace until the sets are rewritten.
    void RayTracingPass::SetShadowMapUniforms(RayTracingPassUBO &ubo, const std::vector<ImageView *> &shadowViews) const
    {
        ubo.shadowMaps = !shadowViews.empty() && shadowViews == m_boundShadowViews ? 1u : 0u;
        if (!ubo.shadowMaps)
            return;

        const auto &gSettings = Settings::Get<SceneSettings>();
        const Camera *camera = GetActiveScene()->GetActiveCamera();
        ShadowPass &shadows = *GetGlobalComponent<ShadowPass>();
        ubo.camForward = vec4(camera->GetFront(), 0.0f);
        ubo.shadowParams = vec4(gSettings.shadow_normal_bias,
                                gSettings.shadow_filter_radius,
                                1.0f / static_cast<float>(gSettings.shadow_map_size),
                                static_cast<float>(shadowViews.size()));
        for (uint32_t c = 0; c < shadowViews.size(); ++c)
        {
            ubo.cascadeViewZ[c] = shadows.GetCascadeViewZ(c);
            ubo.cascadeTexel[c] = shadows.GetCascadeTexelSizeWorld(c);
            ubo.shadowCascades[c] = shadows.GetCascadeMatrix(c);
        }
    }

    void RayTracingPass::SetLensUniform(RayTracingPassUBO &ubo) const
    {
        const Camera *camera = GetActiveScene()->GetActiveCamera();
        if (!ActivePostProcessProfile().dof || camera->IsOrthographic())
            return;

        const float sensorHeight = camera->GetSensorHeight() * 0.001f;
        const float focalLength = 0.5f * sensorHeight / std::tan(0.5f * camera->Fovy());
        const float blend = std::clamp(ActivePostProcessBlend().dof, 0.0f, 1.0f);
        const float radius = blend * focalLength / (2.0f * camera->GetFStop());
        if (radius > 0.0f && std::isfinite(radius))
            ubo.lens = vec4(radius, camera->GetFocusDistance(), 0.0f, 0.0f);
    }

    // Set 2 follows the GI pass's buffers, which that pass creates and releases on its own.
    void RayTracingPass::BindProbeVolume(uint32_t frame)
    {
        const auto &sets = m_passInfo->GetDescriptors(frame);
        if (sets.size() <= 2 || !sets[2] || !RequireActiveSceneRendererHost().GetIBL_LUT())
            return;

        auto *gi = GetGlobalComponent<GlobalIlluminationPass>();
        const bool activeGI = !m_pathHistory &&
                              Settings::Get<SceneSettings>().global_illumination &&
                              gi &&
                              gi->GetProbeUniform(frame) &&
                              gi->GetIrradianceHistory() &&
                              gi->GetDistanceHistory();
        Buffer *uniform = activeGI ? gi->GetProbeUniform(frame) : m_giFallbackUniform;
        if (!uniform)
            return;

        const auto &bound = sets[2]->GetBoundResources();
        const bool alreadyBound = std::ranges::any_of(bound, [uniform](const auto &info)
                                                      { return info.binding == 0 && !info.buffers.empty() && info.buffers[0] == uniform; });
        if (!alreadyBound)
            WriteProbeSet(sets[2], uniform, activeGI ? gi : nullptr);
    }

    void RayTracingPass::Update()
    {
        Camera *camera = GetActiveScene()->GetActiveCamera();
        auto &gSettings = Settings::Get<SceneSettings>();
        auto &pp = ActivePostProcessProfile();

        RayTracingPassUBO ubo{};
        ubo.invViewProj = camera->GetInvViewProjection();
        ubo.invView = camera->GetInvView();
        ubo.invProj = camera->GetInvProjection();
        ubo.camPos = vec4(camera->GetPosition(), m_reflections ? m_reflectionMaxDistance : camera->GetNearPlane());
        ubo.shadows = gSettings.shadows ? 1 : 0;
        ubo.use_Disney_PBR = gSettings.use_Disney_PBR ? 1 : 0;
        // Scale by the per-effect volume blend factor (matches LightPass) so a trigger zone fades IBL
        // in/out smoothly instead of snapping when its IBL toggle flips.
        ubo.ibl_intensity = pp.IBL_intensity * std::clamp(ActivePostProcessBlend().IBL, 0.0f, 1.0f);
        ubo.IBL = pp.IBL ? 1 : 0;
        ubo.renderMode = m_probeTracing ? 2u : static_cast<uint32_t>(gSettings.render_mode);
        if (m_liveResolve || (m_primaryVelocity && gSettings.render_mode == RenderMode::RayTracing))
        {
            ubo.primaryMotion = 1;
            ubo.jitterDelta = camera->GetProjJitter() - camera->GetPrevProjJitter();
        }

        if (m_probeTracing && !pp.IBL)
            ubo.ibl_intensity = 0.f;
        ubo.orthographicCamera = camera->IsOrthographic() ? 1u : 0u;
        ubo.linear_color = SceneUsesLinearColor() ? 1u : 0u;
        ubo.env_samples = static_cast<uint32_t>(EffectiveOpenPBREnvSamples(gSettings));

        const float sunDiameter = std::isfinite(gSettings.sun_angular_diameter)
                                      ? std::clamp(gSettings.sun_angular_diameter, 0.f, 30.f)
                                      : 0.53f;
        ubo.sunTanHalfAngle = std::tan(glm::radians(sunDiameter) * 0.5f);
        ubo.physicalFalloff = gSettings.physical_point_falloff ? 1u : 0u;

        const std::vector<ImageView *> shadowViews = m_reflections ? MappedShadowViews() : std::vector<ImageView *>{};
        SetShadowMapUniforms(ubo, shadowViews);
        if (m_pathHistory)
        {
            SetLensUniform(ubo);
            UpdatePathHistory(*GetActiveScene(), ubo);
        }

        ubo.frame = RHII.GetFrameCounter();

        BufferRange range{};
        range.data = &ubo;
        range.size = sizeof(ubo);
        range.offset = 0;
        m_uniforms[RHII.GetFrameIndex()]->Copy(1, &range, false);

        Scene &scene = *GetActiveScene();

        // Check if geometry changed (new model loaded) or TLAS changed
        AccelerationStructure *tlas = scene.GetTLAS();
        uint64_t geoVersion = scene.GetGeometryVersion();
        bool tlasChanged = tlas && m_tlas != tlas;
        bool geoChanged = geoVersion != m_lastGeometryVersion;
        const uint32_t frame = RHII.GetFrameIndex();
        const FrameBindings current = CurrentFrameBindings(scene, frame);
        const bool frameBound = frame < m_frameBindings.size();
        if (!frameBound ||
            m_frameBindings[frame].skinningId != current.skinningId ||
            m_frameBindings[frame].meshInfoId != current.meshInfoId)
        {
            m_staleDescriptorFrames |= 1u << frame;
        }

        if (!tlasChanged && frameBound && m_frameBindings[frame].lightStorage != current.lightStorage)
        {
            RebindDescriptorSets(); // the enabled lights outgrew this frame's buffer
        }
        else if (!tlasChanged && m_reflections && shadowViews != m_boundShadowViews)
            RebindDescriptorSets(); // the shadow maps came, went or were rebuilt

        // Every set, for all frames: a geometry change can come with a texture-table resize, which leaves set 0 empty.
        if (tlasChanged || geoChanged)
        {
            RebindDescriptorSets();
            m_tlas = tlas;
            m_lastGeometryVersion = geoVersion;
        }

        const bool hitBindingsMoved = !m_hitSet.modules.empty() &&
                                      (m_boundMaterialBytes != scene.GetMaterialByteBuffer() ||
                                       m_boundEnvRadiance != RequireActiveSceneRendererHost().GetSkyBox().GetOpenPBRRadiance());
        if (hitBindingsMoved)
            RebindDescriptorSets();

        RebindStaleFrame();
        if (m_liveResolve)
            UpdateLiveResolve();

        if (!m_probeTracing && (m_staleDescriptorFrames & (1u << frame)) == 0u)
            BindProbeVolume(frame);
    }

    void RayTracingPass::DeclareSkinningInput(RGBuilder &builder)
    {
        if (Scene *scene = GetActiveScene())
            builder.ReadBuffer(scene->GetOpenPBRSkinningBuffer(RHII.GetFrameIndex()));
    }

    // No m_scene guard: RenderGraph::Compile runs while m_scene is null (it is set only for recording),
    // and the pass is enabled only while the scene has a TLAS anyway.
    void RayTracingPass::DeclareInputs(RGBuilder &builder)
    {
        const auto &gSettings = Settings::Get<SceneSettings>();
        DeclareSkinningInput(builder);

        if (m_liveResolve)
            builder.WriteCompute(m_display);
        else
            builder.WriteRayTracing(m_display);

        builder.WriteRayTracing(m_rtDepth);

        if (m_liveResolve)
        {
            builder.WriteRayTracing(m_pathHistory);
            for (Image *guide : m_guides)
                builder.WriteRayTracing(guide);
        }
        else if (m_pathHistory)
        {
            builder.Barrier(m_pathHistory, PE_IMAGE_LAYOUT_GENERAL,
                            PE_STAGE_RAY_TRACING_SHADER_KHR,
                            PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE);
        }

        // Hybrid binds the same pipeline, so its UAV must also be in GENERAL, but only full RT stores to it.
        if (m_primaryVelocity && !m_pathHistory)
            builder.WriteRayTracing(m_primaryVelocity);

        // Only hybrid clamps rays by raster depth; full RT may run no depth pass at all.
        if (!IsFullRayTracing(gSettings.render_mode))
            builder.ReadRayTracing(RequireActiveSceneRendererHost().GetDepthStencilRT());

        auto *gi = GetGlobalComponent<GlobalIlluminationPass>();
        const bool useGI = !m_probeTracing && !m_pathHistory && gSettings.global_illumination;
        if (useGI && gi && gi->GetIrradianceHistory())
        {
            builder.ReadRayTracing(gi->GetIrradianceHistory());
            builder.ReadRayTracing(gi->GetDistanceHistory());
        }
    }

    void RayTracingPass::DeclareOutputs(RGBuilder &builder)
    {
        builder.OutputCustom(m_display, PE_IMAGE_LAYOUT_GENERAL,
                             m_liveResolve ? PE_STAGE_COMPUTE_SHADER : PE_STAGE_RAY_TRACING_SHADER_KHR,
                             PE_ACCESS_SHADER_WRITE);
        if (m_primaryVelocity && !m_pathHistory)
        {
            builder.OutputCustom(m_primaryVelocity, PE_IMAGE_LAYOUT_GENERAL,
                                 PE_STAGE_RAY_TRACING_SHADER_KHR,
                                 PE_ACCESS_SHADER_WRITE);
        }

        if (m_liveResolve)
        {
            for (Image *image : {m_pathHistory, m_guides[0], m_guides[1], m_guides[2]})
            {
                builder.OutputCustom(image, PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                     PE_STAGE_COMPUTE_SHADER, PE_ACCESS_SHADER_SAMPLED_READ);
            }
        }
        else if (m_pathHistory)
        {
            builder.OutputCustom(m_pathHistory, PE_IMAGE_LAYOUT_GENERAL,
                                 PE_STAGE_RAY_TRACING_SHADER_KHR,
                                 PE_ACCESS_SHADER_STORAGE_WRITE);
        }

        builder.OutputCustom(m_rtDepth, PE_IMAGE_LAYOUT_GENERAL,
                             PE_STAGE_RAY_TRACING_SHADER_KHR,
                             PE_ACCESS_SHADER_WRITE);
    }

    void RayTracingPass::UpdateLiveResolve()
    {
        const uint32_t frame = RHII.GetFrameIndex();
        const auto &trace = m_passInfo->GetDescriptors(frame);
        const auto &sets = m_liveResolve->GetDescriptors(frame);
        if (trace.size() < 2 || !trace[1] || sets.empty() || !sets[0])
        {
            m_staleDescriptorFrames |= 1u << RHII.GetFrameIndex();
            return;
        }

        auto *set = sets[0];
        const uint32_t prev = m_nextHistory ^ 1u;
        auto *lighting = trace[1];
        if (lighting->HasBinding(20))
            lighting->SetImageView(20, m_reservoirs[prev]->GetSRV());
        if (lighting->HasBinding(21))
            lighting->SetImageView(21, m_reservoirs[m_nextHistory]->GetUAV(0));
        if (lighting->HasBinding(22))
            lighting->SetImageView(22, m_geometry[prev]->GetSRV());
        lighting->Update();

        set->SetImageView(0, m_pathHistory->GetSRV());
        for (uint32_t guide = 0; guide < 3; ++guide)
            set->SetImageView(1 + guide, m_guides[guide]->GetSRV());

        set->SetImageView(4, m_colors[prev]->GetSRV());
        set->SetImageView(5, m_geometry[prev]->GetSRV());
        set->SetImageView(6, m_colors[m_nextHistory]->GetUAV(0));
        set->SetImageView(7, m_geometry[m_nextHistory]->GetUAV(0));
        set->SetImageView(8, m_display->GetUAV(0));
        set->Update();
    }

    void RayTracingPass::ResolveLivePath(CommandBuffer *cmd)
    {
        // Private histories alternate only after a dispatch, independently of frame slots and sample resets.
        const uint32_t prev = m_nextHistory ^ 1u;
        for (Image *image : {m_pathHistory, m_guides[0], m_guides[1], m_guides[2], m_colors[prev]})
        {
            cmd->ImageBarrier({.image = image,
                               .layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               .stageFlags = PE_STAGE_COMPUTE_SHADER,
                               .accessMask = PE_ACCESS_SHADER_SAMPLED_READ});
        }

        for (Image *image : {m_colors[m_nextHistory], m_geometry[m_nextHistory]})
        {
            cmd->ImageBarrier({.image = image,
                               .layout = PE_IMAGE_LAYOUT_GENERAL,
                               .stageFlags = PE_STAGE_COMPUTE_SHADER,
                               .accessMask = PE_ACCESS_SHADER_STORAGE_WRITE});
        }

        struct Constants
        {
            uint32_t historyValid;
            uint32_t linearColor;
        };

        cmd->BindPipeline(*m_liveResolve);
        Constants constants{m_pathSamples ? 1u : 0u, m_linearColor};
        cmd->SetConstants(constants);
        cmd->PushConstants();
        cmd->Dispatch((m_display->GetWidth() + 7) / 8, (m_display->GetHeight() + 7) / 8, 1);
        m_nextHistory = prev;
    }

    void RayTracingPass::BarrierSceneBuffers(CommandBuffer *cmd, uint32_t frame)
    {
        Scene &scene = *GetActiveScene();
        std::vector<BufferBarrierInfo> readBarriers;
        Buffer *skinning = scene.GetOpenPBRSkinningBuffer(frame);
        readBarriers.reserve(skinning ? 9 : 8);
        auto addReadBarrier = [&](Buffer *buffer, PeAccessFlags accessMask)
        {
            if (!buffer)
                return;

            BufferBarrierInfo barrier{};
            barrier.buffer = buffer;
            barrier.stageMask = PE_STAGE_RAY_TRACING_SHADER_KHR;
            barrier.accessMask = accessMask;
            readBarriers.push_back(barrier);
        };

        addReadBarrier(scene.GetUniforms(frame), PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ);
        addReadBarrier(scene.GetMeshConstants(), PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ);
        addReadBarrier(skinning, PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ);
        addReadBarrier(scene.GetBuffer(), PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ);
        addReadBarrier(scene.GetMeshInfoBuffer(), PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ);
        addReadBarrier(scene.GetMaterialTable(), PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ);
        addReadBarrier(scene.GetLightUniform(frame), PE_ACCESS_UNIFORM_READ);
        addReadBarrier(m_uniforms[frame], PE_ACCESS_UNIFORM_READ);
        addReadBarrier(scene.GetLightStorage(frame), PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ);
        cmd->BufferBarriers(readBarriers);
    }

    // The previous dispatch wrote these private histories, not a pass in this graph.
    void RayTracingPass::BarrierLiveHistory(CommandBuffer *cmd)
    {
        const uint32_t prev = m_nextHistory ^ 1u;
        cmd->ImageBarrier({.image = m_geometry[prev],
                           .layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           .stageFlags = PE_STAGE_RAY_TRACING_SHADER_KHR | PE_STAGE_COMPUTE_SHADER,
                           .accessMask = PE_ACCESS_SHADER_SAMPLED_READ});
        cmd->ImageBarrier({.image = m_reservoirs[prev],
                           .layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           .stageFlags = PE_STAGE_RAY_TRACING_SHADER_KHR,
                           .accessMask = PE_ACCESS_SHADER_SAMPLED_READ});
        cmd->ImageBarrier({.image = m_reservoirs[m_nextHistory],
                           .layout = PE_IMAGE_LAYOUT_GENERAL,
                           .stageFlags = PE_STAGE_RAY_TRACING_SHADER_KHR,
                           .accessMask = PE_ACCESS_SHADER_STORAGE_WRITE});
    }

    void RayTracingPass::ExecutePass(CommandBuffer *cmd)
    {
        if (!m_scene)
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        if ((m_staleDescriptorFrames & (1u << frame)) != 0u)
        {
            m_scene = nullptr;
            return;
        }

        if (!m_scene->GetTLAS())
        {
            m_scene = nullptr;
            return;
        }

        // Update TLAS if any transform changed
        m_scene->UpdateTLASTransformations(cmd);

        // A mask or instance refit can first become visible here, after the frame uniform upload.
        if (m_pathHistory && !m_liveResolve && m_pathInputs.gi != m_scene->GetGiInputVersion())
        {
            m_pathInputs.gi = m_scene->GetGiInputVersion();
            if (m_pathSamples)
            {
                m_pathSamples = 0;
                BufferRange reset{&m_pathSamples, sizeof(m_pathSamples), offsetof(RayTracingPassUBO, pathSample)};
                m_uniforms[frame]->Copy(1, &reset, false);
            }
        }

        // A hybrid miss leaves raster colour untouched. Check the actual mask after any visibility refit.
        if (!m_probeTracing && Settings::Get<SceneSettings>().render_mode == RenderMode::Hybrid &&
            !m_scene->HasHybridInstances())
        {
            m_scene = nullptr;
            return;
        }

        cmd->BeginDebugRegion("RayTracingPass");
        cmd->BindPipeline(*m_passInfo);
        BarrierSceneBuffers(cmd, frame);

        if (m_liveResolve)
            BarrierLiveHistory(cmd);

        const uint32_t width = m_traceWidth ? m_traceWidth : m_display->GetWidth();
        const uint32_t height = m_traceHeight ? m_traceHeight : m_display->GetHeight();
        cmd->TraceRays(width, height, 1);
        if (m_liveResolve)
            ResolveLivePath(cmd);

        if (m_pathHistory)
        {
            m_pathFrame = RequireActiveSceneRendererHost().GetRenderedFrames() + 1; // this frame's number
            ++m_pathSamples;
        }

        cmd->EndDebugRegion();

        m_scene = nullptr;
    }

    void RayTracingPass::Resize(uint32_t width, uint32_t height)
    {
        const bool wasPath = m_pathHistory != nullptr;
        const bool wasLive = m_liveResolve != nullptr;
        ReleasePathHistory();
        const ::PeFormat previousFormat = m_velocityFormat;
        Init();
        const bool modeChanged = wasPath != (m_pathHistory != nullptr) || wasLive != (m_liveResolve != nullptr);
        if (previousFormat != m_velocityFormat || modeChanged)
        {
            RetirePassInfo(m_passInfo);
            m_passInfo = std::make_shared<PassInfo>();
            BuildTracePipeline();
        }

        BuildLiveResolve();
        UpdateDescriptorSets();
    }

    void RayTracingPass::Destroy()
    {
        for (auto &uniform : m_uniforms)
            Buffer::Destroy(uniform);
        m_uniforms.clear();
        Buffer::Destroy(m_giFallbackUniform);
        m_giFallbackUniform = nullptr;

        // Only this pass creates the target (the probe passes deriving from it null m_rtDepth in their Init).
        SceneRendererHost *rs = GetActiveSceneRendererHost();
        if (m_rtDepth && rs)
            rs->DestroyRenderTarget("rtDepth");

        ReleasePathHistory();
        m_primaryVelocity = nullptr;
        m_rtDepth = nullptr;

        // A released pass re-initializes legacy-only; SceneRendererCore::SyncRTHitModules builds the groups back.
        m_hitSet = {};
        Buffer::Destroy(m_shapeSlots);
        m_shapeSlots = nullptr;
        m_hitGeneration++;
        m_boundMaterialBytes = nullptr;
        m_boundEnvRadiance = nullptr;
        m_staleDescriptorFrames = ~0u;
    }

} // namespace pe
