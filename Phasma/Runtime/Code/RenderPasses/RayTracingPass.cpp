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
                                ::PeFormat velocityFormat,
                                const OpenPBRHitSet &set)
        {
            TraceDesc desc;
            if (velocityFormat == PE_FORMAT_R16G16_SFLOAT)
                desc.defines.push_back({"RT_MOTION", "1"});
            else if (velocityFormat == PE_FORMAT_R16G16B16A16_SFLOAT)
                desc.defines.push_back({"RT_MOTION", "2"});
            else if (velocityFormat == PE_FORMAT_R32G32B32A32_SFLOAT)
                desc.defines.push_back({"RT_MOTION", "3"});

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

            if (screenProbes)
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
        m_uniforms.resize(RHII.GetFrameSlotCount());
        m_staleDescriptorFrames = ~0u;
    }

    void RayTracingPass::UpdatePassInfo()
    {
        BuildTracePipeline();
    }

    void RayTracingPass::BuildTracePipeline()
    {
        m_hitGeneration++;
        const bool hdr = m_display->GetFormat() == PE_FORMAT_R16G16B16A16_SFLOAT;
        const TraceDesc desc = MakeTraceDesc(
            hdr, m_probeTracing, m_screenProbes, m_reflections, m_velocityFormat, m_hitSet);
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
        return [desc = MakeTraceDesc(hdr, m_probeTracing, m_screenProbes, m_reflections, m_velocityFormat, set)]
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
        if (!live || gSettings.render_mode == RenderMode::RayTracing)
            return {};

        std::vector<ImageView *> views = shadows->GetTextureViews();
        views.resize(std::min<size_t>(gSettings.num_cascades, 4)); // the depth maps; the tint maps follow them
        return views;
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

        const SkyBox &sky = rs->GetSkyBox();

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
            Buffer *sceneUniform = scene.GetUniforms(i);
            Buffer *meshConstants = scene.GetMeshConstants();
            Buffer *skinning = scene.GetOpenPBRSkinningBinding(i);
            Buffer *geometryBuffer = scene.GetBuffer();
            Buffer *meshInfoBuffer = scene.GetMeshInfoBuffer();
            Buffer *materialTable = scene.GetMaterialTable();
            const bool set0BuffersMissing = (set0->HasBinding(2) && !sceneUniform) ||
                                            (set0->HasBinding(3) && !meshConstants) ||
                                            (set0->HasBinding(5) && !skinning) ||
                                            (set0->HasBinding(6) && !geometryBuffer) ||
                                            (set0->HasBinding(7) && !meshInfoBuffer) ||
                                            (set0->HasBinding(11) && !materialTable);
            if (set0BuffersMissing)
                continue;

            Image *depthRT = rs->GetDepthStencilRT();
            const bool needsDepthRT = !m_probeTracing && set0->HasBinding(10);
            if (needsDepthRT && (!depthRT || !depthRT->GetSRV()))
                continue;

            Buffer *lightUniform = nullptr;
            Buffer *lightStorage = nullptr;
            Buffer *materialBytes = nullptr;
            Image *envRadiance = nullptr;
            Image *envIrradiance = nullptr;
            std::vector<ImageView *> shadowViews;
            std::vector<ImageView *> boundShadowViews;
            Sampler *shadowSampler = nullptr;
            const auto &openpbrSamplers = scene.GetOpenPBRSamplers();
            bool needsRtDepth = false;
            bool needsShadowMaps = false;
            bool needsShadowSampler = false;
            bool needsEnvSampler = false;
            bool needsEnvRadiance = false;
            bool needsEnvIrradiance = false;

            if (set1)
            {
                lightUniform = scene.GetLightUniform(i);
                lightStorage = scene.GetLightStorage(i);
                if ((set1->HasBinding(0) && !lightUniform) || (set1->HasBinding(2) && !lightStorage))
                    continue;

                needsRtDepth = set1->HasBinding(3);
                if (needsRtDepth && (!m_rtDepth || !m_rtDepth->GetUAV(0)))
                    continue;

                materialBytes = scene.GetMaterialByteBuffer();
                if (set1->HasBinding(4) && !materialBytes)
                    continue;

                if (set1->HasBinding(15) && openpbrSamplers.empty())
                    continue;

                if (set1->HasBinding(9) && !m_shapeSlots)
                    continue;

                needsShadowMaps = set1->HasBinding(10);
                needsShadowSampler = set1->HasBinding(11);
                if (needsShadowMaps || needsShadowSampler)
                {
                    shadowViews = MappedShadowViews();
                    if (needsShadowMaps)
                    {
                        boundShadowViews.assign(4, ibl_brdf_lut->GetSRV());
                        for (size_t c = 0; c < boundShadowViews.size() && !shadowViews.empty(); ++c)
                            boundShadowViews[c] = shadowViews[std::min(c, shadowViews.size() - 1)];

                        const bool validViews = std::all_of(boundShadowViews.begin(),
                                                            boundShadowViews.end(),
                                                            [](ImageView *view)
                                                            { return view != nullptr; });
                        if (!validViews)
                            continue;
                    }

                    if (needsShadowSampler)
                    {
                        ShadowPass *shadows = GetGlobalComponent<ShadowPass>();
                        shadowSampler = shadowViews.empty()
                                            ? ibl_brdf_lut->GetSampler()
                                            : (shadows ? shadows->GetSampler() : nullptr);
                        if (!shadowSampler)
                            continue;
                    }
                }

                envRadiance = sky.GetOpenPBRRadiance();
                envIrradiance = sky.GetOpenPBRIrradiance();
                needsEnvSampler = set1->HasBinding(5);
                needsEnvRadiance = set1->HasBinding(7);
                needsEnvIrradiance = set1->HasBinding(8);
                const bool missingOpenPBRSky = (needsEnvSampler && (!envRadiance || !envRadiance->GetSampler())) ||
                                               (needsEnvRadiance && (!envRadiance || !envRadiance->GetSRV())) ||
                                               (needsEnvIrradiance && (!envIrradiance || !envIrradiance->GetSRV()));
                if (missingOpenPBRSky)
                    continue;
            }

            // Set 0 (all raytracing shaders share the same descriptor set layout, except probe raygen omits binding 10)
            set0->SetAccelerationStructure(0, scene.GetTLAS());
            set0->SetImageView(1, m_display->GetUAV(0));
            if (set0->HasBinding(2))
                set0->SetBuffer(2, sceneUniform);
            if (set0->HasBinding(3))
                set0->SetBuffer(3, meshConstants);
            set0->SetSampler(4, m_display->GetSampler());
            if (set0->HasBinding(5))
                set0->SetBuffer(5, skinning);
            if (set0->HasBinding(6))
                set0->SetBuffer(6, geometryBuffer);
            if (set0->HasBinding(7))
                set0->SetBuffer(7, meshInfoBuffer);
            set0->SetImageView(8, skybox->GetSRV());
            set0->SetImageView(9, ibl_brdf_lut->GetSRV());
            if (needsDepthRT)
                set0->SetImageView(10, depthRT->GetSRV());
            if (set0->HasBinding(11))
                set0->SetBuffer(11, materialTable);
            set0->SetImageViews(12, scene.GetImageViews());
            set0->Update();

            // Set 1
            if (set1)
            {
                if (set1->HasBinding(0))
                    set1->SetBuffer(0, lightUniform);
                set1->SetBuffer(1, m_uniforms[i]);
                if (set1->HasBinding(2))
                    set1->SetBuffer(2, lightStorage);

                if (needsRtDepth)
                    set1->SetImageView(3, m_rtDepth->GetUAV(0));

                if (set1->HasBinding(14))
                    set1->SetImageView(14, m_primaryVelocity->GetUAV(0));

                // MaterialX hit groups (MaterialHitHead.slang): each binding is in the layout only if a module hit reads it.
                m_boundMaterialBytes = materialBytes;
                m_boundEnvRadiance = envRadiance;
                if (set1->HasBinding(4))
                    set1->SetBuffer(4, m_boundMaterialBytes);

                if (set1->HasBinding(15))
                    set1->SetSamplers(15, openpbrSamplers);

                if (set1->HasBinding(9))
                    set1->SetBuffer(9, m_shapeSlots);

                // Unused placeholders while the maps are not live (cb_shadowMaps 0 keeps the hits from sampling them).
                if (needsShadowMaps || needsShadowSampler)
                    m_boundShadowViews = shadowViews;
                if (needsShadowMaps)
                    set1->SetImageViews(10, boundShadowViews, {});
                if (needsShadowSampler)
                    set1->SetSampler(11, shadowSampler);

                if (needsEnvSampler)
                    set1->SetSampler(5, envRadiance->GetSampler());
                if (needsEnvRadiance)
                    set1->SetImageView(7, envRadiance->GetSRV());
                if (needsEnvIrradiance)
                    set1->SetImageView(8, envIrradiance->GetSRV());

                set1->Update();
            }

            if (set2)
            {
                set2->SetBuffer(0, m_giFallbackUniform);
                set2->SetImageView(1, ibl_brdf_lut->GetSRV());
                set2->SetImageView(2, ibl_brdf_lut->GetSRV());
                set2->SetSampler(3, ibl_brdf_lut->GetSampler());
                set2->Update();
            }

            if (!UpdateDerivedDescriptorSets(i))
                continue;

            m_frameBindings.resize(RHII.GetFrameSlotCount());
            m_frameBindings[i] = {lightStorage, skinning ? skinning->GetUniqueId() : 0,
                                  meshInfoBuffer ? meshInfoBuffer->GetUniqueId() : 0};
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
        if (m_primaryVelocity && gSettings.render_mode == RenderMode::RayTracing)
        {
            ubo.primaryMotion = 1;
            ubo.jitterDelta = camera->GetProjJitter() - camera->GetPrevProjJitter();
        }

        if (m_probeTracing && !pp.IBL)
            ubo.ibl_intensity = 0.f;
        ubo.orthographicCamera = camera->IsOrthographic() ? 1u : 0u;
        ubo.linear_color = SceneUsesLinearColor() ? 1u : 0u;
        ubo.env_samples = static_cast<uint32_t>(EffectiveOpenPBREnvSamples(gSettings));
        ubo.frame = static_cast<uint32_t>(RHII.GetFrameCounter());

        const float sunDiameter = std::isfinite(gSettings.sun_angular_diameter)
                                      ? std::clamp(gSettings.sun_angular_diameter, 0.f, 30.f)
                                      : 0.53f;
        ubo.sunTanHalfAngle = std::tan(glm::radians(sunDiameter) * 0.5f);
        ubo.physicalFalloff = gSettings.physical_point_falloff ? 1u : 0u;

        // Bound views that no longer match (shadows toggled, maps rebuilt) trace until the sets are rewritten below.
        const std::vector<ImageView *> shadowViews = m_reflections ? MappedShadowViews() : std::vector<ImageView *>{};
        ubo.shadowMaps = !shadowViews.empty() && shadowViews == m_boundShadowViews ? 1u : 0u;
        if (ubo.shadowMaps)
        {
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
        Buffer *skinning = scene.GetOpenPBRSkinningBinding(frame);
        Buffer *meshInfo = scene.GetMeshInfoBuffer();
        if (frame >= m_frameBindings.size() ||
            m_frameBindings[frame].skinningId != (skinning ? skinning->GetUniqueId() : 0) ||
            m_frameBindings[frame].meshInfoId != (meshInfo ? meshInfo->GetUniqueId() : 0))
        {
            m_staleDescriptorFrames |= 1u << frame;
        }

        if (!tlasChanged && frame < m_frameBindings.size() &&
            m_frameBindings[frame].lightStorage != scene.GetLightStorage(frame))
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

        if (!m_probeTracing && (m_staleDescriptorFrames & (1u << frame)) == 0u)
        {
            const auto &sets = m_passInfo->GetDescriptors(frame);
            auto *gi = GetGlobalComponent<GlobalIlluminationPass>();
            const bool activeGI = gSettings.global_illumination &&
                                  gi &&
                                  gi->GetProbeUniform(frame) &&
                                  gi->GetIrradianceHistory() &&
                                  gi->GetDistanceHistory();
            auto *fallback = RequireActiveSceneRendererHost().GetIBL_LUT();
            if (sets.size() > 2 && sets[2] && fallback)
            {
                auto *uniform = activeGI ? gi->GetProbeUniform(frame) : m_giFallbackUniform;
                if (!uniform)
                    return;

                const auto &bound = sets[2]->GetBoundResources();
                if (std::any_of(bound.begin(), bound.end(), [uniform](const auto &info)
                                { return info.binding == 0 && !info.buffers.empty() && info.buffers[0] == uniform; }))
                    return;

                sets[2]->SetBuffer(0, uniform);
                sets[2]->SetImageView(1, activeGI ? gi->GetIrradianceHistory()->GetSRV() : fallback->GetSRV());
                sets[2]->SetImageView(2, activeGI ? gi->GetDistanceHistory()->GetSRV() : fallback->GetSRV());
                sets[2]->SetSampler(3, fallback->GetSampler());
                sets[2]->Update();
            }
        }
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

        builder.WriteRayTracing(m_display);
        builder.WriteRayTracing(m_rtDepth);

        // Hybrid binds the same pipeline, so its UAV must also be in GENERAL, but only full RT stores to it.
        if (m_primaryVelocity)
            builder.WriteRayTracing(m_primaryVelocity);

        // Only hybrid clamps rays by raster depth; full RT may run no depth pass at all.
        if (gSettings.render_mode != RenderMode::RayTracing)
            builder.ReadRayTracing(RequireActiveSceneRendererHost().GetDepthStencilRT());

        auto *gi = GetGlobalComponent<GlobalIlluminationPass>();
        if (!m_probeTracing && gSettings.global_illumination && gi && gi->GetIrradianceHistory())
        {
            builder.ReadRayTracing(gi->GetIrradianceHistory());
            builder.ReadRayTracing(gi->GetDistanceHistory());
        }
    }

    void RayTracingPass::DeclareOutputs(RGBuilder &builder)
    {
        builder.OutputCustom(m_display, PE_IMAGE_LAYOUT_GENERAL,
                             PE_STAGE_RAY_TRACING_SHADER_KHR,
                             PE_ACCESS_SHADER_WRITE);
        if (m_primaryVelocity)
        {
            builder.OutputCustom(m_primaryVelocity, PE_IMAGE_LAYOUT_GENERAL,
                                 PE_STAGE_RAY_TRACING_SHADER_KHR,
                                 PE_ACCESS_SHADER_WRITE);
        }

        builder.OutputCustom(m_rtDepth, PE_IMAGE_LAYOUT_GENERAL,
                             PE_STAGE_RAY_TRACING_SHADER_KHR,
                             PE_ACCESS_SHADER_WRITE);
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

        AccelerationStructure *tlas = m_scene->GetTLAS();
        if (!tlas)
            return;

        // Update TLAS if any transform changed
        m_scene->UpdateTLASTransformations(cmd);

        // A hybrid miss leaves raster colour untouched. Check the actual mask after any visibility refit.
        if (!m_probeTracing && Settings::Get<SceneSettings>().render_mode == RenderMode::Hybrid &&
            !m_scene->HasHybridInstances())
        {
            m_scene = nullptr;
            return;
        }

        cmd->BeginDebugRegion("RayTracingPass");
        cmd->BindPipeline(*m_passInfo);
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
        if (!readBarriers.empty())
            cmd->BufferBarriers(readBarriers);

        const uint32_t width = m_traceWidth ? m_traceWidth : m_display->GetWidth();
        const uint32_t height = m_traceHeight ? m_traceHeight : m_display->GetHeight();
        cmd->TraceRays(width, height, 1);
        cmd->EndDebugRegion();

        m_scene = nullptr;
    }

    void RayTracingPass::Resize(uint32_t width, uint32_t height)
    {
        const ::PeFormat previousFormat = m_velocityFormat;
        Init();
        if (previousFormat != m_velocityFormat)
        {
            RetirePassInfo(m_passInfo);
            m_passInfo = std::make_shared<PassInfo>();
            BuildTracePipeline();
        }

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
