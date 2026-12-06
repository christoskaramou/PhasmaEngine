#include "VirtualShadowMapPass.h"
#include "ShadowPass.h"
#include <cstring>
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Camera/Camera.h"
#include "Render/SceneRendererHost.h"
#include "Render/SceneRenderTargets.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    namespace
    {
        inline constexpr uint32_t kMaxDirtyPagesPerFrame = 64u;
        static_assert(kMaxDirtyPagesPerFrame == kVsmMaxDirtyPagesPerLevel,
                      "Dirty page budget per frame must not exceed per-level bin capacity");

        struct PushConstants_VsmBinDraws
        {
            mat4 levelViewProj;
            uint32_t dirtyPageOffset;
            uint32_t dirtyPageCount;
            uint32_t maxInputDraws;
            uint32_t maxDrawsPerPage;
            uint32_t dispatchStride;
            uint32_t pad0;
            uint32_t pad1;
            uint32_t pad2;
        };
        static_assert(sizeof(PushConstants_VsmBinDraws) == 96,
                      "PushConstants_VsmBinDraws must match VsmBinDrawsCS.hlsl");

        mat4 MakeCropMatrix(float minU, float maxU, float minV, float maxV)
        {
            const float spanX = maxU - minU;
            const float spanY = maxV - minV;
            const float scaleX = 1.0f / spanX;
            const float scaleY = 1.0f / spanY;
            const float offsetX = (1.0f - (minU + maxU)) / spanX;
            const float offsetY = (1.0f - (minV + maxV)) / spanY;

            mat4 crop(1.0f);
            crop[0][0] = scaleX;
            crop[1][1] = scaleY;
            crop[3][0] = offsetX;
            crop[3][1] = offsetY;
            return crop;
        }

        std::array<vec4, 6> ExtractFrustumPlanes(const mat4 &m)
        {
            const vec4 row0 = {m[0][0], m[1][0], m[2][0], m[3][0]};
            const vec4 row1 = {m[0][1], m[1][1], m[2][1], m[3][1]};
            const vec4 row2 = {m[0][2], m[1][2], m[2][2], m[3][2]};
            const vec4 row3 = {m[0][3], m[1][3], m[2][3], m[3][3]};

            std::array<vec4, 6> planes;
            planes[0] = row3 + row0;
            planes[1] = row3 - row0;
            planes[2] = row3 + row1;
            planes[3] = row3 - row1;
            planes[4] = row2;
            planes[5] = row3 - row2;

            for (vec4 &p : planes)
            {
                const float len = glm::length(vec3(p));
                if (len > 1e-6f)
                    p /= len;
            }

            return planes;
        }

        vec3 ResolvePrimaryLightDir(Scene *scene)
        {
            vec3 lightDir(0.0f, -1.0f, 0.0f);
            if (scene && !scene->GetDirectionalLights().empty())
            {
                const DirectionalLight &dl = scene->GetDirectionalLights()[0];
                const glm::quat rot(dl.rotation.w, dl.rotation.x, dl.rotation.y, dl.rotation.z);
                lightDir = rot * vec3(0.0f, 0.0f, -1.0f);
            }

            return glm::normalize(lightDir);
        }

        void ConfigureShadowRasterPassInfo(PassInfo &info,
                                           const std::string &name,
                                           const std::string &shaderPath)
        {
            const auto &gs = Settings::Get<SceneSettings>();
            info.name = name;
            info.pVertShader = Shader::Create({.sourcePath = shaderPath,
                                               .entryPoint = "mainVS",
                                               .stage = PE_SHADER_STAGE_VERTEX,
                                               .defines = std::vector<Define>{}});
            info.dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR, PE_DYNAMIC_STATE_DEPTH_BIAS};
            info.cullMode = PE_CULL_MODE_NONE;
            info.depthFormat = RHII.GetDepthFormat();
            info.depthTestEnable = true;
            info.depthWriteEnable = true;
            info.depthBiasEnable = true;
            info.depthBiasConstantFactor = gs.depth_bias[0];
            info.depthBiasClamp = gs.depth_bias[1];
            info.depthBiasSlopeFactor = gs.depth_bias[2];
            info.Update();
        }
    } // namespace

    void VirtualShadowMapPass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();
        m_depthStencil = rs->GetDepthStencilTarget("depthStencil");

        ImageDesc atlasDesc{};
        atlasDesc.format = RHII.GetDepthFormat();
        atlasDesc.width = kVsmAtlasSize;
        atlasDesc.height = kVsmAtlasSize;
        atlasDesc.usage = PE_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT | PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_TRANSFER_DST;
        atlasDesc.clearColor = vec4(0.0f, 0.0f, 0.0f, 1.0f);
        atlasDesc.name = "VsmPhysicalAtlas";
        m_physicalAtlas = Image::Create(atlasDesc);
        m_physicalAtlas->SetClearColor(atlasDesc.clearColor);
        m_physicalAtlas->CreateRTV();
        m_physicalAtlas->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);

        m_pageTableBuffer = Buffer::Create({
            .size = static_cast<size_t>(kVsmTotalVirtualPages) * sizeof(uint32_t),
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
            .name = "VsmPageTable",
        });

        m_cpuPageTable.assign(kVsmTotalVirtualPages, 0u);
        m_prevUploadedPageTable.clear();
        m_lastExecuteFrameCounter = ~0ull;
        m_cacheInitialized = false;
        m_atlasNeedsFullClear = true;
        m_pageTableUploadedOnce = false;
        m_cpuPageTableDirty = true;
        m_stats = {};
        m_stats.physicalPages = kVsmPhysicalPageCount;
        m_scene = nullptr;
    }

    void VirtualShadowMapPass::UpdatePassInfo()
    {
        ConfigureShadowRasterPassInfo(*m_passInfo,
                                      "vsm_shadows_pipeline",
                                      Path::RuntimeAssets + "Shaders/Shadows/ShadowsVS.hlsl");

        if (!m_voxelPassInfo)
            m_voxelPassInfo = std::make_shared<PassInfo>();
        ConfigureShadowRasterPassInfo(*m_voxelPassInfo,
                                      "vsm_shadows_voxel_pipeline",
                                      Path::RuntimeAssets + "Shaders/Voxel/VoxelShadowVS.hlsl");

        if (!m_markPagesPassInfo)
            m_markPagesPassInfo = std::make_shared<PassInfo>();
        m_markPagesPassInfo->name = "vsm_mark_pages_pipeline";
        m_markPagesPassInfo->pCompShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Compute/VsmMarkPagesCS.hlsl",
                                                           .entryPoint = "mainCS",
                                                           .stage = PE_SHADER_STAGE_COMPUTE,
                                                           .defines = std::vector<Define>{}});
        m_markPagesPassInfo->Update();

        if (!m_clearTilePassInfo)
            m_clearTilePassInfo = std::make_shared<PassInfo>();
        m_clearTilePassInfo->name = "vsm_clear_tile_pipeline";
        m_clearTilePassInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Shadows/VsmClearTileVS.hlsl",
                                                           .entryPoint = "mainVS",
                                                           .stage = PE_SHADER_STAGE_VERTEX,
                                                           .defines = std::vector<Define>{}});
        m_clearTilePassInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        m_clearTilePassInfo->cullMode = PE_CULL_MODE_NONE;
        m_clearTilePassInfo->depthFormat = RHII.GetDepthFormat();
        m_clearTilePassInfo->depthTestEnable = true;
        m_clearTilePassInfo->depthWriteEnable = true;
        m_clearTilePassInfo->depthCompareOp = PE_COMPARE_OP_ALWAYS;
        m_clearTilePassInfo->Update();

        if (!m_cullPassInfo)
            m_cullPassInfo = std::make_shared<PassInfo>();
        m_cullPassInfo->name = "vsm_shadow_cull_pipeline";
        m_cullPassInfo->pCompShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Compute/ShadowCullCS.hlsl",
                                                      .entryPoint = "mainCS",
                                                      .stage = PE_SHADER_STAGE_COMPUTE,
                                                      .defines = std::vector<Define>{}});
        m_cullPassInfo->Update();

        if (!m_binPassInfo)
            m_binPassInfo = std::make_shared<PassInfo>();

        m_binPassInfo->name = "vsm_bin_draws_pipeline";
        m_binPassInfo->pCompShader = Shader::Create({
            .sourcePath = Path::RuntimeAssets + "Shaders/Compute/VsmBinDrawsCS.hlsl",
            .entryPoint = "mainCS",
            .stage = PE_SHADER_STAGE_COMPUTE,
            .defines = std::vector<Define>{},
        });
        m_binPassInfo->Update();

        if (!m_clusterTraversePassInfo)
            m_clusterTraversePassInfo = std::make_shared<PassInfo>();
        m_clusterTraversePassInfo->name = "vsm_cluster_bvh_traverse_pipeline";
        m_clusterTraversePassInfo->pCompShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Compute/ClusterBvhTraverseCS.hlsl",
                                                                 .entryPoint = "mainCS",
                                                                 .stage = PE_SHADER_STAGE_COMPUTE,
                                                                 .defines = std::vector<Define>{}});
        m_clusterTraversePassInfo->Update();

        if (!m_clusterEmitPassInfo)
            m_clusterEmitPassInfo = std::make_shared<PassInfo>();
        m_clusterEmitPassInfo->name = "vsm_cluster_emit_pipeline";
        m_clusterEmitPassInfo->pCompShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Compute/ClusterEmitCS.hlsl",
                                                             .entryPoint = "mainCS",
                                                             .stage = PE_SHADER_STAGE_COMPUTE,
                                                             .defines = std::vector<Define>{Define{"SHADOW", "1"}}});
        m_clusterEmitPassInfo->Update();
    }

    void VirtualShadowMapPass::EnsurePerFrameBuffers()
    {
        const uint32_t swapCount = RHII.GetSwapchainImageCount();
        if (m_uniforms.size() == swapCount &&
            m_pageRequests.size() == swapCount &&
            m_pageRequestsReadback.size() == swapCount)
        {
            return;
        }

        DestroyPerFrameBuffers();

        const size_t reqBytes = static_cast<size_t>(kVsmTotalVirtualPages) * sizeof(uint32_t);
        m_uniforms.resize(swapCount, nullptr);
        m_pageRequests.resize(swapCount, nullptr);
        m_pageRequestsReadback.resize(swapCount, nullptr);
        m_requestsRecorded.assign(swapCount, false);
        m_recordedGridGeneration.assign(swapCount, 0ull);
        m_recordedOriginX.assign(swapCount, {});
        m_recordedOriginY.assign(swapCount, {});

        for (uint32_t i = 0; i < swapCount; ++i)
        {
            m_uniforms[i] = Buffer::Create({
                .size = RHII.AlignUniform(sizeof(VsmUniforms)),
                .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = "VsmUniforms_" + std::to_string(i),
            });
            m_uniforms[i]->Map();
            m_uniforms[i]->Zero();
            m_uniforms[i]->Flush();

            m_pageRequests[i] = Buffer::Create({
                .size = reqBytes,
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_SRC | PE_BUFFER_USAGE_TRANSFER_DST,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "VsmPageRequests_" + std::to_string(i),
            });

            m_pageRequestsReadback[i] = Buffer::Create({
                .size = reqBytes,
                .usage = PE_BUFFER_USAGE_TRANSFER_DST,
                .memoryUsage = PE_MEMORY_USAGE_GPU_TO_CPU_PERSISTENT,
                .name = "VsmPageRequestsReadback_" + std::to_string(i),
            });
            if (m_pageRequestsReadback[i] && !m_pageRequestsReadback[i]->Data())
                m_pageRequestsReadback[i]->Map();
        }
    }

    void VirtualShadowMapPass::DestroyPerFrameBuffers()
    {
        for (Buffer *&uniform : m_uniforms)
        {
            if (uniform)
            {
                uniform->Unmap();
                Buffer::Destroy(uniform);
            }
        }
        m_uniforms.clear();

        for (Buffer *&req : m_pageRequests)
            Buffer::Destroy(req);
        m_pageRequests.clear();

        for (Buffer *&rb : m_pageRequestsReadback)
        {
            if (rb)
            {
                rb->Unmap();
                Buffer::Destroy(rb);
            }
        }
        DestroyBinBuffers();
        m_pageRequestsReadback.clear();
        m_requestsRecorded.clear();
        m_recordedGridGeneration.clear();
        m_recordedOriginX.clear();
        m_recordedOriginY.clear();
    }

    void VirtualShadowMapPass::EnsureBinBuffers()
    {
        const uint32_t swapCount = RHII.GetSwapchainImageCount();
        if (m_binDirtyPages.size() == swapCount &&
            m_binCounters.size() == swapCount &&
            m_binIndirect.size() == swapCount)
        {
            return;
        }

        DestroyBinBuffers();

        const size_t dirtyPagesBytes =
            static_cast<size_t>(kVsmClipmapCount) * kVsmMaxDirtyPagesPerLevel * sizeof(DirtyPage);
        const size_t countersBytes = 2u * static_cast<size_t>(kVsmMaxDirtyPagesPerLevel) * sizeof(uint32_t);
        const size_t indirectBytes = static_cast<size_t>(kVsmMaxDirtyPagesPerLevel) *
                                     kVsmMaxDrawsPerPage *
                                     PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;

        m_binDirtyPages.resize(swapCount, nullptr);
        m_binCounters.resize(swapCount, nullptr);
        m_binIndirect.resize(swapCount, nullptr);

        for (uint32_t i = 0; i < swapCount; ++i)
        {
            m_binDirtyPages[i] = Buffer::Create({
                .size = dirtyPagesBytes,
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = "VsmBinDirtyPages_" + std::to_string(i),
            });
            m_binDirtyPages[i]->Map();
            m_binDirtyPages[i]->Zero();
            m_binDirtyPages[i]->Flush();

            m_binCounters[i] = Buffer::Create({
                .size = countersBytes,
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER |
                         PE_BUFFER_USAGE_INDIRECT_BUFFER |
                         PE_BUFFER_USAGE_TRANSFER_DST,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "VsmBinCounters_" + std::to_string(i),
            });

            m_binIndirect[i] = Buffer::Create({
                .size = indirectBytes,
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER |
                         PE_BUFFER_USAGE_INDIRECT_BUFFER |
                         PE_BUFFER_USAGE_TRANSFER_DST,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "VsmBinIndirect_" + std::to_string(i),
            });
        }
    }

    void VirtualShadowMapPass::DestroyBinBuffers()
    {
        for (Buffer *&dirtyPages : m_binDirtyPages)
        {
            if (dirtyPages)
            {
                dirtyPages->Unmap();
                Buffer::Destroy(dirtyPages);
            }
        }
        m_binDirtyPages.clear();

        for (Buffer *&counters : m_binCounters)
            Buffer::Destroy(counters);

        m_binCounters.clear();

        for (Buffer *&indirect : m_binIndirect)
            Buffer::Destroy(indirect);

        m_binIndirect.clear();
    }

    void VirtualShadowMapPass::CreateUniforms(CommandBuffer *cmd)
    {
        (void)cmd;
        EnsurePerFrameBuffers();
    }

    std::vector<PassInfo *> VirtualShadowMapPass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> passInfos{m_passInfo.get()};
        if (m_voxelPassInfo)
            passInfos.push_back(m_voxelPassInfo.get());
        if (m_markPagesPassInfo)
            passInfos.push_back(m_markPagesPassInfo.get());
        if (m_clearTilePassInfo)
            passInfos.push_back(m_clearTilePassInfo.get());
        if (m_cullPassInfo)
            passInfos.push_back(m_cullPassInfo.get());
        if (m_binPassInfo)
            passInfos.push_back(m_binPassInfo.get());
        if (m_clusterTraversePassInfo)
            passInfos.push_back(m_clusterTraversePassInfo.get());
        if (m_clusterEmitPassInfo)
            passInfos.push_back(m_clusterEmitPassInfo.get());
        return passInfos;
    }

    bool VirtualShadowMapPass::HasLiveResources() const
    {
        const uint32_t swapCount = RHII.GetSwapchainImageCount();
        const bool baseReady = m_physicalAtlas && m_pageTableBuffer;
        const bool perFrameReady = m_uniforms.size() >= swapCount &&
                                   m_pageRequests.size() >= swapCount &&
                                   m_pageRequestsReadback.size() >= swapCount;
        return baseReady && perFrameReady;
    }

    Buffer *VirtualShadowMapPass::GetUniform(uint32_t frame) const
    {
        return frame < m_uniforms.size() ? m_uniforms[frame] : nullptr;
    }

    VsmStats VirtualShadowMapPass::GetStats() const
    {
        VsmStats stats = m_stats;
        const auto &gs = Settings::Get<SceneSettings>();
        const bool rasterActive = gs.render_mode != RenderMode::RayTracing;
        stats.enabled = SceneUsesVirtualShadowMaps() && SceneSettingsActive() && rasterActive && HasLiveResources();
        return stats;
    }

    void VirtualShadowMapPass::BindScene(PassInfo &info, Scene &scene, uint32_t frame)
    {
        const auto &sets = info.GetDescriptors(frame);
        if (sets.empty() || !sets[0])
            return;

        Descriptor *set = sets[0];
        set->SetBuffer(0, scene.GetUniforms(frame));
        set->SetBuffer(1, scene.GetMeshConstants());
        if (set->HasBinding(2))
            set->SetBuffer(2, scene.GetIndirectAll());
        if (set->HasBinding(3))
            set->SetBuffer(3, scene.GetOpenPBRSkinningBinding(frame));
        set->Update();
    }

    void VirtualShadowMapPass::CalculateClipmaps(Camera *camera)
    {
        Scene *scene = GetActiveScene();
        const auto &gs = Settings::Get<SceneSettings>();

        const vec3 resolvedLightDir = ResolvePrimaryLightDir(scene);
        const bool lightChanged = !m_cacheInitialized ||
                                  glm::dot(resolvedLightDir, m_lastLightDir) < 0.9999999f;
        m_lightDir = lightChanged ? resolvedLightDir : m_lastLightDir;

        const vec3 lightUp = std::abs(glm::dot(m_lightDir, vec3(0.0f, 1.0f, 0.0f))) > 0.95f
                                 ? vec3(0.0f, 0.0f, 1.0f)
                                 : vec3(0.0f, 1.0f, 0.0f);

        const mat4 lightRot = lookAt(vec3(0.0f), m_lightDir, lightUp);
        const mat4 invLightRot = inverse(lightRot);
        const vec4 camLight = lightRot * vec4(camera->GetPosition(), 1.0f);
        m_camLightZ = camLight.z;

        // Keep outer clipmap (level 5) wide enough to cover +/-shadow_distance around the camera.
        const float level0Width = std::max(16.0f,
                                           (2.0f * gs.shadow_distance) /
                                               static_cast<float>(1u << (kVsmClipmapCount - 1u)));
        const float minCasterDepth = std::max(gs.shadow_distance, level0Width);
        m_maxCasterDepth = minCasterDepth;

        const uint64_t fullInvVersion = scene ? scene->GetShadowFullInvalidationVersion() : 0ull;
        const bool depthShifted = std::abs(m_camLightZ - m_depthCenterZ) > minCasterDepth * 0.25f;
        const bool shadowDistanceChanged = std::abs(gs.shadow_distance - m_lastShadowDistance) > 1e-4f;
        const bool biasChanged = gs.depth_bias[0] != m_cachedDepthBias[0] ||
                                 gs.depth_bias[1] != m_cachedDepthBias[1] ||
                                 gs.depth_bias[2] != m_cachedDepthBias[2];
        const bool lodChanged = gs.shadow_lod_bias != m_cachedShadowLodBias ||
                                gs.cluster_error_pixels != m_cachedClusterErrorPixels ||
                                gs.cluster_geometry != m_cachedClusterGeometry ||
                                gs.lod_enabled != m_cachedLodEnabled ||
                                gs.lod_bias != m_cachedLodBias ||
                                gs.lod_distances[0] != m_cachedLodDistances[0] ||
                                gs.lod_distances[1] != m_cachedLodDistances[1] ||
                                gs.lod_distances[2] != m_cachedLodDistances[2];
        const bool sceneInvalidated = fullInvVersion != m_lastFullInvalidationVersion;

        // Decide full-cache invalidation and depth projection before uploading uniforms so
        // frame N renders and caches pages with the exact same zCenter that frame N+1 samples.
        m_pendingGridChanged = !m_cacheInitialized || lightChanged || shadowDistanceChanged;
        m_pendingFullInvalidate = !m_cacheInitialized ||
                                  lightChanged ||
                                  depthShifted ||
                                  shadowDistanceChanged ||
                                  biasChanged ||
                                  lodChanged ||
                                  sceneInvalidated;
        m_pendingDepthCenterZ = m_pendingFullInvalidate ? m_camLightZ : m_depthCenterZ;
        m_pendingShadowDistance = gs.shadow_distance;
        m_pendingDepthBias = {gs.depth_bias[0], gs.depth_bias[1], gs.depth_bias[2]};
        m_pendingShadowLodBias = gs.shadow_lod_bias;
        m_pendingClusterErrorPixels = gs.cluster_error_pixels;
        m_pendingClusterGeometry = gs.cluster_geometry;
        m_pendingLodEnabled = gs.lod_enabled;
        m_pendingLodBias = gs.lod_bias;
        m_pendingLodDistances = {gs.lod_distances[0], gs.lod_distances[1], gs.lod_distances[2]};
        const float zCenter = m_pendingDepthCenterZ;

        m_ubo.vsmEnabled = 1u;
        m_ubo.vsmScreenWidth = m_depthStencil ? m_depthStencil->GetWidth() : 0u;
        m_ubo.vsmScreenHeight = m_depthStencil ? m_depthStencil->GetHeight() : 0u;
        const float filterPad = 1.0f + std::max(0.0f, gs.shadow_filter_radius);
        m_ubo.vsmMarkMarginTexels =
            std::clamp(filterPad + std::max(0.0f, gs.shadow_normal_bias) * 2.5f, 1.0f, 64.0f);
        m_ubo.vsmCameraPos = vec4(camera->GetPosition(), gs.shadow_distance);
        m_ubo.vsmInvViewProj = camera->GetInvViewProjection();

        const vec3 forwardDir = camera->GetFront();
        const float forwardLen = glm::length(forwardDir);
        m_ubo.vsmCamForward = vec4(forwardLen > 1e-6f ? (forwardDir / forwardLen) : vec3(0.0f, 0.0f, 1.0f), 0.0f);

        for (uint32_t level = 0; level < kVsmClipmapCount; ++level)
        {
            const float levelWidth = level0Width * static_cast<float>(1u << level);
            const float halfW = levelWidth * 0.5f;
            const float pageWorldSize = levelWidth / static_cast<float>(kVsmPagesPerAxis);
            const float texelSizeWorld = levelWidth / static_cast<float>(kVsmVirtualSize);
            const float splitMaxDist = (level == kVsmClipmapCount - 1u) ? 1e30f : (levelWidth * 0.45f);

            const int32_t originPageX = static_cast<int32_t>(std::floor(camLight.x / pageWorldSize)) - 32;
            const int32_t originPageY = static_cast<int32_t>(std::floor(camLight.y / pageWorldSize)) - 32;
            if (originPageX != m_originPageX[level] || originPageY != m_originPageY[level])
            {
                m_originPageX[level] = originPageX;
                m_originPageY[level] = originPageY;
                m_cpuPageTableDirty = true;
            }

            const float centerX = static_cast<float>(originPageX + 32) * pageWorldSize;
            const float centerY = static_cast<float>(originPageY + 32) * pageWorldSize;
            const vec3 centerWorld = vec3(invLightRot * vec4(centerX, centerY, zCenter, 1.0f));

            const mat4 lightView = lookAt(centerWorld, centerWorld + m_lightDir, lightUp);
            const float casterDepth = std::max(gs.shadow_distance, levelWidth);
            const mat4 lightOrtho = ortho(-halfW, halfW, -halfW, halfW, casterDepth, -casterDepth);

            m_ubo.vsmLevelParams[level] = vec4(texelSizeWorld, levelWidth, pageWorldSize, splitMaxDist);
            m_ubo.vsmViewProj[level] = lightOrtho * lightView;
        }
    }

    void VirtualShadowMapPass::Update()
    {
        Scene *scene = GetActiveScene();
        Camera *camera = scene ? scene->GetActiveCamera() : nullptr;
        if (!scene || !camera || !HasLiveResources())
            return;

        EnsurePerFrameBuffers();
        CalculateClipmaps(camera);

        const uint32_t frame = RHII.GetFrameIndex();
        BufferRange range{};
        range.data = &m_ubo;
        range.size = sizeof(VsmUniforms);
        range.offset = 0;
        m_uniforms[frame]->Copy(1, &range, false);

        if (scene->GetMeshCount() > 0)
        {
            if (m_passInfo && m_passInfo->pVertShader)
                BindScene(*m_passInfo, *scene, frame);
            if (m_voxelPassInfo && m_voxelPassInfo->pVertShader)
                BindScene(*m_voxelPassInfo, *scene, frame);
        }

        if (m_markPagesPassInfo && m_markPagesPassInfo->pCompShader && m_depthStencil)
        {
            const auto &sets = m_markPagesPassInfo->GetDescriptors(frame);
            if (!sets.empty() && sets[0])
            {
                Descriptor *set = sets[0];
                set->SetImageView(0, m_depthStencil->GetSRV());
                set->SetBuffer(1, m_uniforms[frame]);
                set->SetBuffer(2, m_pageRequests[frame]);
                set->Update();
            }
        }
    }

    void VirtualShadowMapPass::DeclareInputs(RGBuilder &builder)
    {
        if (m_depthStencil)
            builder.ReadCompute(m_depthStencil);

        if (Scene *scene = GetActiveScene())
            builder.ReadBuffer(scene->GetOpenPBRSkinningBuffer(RHII.GetFrameIndex()));
    }

    void VirtualShadowMapPass::DeclareOutputs(RGBuilder &builder)
    {
        if (m_physicalAtlas)
            builder.OutputDepth(m_physicalAtlas);

        if (m_pageTableBuffer)
            builder.WriteBuffer(m_pageTableBuffer);
    }

    void VirtualShadowMapPass::InvalidateCache(const vec3 &lightDir,
                                               float depthCenterZ,
                                               float shadowDistance,
                                               const std::array<float, 3> &depthBias,
                                               float shadowLodBias,
                                               float clusterErrorPixels,
                                               bool clusterGeometry,
                                               bool lodEnabled,
                                               float lodBias,
                                               const std::array<float, 3> &lodDistances,
                                               uint64_t fullInvVersion,
                                               uint64_t transformVersion)
    {
        for (PhysicalPageSlot &slot : m_physicalSlots)
            slot = {};

        m_worldKeyToSlot.clear();
        m_lastLightDir = lightDir;
        m_depthCenterZ = depthCenterZ;
        m_lastShadowDistance = shadowDistance;
        m_cachedDepthBias = depthBias;
        m_cachedShadowLodBias = shadowLodBias;
        m_cachedClusterErrorPixels = clusterErrorPixels;
        m_cachedClusterGeometry = clusterGeometry;
        m_cachedLodEnabled = lodEnabled;
        m_cachedLodBias = lodBias;
        m_cachedLodDistances = lodDistances;
        m_lastFullInvalidationVersion = fullInvVersion;
        m_lastTransformVersion = transformVersion;
        m_cacheInitialized = true;
        m_atlasNeedsFullClear = true;
        m_cpuPageTableDirty = true;
        ++m_stats.invalidations;
    }

    void VirtualShadowMapPass::InvalidatePagesInBounds(const std::vector<AABB> &bounds)
    {
        if (bounds.empty())
            return;

        std::array<std::vector<uint32_t>, kVsmClipmapCount> occupiedPerLevel;
        for (uint32_t i = 0; i < kVsmPhysicalPageCount; ++i)
        {
            const PhysicalPageSlot &slot = m_physicalSlots[i];
            if (slot.occupied && slot.level < kVsmClipmapCount)
                occupiedPerLevel[slot.level].push_back(i);
        }

        const float padUV = 1.5f / static_cast<float>(kVsmVirtualSize);
        bool invalidatedAny = false;

        for (const AABB &aabb : bounds)
        {
            const vec3 corners[8] = {
                {aabb.min.x, aabb.min.y, aabb.min.z},
                {aabb.max.x, aabb.min.y, aabb.min.z},
                {aabb.min.x, aabb.max.y, aabb.min.z},
                {aabb.max.x, aabb.max.y, aabb.min.z},
                {aabb.min.x, aabb.min.y, aabb.max.z},
                {aabb.max.x, aabb.min.y, aabb.max.z},
                {aabb.min.x, aabb.max.y, aabb.max.z},
                {aabb.max.x, aabb.max.y, aabb.max.z},
            };

            for (uint32_t level = 0; level < kVsmClipmapCount; ++level)
            {
                std::vector<uint32_t> &levelSlots = occupiedPerLevel[level];
                if (levelSlots.empty())
                    continue;

                float minU = 1e30f;
                float minV = 1e30f;
                float maxU = -1e30f;
                float maxV = -1e30f;
                bool anyValid = false;

                for (const vec3 &c : corners)
                {
                    const vec4 clip = m_ubo.vsmViewProj[level] * vec4(c, 1.0f);
                    if (std::abs(clip.w) < 1e-6f)
                        continue;

                    const float u = (clip.x / clip.w) * 0.5f + 0.5f;
                    const float v = (clip.y / clip.w) * 0.5f + 0.5f;
                    minU = std::min(minU, u);
                    minV = std::min(minV, v);
                    maxU = std::max(maxU, u);
                    maxV = std::max(maxV, v);
                    anyValid = true;
                }

                if (!anyValid)
                    continue;

                minU -= padUV;
                minV -= padUV;
                maxU += padUV;
                maxV += padUV;

                const int64_t localMinPx = static_cast<int64_t>(std::floor(minU * kVsmPagesPerAxis));
                const int64_t localMaxPx = static_cast<int64_t>(std::floor(maxU * kVsmPagesPerAxis));
                const int64_t localMinPy = static_cast<int64_t>(std::floor(minV * kVsmPagesPerAxis));
                const int64_t localMaxPy = static_cast<int64_t>(std::floor(maxV * kVsmPagesPerAxis));
                const int64_t worldMinPx = static_cast<int64_t>(m_originPageX[level]) + localMinPx;
                const int64_t worldMaxPx = static_cast<int64_t>(m_originPageX[level]) + localMaxPx;
                const int64_t worldMinPy = static_cast<int64_t>(m_originPageY[level]) + localMinPy;
                const int64_t worldMaxPy = static_cast<int64_t>(m_originPageY[level]) + localMaxPy;

                for (size_t idx = levelSlots.size(); idx > 0; --idx)
                {
                    const uint32_t slotIndex = levelSlots[idx - 1u];
                    PhysicalPageSlot &slot = m_physicalSlots[slotIndex];
                    const int64_t wx = static_cast<int64_t>(slot.worldPageX);
                    const int64_t wy = static_cast<int64_t>(slot.worldPageY);
                    if (wx < worldMinPx || wx > worldMaxPx || wy < worldMinPy || wy > worldMaxPy)
                        continue;

                    m_worldKeyToSlot.erase(WorldPageKey{slot.level, slot.worldPageX, slot.worldPageY});
                    slot = {};
                    levelSlots[idx - 1u] = levelSlots.back();
                    levelSlots.pop_back();
                    invalidatedAny = true;
                }
            }
        }

        if (invalidatedAny)
        {
            ++m_stats.invalidations;
            m_cpuPageTableDirty = true;
        }
    }

    uint32_t VirtualShadowMapPass::AllocateOrEvictSlot(bool allowEvictFallback)
    {
        uint32_t bestSlot = UINT32_MAX;
        uint64_t oldestFrame = UINT64_MAX;
        uint32_t bestFallbackSlot = UINT32_MAX;
        uint64_t oldestFallbackFrame = UINT64_MAX;

        for (uint32_t i = 0; i < kVsmPhysicalPageCount; ++i)
        {
            const PhysicalPageSlot &slot = m_physicalSlots[i];
            if (!slot.occupied)
                return i;

            if (slot.lastUsedFrame < m_frameCounter && slot.lastUsedFrame < oldestFrame)
            {
                oldestFrame = slot.lastUsedFrame;
                bestSlot = i;
            }

            if (allowEvictFallback && slot.fallbackOnly && slot.lastUsedFrame < oldestFallbackFrame)
            {
                oldestFallbackFrame = slot.lastUsedFrame;
                bestFallbackSlot = i;
            }
        }

        if (bestSlot != UINT32_MAX)
            return bestSlot;

        return bestFallbackSlot;
    }

    uint32_t VirtualShadowMapPass::AllocateOldestFallbackSlot()
    {
        uint32_t bestSlot = UINT32_MAX;
        uint64_t oldestFrame = UINT64_MAX;

        for (uint32_t i = 0; i < kVsmPhysicalPageCount; ++i)
        {
            const PhysicalPageSlot &slot = m_physicalSlots[i];
            if (slot.occupied && slot.fallbackOnly && slot.lastUsedFrame < m_frameCounter && slot.lastUsedFrame < oldestFrame)
            {
                oldestFrame = slot.lastUsedFrame;
                bestSlot = i;
            }
        }

        return bestSlot;
    }

    void VirtualShadowMapPass::ProcessPageRequests(uint32_t frame, bool invalidate)
    {
        m_pendingMisses.clear();
        if (!m_queuedMissKeys.empty())
            m_queuedMissKeys.clear();
        for (std::vector<DirtyPage> &levelPages : m_dirtyPagesByLevel)
            levelPages.clear();

        uint32_t cachedHits = 0u;

        auto enqueueRequest = [&](uint32_t level, uint32_t localX, uint32_t localY, bool fallbackOnly)
        {
            const WorldPageKey key{
                level,
                m_originPageX[level] + static_cast<int32_t>(localX),
                m_originPageY[level] + static_cast<int32_t>(localY),
            };

            const auto hitIt = m_worldKeyToSlot.find(key);
            if (hitIt != m_worldKeyToSlot.end())
            {
                PhysicalPageSlot &slot = m_physicalSlots[hitIt->second];
                if (slot.lastUsedFrame != m_frameCounter)
                {
                    slot.lastUsedFrame = m_frameCounter;
                    slot.fallbackOnly = fallbackOnly;
                }
                else if (!fallbackOnly)
                {
                    slot.fallbackOnly = false;
                }
                ++cachedHits;
                return;
            }

            const auto [missIt, inserted] = m_queuedMissKeys.emplace(key, m_pendingMisses.size());
            if (inserted)
                m_pendingMisses.push_back({level, localX, localY, key.worldX, key.worldY, fallbackOnly});
            else if (!fallbackOnly)
                m_pendingMisses[missIt->second].fallbackOnly = false;
        };

        // Keep the coarsest center 4x4 pages (L5) LRU-pinned around the camera as fallback coverage.
        for (uint32_t py = 30u; py <= 33u; ++py)
        {
            for (uint32_t px = 30u; px <= 33u; ++px)
                enqueueRequest(5u, px, py, true);
        }

        if (invalidate)
        {
            for (uint32_t py = 31u; py <= 32u; ++py)
            {
                for (uint32_t px = 31u; px <= 32u; ++px)
                    enqueueRequest(4u, px, py, true);
            }
        }

        const bool slotRecorded = frame < m_requestsRecorded.size() &&
                                  m_requestsRecorded[frame] &&
                                  frame < m_recordedGridGeneration.size() &&
                                  m_recordedGridGeneration[frame] == m_gridGeneration &&
                                  frame < m_recordedOriginX.size() &&
                                  frame < m_recordedOriginY.size();
        const bool bufferMapped = frame < m_pageRequestsReadback.size() &&
                                  m_pageRequestsReadback[frame] &&
                                  m_pageRequestsReadback[frame]->Data();
        if (slotRecorded && bufferMapped)
        {
            static_assert(kVsmPagesPerAxis % 8u == 0u,
                          "kVsmPagesPerAxis must be a multiple of 8 for chunked readback scan");

            const uint32_t *req = static_cast<const uint32_t *>(m_pageRequestsReadback[frame]->Data());
            const auto &recOriginX = m_recordedOriginX[frame];
            const auto &recOriginY = m_recordedOriginY[frame];
            const int32_t pagesPerAxis = static_cast<int32_t>(kVsmPagesPerAxis);

            for (uint32_t level = 0; level < kVsmClipmapCount; ++level)
            {
                const int32_t deltaOriginX = recOriginX[level] - m_originPageX[level];
                if (deltaOriginX <= -pagesPerAxis || deltaOriginX >= pagesPerAxis)
                    continue;

                const uint32_t levelBase = level * kVsmPagesPerLevel;
                const int32_t deltaOriginY = recOriginY[level] - m_originPageY[level];

                for (uint32_t py = 0; py < kVsmPagesPerAxis; ++py)
                {
                    const int32_t curLocalY = static_cast<int32_t>(py) + deltaOriginY;
                    if (curLocalY < 0 || curLocalY >= pagesPerAxis)
                        continue;

                    const uint32_t *row = req + levelBase + py * kVsmPagesPerAxis;
                    for (uint32_t px = 0u; px < kVsmPagesPerAxis; px += 8u)
                    {
                        uint64_t chunk[4]{};
                        std::memcpy(chunk, row + px, sizeof(chunk));
                        if ((chunk[0] | chunk[1] | chunk[2] | chunk[3]) == 0ull)
                            continue;

                        for (uint32_t c = 0u; c < 4u; ++c)
                        {
                            if (chunk[c] == 0ull)
                                continue;

                            uint32_t words[2]{};
                            std::memcpy(words, &chunk[c], sizeof(words));

                            for (uint32_t sub = 0u; sub < 2u; ++sub)
                            {
                                const uint32_t reqBits = words[sub];
                                if (reqBits == 0u)
                                    continue;

                                const int32_t curLocalX = static_cast<int32_t>(px + c * 2u + sub) + deltaOriginX;
                                if (curLocalX < 0 || curLocalX >= pagesPerAxis)
                                    continue;

                                const bool fallbackOnly = (reqBits & 1u) == 0u;
                                enqueueRequest(level,
                                               static_cast<uint32_t>(curLocalX),
                                               static_cast<uint32_t>(curLocalY),
                                               fallbackOnly);
                            }
                        }
                    }
                }
            }
        }

        uint32_t dirtyCount = 0u;
        if (!m_pendingMisses.empty())
        {
            // Direct receiver requests always take priority over coarse L5 fallback pages so fallback
            // pages can never starve visible receivers. Within each tier, coarsest fills first.
            std::stable_sort(m_pendingMisses.begin(), m_pendingMisses.end(), [](const RequestedMiss &a, const RequestedMiss &b)
                             {
                if (a.fallbackOnly != b.fallbackOnly)
                    return !a.fallbackOnly;
                return a.level > b.level; });

            constexpr uint32_t kMaxFallbackOnlyPages = 128u;
            uint32_t fallbackOnlyCount = 0u;
            for (const PhysicalPageSlot &slot : m_physicalSlots)
            {
                if (slot.occupied && slot.fallbackOnly)
                    ++fallbackOnlyCount;
            }

            for (const RequestedMiss &miss : m_pendingMisses)
            {
                if (dirtyCount >= kMaxDirtyPagesPerFrame)
                    break;

                uint32_t physSlot = UINT32_MAX;
                if (miss.fallbackOnly && fallbackOnlyCount >= kMaxFallbackOnlyPages)
                {
                    physSlot = AllocateOldestFallbackSlot();
                    if (physSlot == UINT32_MAX)
                        continue;
                }
                else
                {
                    physSlot = AllocateOrEvictSlot(!miss.fallbackOnly);
                    if (physSlot == UINT32_MAX)
                        break;
                }

                PhysicalPageSlot &slot = m_physicalSlots[physSlot];
                if (slot.occupied)
                {
                    if (slot.fallbackOnly && fallbackOnlyCount > 0u)
                        --fallbackOnlyCount;
                    m_worldKeyToSlot.erase(WorldPageKey{slot.level, slot.worldPageX, slot.worldPageY});
                }

                slot.occupied = true;
                slot.fallbackOnly = miss.fallbackOnly;
                slot.level = miss.level;
                slot.worldPageX = miss.worldX;
                slot.worldPageY = miss.worldY;
                slot.lastUsedFrame = m_frameCounter;
                if (miss.fallbackOnly)
                    ++fallbackOnlyCount;
                m_worldKeyToSlot[WorldPageKey{miss.level, miss.worldX, miss.worldY}] = physSlot;

                DirtyPage dp{};
                dp.localX = miss.localX;
                dp.localY = miss.localY;
                dp.physX = physSlot % kVsmAtlasPagesPerAxis;
                dp.physY = physSlot / kVsmAtlasPagesPerAxis;
                m_dirtyPagesByLevel[miss.level].push_back(dp);
                ++dirtyCount;
            }

            if (dirtyCount > 0u)
                m_cpuPageTableDirty = true;
        }

        m_stats.dirtyPagesLastFrame = dirtyCount;
        m_stats.cachedHitsLastFrame = cachedHits;
        m_stats.totalPageRenders += dirtyCount;
    }

    void VirtualShadowMapPass::RebuildCpuPageTable()
    {
        std::fill(m_cpuPageTable.begin(), m_cpuPageTable.end(), 0u);

        uint32_t allocated = 0u;
        for (uint32_t physSlot = 0; physSlot < kVsmPhysicalPageCount; ++physSlot)
        {
            const PhysicalPageSlot &slot = m_physicalSlots[physSlot];
            if (!slot.occupied)
                continue;

            ++allocated;
            const int32_t localX = slot.worldPageX - m_originPageX[slot.level];
            const int32_t localY = slot.worldPageY - m_originPageY[slot.level];
            const bool inBounds = localX >= 0 &&
                                  localX < static_cast<int32_t>(kVsmPagesPerAxis) &&
                                  localY >= 0 &&
                                  localY < static_cast<int32_t>(kVsmPagesPerAxis);
            if (!inBounds)
                continue;

            const uint32_t physX = physSlot % kVsmAtlasPagesPerAxis;
            const uint32_t physY = physSlot / kVsmAtlasPagesPerAxis;
            const uint32_t idx = slot.level * kVsmPagesPerLevel +
                                 static_cast<uint32_t>(localY) * kVsmPagesPerAxis +
                                 static_cast<uint32_t>(localX);
            m_cpuPageTable[idx] = kVsmPageValidBit | physX | (physY << 8u);
        }

        m_stats.allocatedPages = allocated;
    }

    void VirtualShadowMapPass::UploadPageTableIfDirty(CommandBuffer *cmd)
    {
        if (m_pageTableUploadedOnce && m_cpuPageTable == m_prevUploadedPageTable)
            return;

        const size_t pageTableBytes = m_cpuPageTable.size() * sizeof(uint32_t);
        if (m_pageTableUploadedOnce)
        {
            BufferBarrierInfo writeBarrier{};
            writeBarrier.buffer = m_pageTableBuffer;
            writeBarrier.stageMask = PE_STAGE_TRANSFER;
            writeBarrier.accessMask = PE_ACCESS_TRANSFER_WRITE;
            writeBarrier.size = pageTableBytes;
            cmd->BufferBarrier(writeBarrier);
        }

        cmd->CopyBufferStaged(m_pageTableBuffer, m_cpuPageTable.data(), pageTableBytes, 0);

        BufferBarrierInfo readBarrier{};
        readBarrier.buffer = m_pageTableBuffer;
        readBarrier.stageMask = PE_STAGE_FRAGMENT_SHADER | PE_STAGE_COMPUTE_SHADER;
        readBarrier.accessMask = PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ;
        readBarrier.size = pageTableBytes;
        cmd->BufferBarrier(readBarrier);

        m_prevUploadedPageTable = m_cpuPageTable;
        m_pageTableUploadedOnce = true;
    }

    bool VirtualShadowMapPass::PrepareBinLevelBuffers(CommandBuffer *cmd,
                                                      uint32_t level,
                                                      const std::vector<DirtyPage> &dirtyPages,
                                                      uint32_t frame,
                                                      Buffer *regularIndirect,
                                                      Buffer *counters)
    {
        EnsureBinBuffers();

        if (frame >= m_binDirtyPages.size() || !m_binDirtyPages[frame] ||
            frame >= m_binCounters.size() || !m_binCounters[frame] ||
            frame >= m_binIndirect.size() || !m_binIndirect[frame])
        {
            return false;
        }

        const uint32_t dirtyCount =
            std::min<uint32_t>(static_cast<uint32_t>(dirtyPages.size()), kVsmMaxDirtyPagesPerLevel);

        BufferRange dirtyRange{};
        dirtyRange.data = const_cast<DirtyPage *>(dirtyPages.data());
        dirtyRange.size = static_cast<size_t>(dirtyCount) * sizeof(DirtyPage);
        dirtyRange.offset = static_cast<size_t>(level) * kVsmMaxDirtyPagesPerLevel * sizeof(DirtyPage);
        m_binDirtyPages[frame]->Copy(1, &dirtyRange, true);
        m_binDirtyPages[frame]->Flush(dirtyRange.size, dirtyRange.offset);

        cmd->FillBuffer(m_binCounters[frame],
                        0,
                        2u * static_cast<size_t>(kVsmMaxDirtyPagesPerLevel) * sizeof(uint32_t),
                        0);

        const PeBarrierAccess compRead = PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ;
        const PeBarrierAccess compRW = PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE;

        std::vector<BufferBarrierInfo> preBarriers{
            {regularIndirect, PE_STAGE_COMPUTE_SHADER, compRead, PE_QUEUE_FAMILY_IGNORED, 0, regularIndirect->Size()},
            {counters, PE_STAGE_COMPUTE_SHADER, compRead, PE_QUEUE_FAMILY_IGNORED, 0, counters->Size()},
            {m_binCounters[frame], PE_STAGE_COMPUTE_SHADER, compRW, PE_QUEUE_FAMILY_IGNORED, 0, m_binCounters[frame]->Size()},
            {m_binIndirect[frame], PE_STAGE_COMPUTE_SHADER, compRW, PE_QUEUE_FAMILY_IGNORED, 0, m_binIndirect[frame]->Size()},
        };
        cmd->BufferBarriers(preBarriers);
        return true;
    }

    bool VirtualShadowMapPass::BinLevelDraws(CommandBuffer *cmd,
                                             uint32_t level,
                                             const std::vector<DirtyPage> &dirtyPages,
                                             uint32_t frame,
                                             Buffer *regularIndirect,
                                             Buffer *counters,
                                             bool barrierCountersForVoxels)
    {
        if (!m_binPassInfo || !m_binPassInfo->pCompShader)
            return false;

        const uint32_t maxInputDraws = m_scene->GetIndirectCapacity();
        if (maxInputDraws == 0u || !regularIndirect || !counters)
            return false;

        const auto &sets = m_binPassInfo->GetDescriptors(frame);
        if (sets.empty() || !sets[0])
            return false;

        if (!PrepareBinLevelBuffers(cmd, level, dirtyPages, frame, regularIndirect, counters))
            return false;

        cmd->BindPipeline(*m_binPassInfo, false);

        Descriptor *set = sets[0];
        set->SetBuffer(0, regularIndirect);
        set->SetBuffer(1, counters);
        set->SetBuffer(2, m_scene->GetMeshConstants());
        set->SetBuffer(3, m_scene->GetUniforms(frame));
        set->SetBuffer(4, m_binDirtyPages[frame]);
        set->SetBuffer(5, m_binCounters[frame]);
        set->SetBuffer(6, m_binIndirect[frame]);
        set->Update();
        cmd->BindDescriptors(1, &set);

        const uint32_t dirtyCount =
            std::min<uint32_t>(static_cast<uint32_t>(dirtyPages.size()), kVsmMaxDirtyPagesPerLevel);
        const uint32_t groupCount = std::clamp((maxInputDraws + 63u) / 64u, 1u, 512u);

        PushConstants_VsmBinDraws binPc{};
        binPc.levelViewProj = m_ubo.vsmViewProj[level];
        binPc.dirtyPageOffset = level * kVsmMaxDirtyPagesPerLevel;
        binPc.dirtyPageCount = dirtyCount;
        binPc.maxInputDraws = maxInputDraws;
        binPc.maxDrawsPerPage = kVsmMaxDrawsPerPage;
        binPc.dispatchStride = groupCount * 64u;

        cmd->SetConstants(binPc);
        cmd->PushConstants();
        cmd->Dispatch(groupCount, 1u, 1u);

        m_binCounters[frame]->GetTrackInfo().stageMask = PE_STAGE_COMPUTE_SHADER;
        m_binCounters[frame]->GetTrackInfo().accessMask = PE_ACCESS_SHADER_STORAGE_WRITE;
        m_binIndirect[frame]->GetTrackInfo().stageMask = PE_STAGE_COMPUTE_SHADER;
        m_binIndirect[frame]->GetTrackInfo().accessMask = PE_ACCESS_SHADER_STORAGE_WRITE;

        std::vector<BufferBarrierInfo> postBarriers{
            {regularIndirect, PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ, PE_QUEUE_FAMILY_IGNORED, 0, regularIndirect->Size()},
            {m_binIndirect[frame], PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ, PE_QUEUE_FAMILY_IGNORED, 0, m_binIndirect[frame]->Size()},
            {m_binCounters[frame], PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ, PE_QUEUE_FAMILY_IGNORED, 0, m_binCounters[frame]->Size()},
        };
        if (barrierCountersForVoxels)
            postBarriers.push_back({counters, PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ, PE_QUEUE_FAMILY_IGNORED, 0, counters->Size()});

        cmd->BufferBarriers(postBarriers);
        return true;
    }

    void VirtualShadowMapPass::RenderDirtyLevelPages(CommandBuffer *cmd,
                                                     uint32_t level,
                                                     const std::vector<DirtyPage> &dirtyPages,
                                                     uint32_t frame,
                                                     uint32_t regularCount,
                                                     bool hasVoxels,
                                                     uint32_t voxelCount)
    {
        uint32_t minPx = kVsmPagesPerAxis;
        uint32_t minPy = kVsmPagesPerAxis;
        uint32_t maxPx = 0u;
        uint32_t maxPy = 0u;
        for (const DirtyPage &dp : dirtyPages)
        {
            minPx = std::min(minPx, dp.localX);
            minPy = std::min(minPy, dp.localY);
            maxPx = std::max(maxPx, dp.localX);
            maxPy = std::max(maxPy, dp.localY);
        }

        const float invPages = 1.0f / static_cast<float>(kVsmPagesPerAxis);
        const mat4 subCrop = MakeCropMatrix(static_cast<float>(minPx) * invPages,
                                            static_cast<float>(maxPx + 1u) * invPages,
                                            static_cast<float>(minPy) * invPages,
                                            static_cast<float>(maxPy + 1u) * invPages);
        const mat4 subVP = subCrop * m_ubo.vsmViewProj[level];
        const std::array<vec4, 6> subPlanes = ExtractFrustumPlanes(subVP);

        const auto &gs = Settings::Get<SceneSettings>();
        std::array<vec4, 6> keepAll{};
        keepAll.fill(vec4(0.0f, 0.0f, 0.0f, 1.0f));
        const vec4 *planes = gs.frustum_culling ? subPlanes.data() : keepAll.data();

        m_scene->DispatchShadowCull(cmd,
                                    m_cullPassInfo.get(),
                                    planes,
                                    false,
                                    m_ubo.vsmLevelParams[level].x,
                                    {m_clusterTraversePassInfo.get(), m_clusterEmitPassInfo.get()},
                                    true);

        Attachment atlasAtt{};
        atlasAtt.image = m_physicalAtlas;
        atlasAtt.loadOp = PE_LOAD_OP_LOAD;
        atlasAtt.storeOp = PE_STORE_OP_STORE;

        Buffer *regularIndirect = m_scene->GetShadowIndirectRegular(frame);
        Buffer *voxelIndirect = m_scene->GetShadowIndirectVoxels(frame);
        Buffer *counters = m_scene->GetShadowCullCounters(frame);

        const bool drawVoxels = hasVoxels && voxelCount > 0u;
        const bool useBinning = RHII.GetCaps().indirectCount &&
                                regularCount > 0u &&
                                dirtyPages.size() > 1u &&
                                BinLevelDraws(cmd, level, dirtyPages, frame, regularIndirect, counters, drawVoxels);

        cmd->BeginPass(1, &atlasAtt, "VSM_Level_" + std::to_string(level));
        for (uint32_t p = 0u; p < dirtyPages.size(); ++p)
        {
            const DirtyPage &dp = dirtyPages[p];
            const float vx = static_cast<float>(dp.physX * kVsmPageSize);
            const float vy = static_cast<float>(dp.physY * kVsmPageSize);
            cmd->SetViewport(vx, vy, static_cast<float>(kVsmPageSize), static_cast<float>(kVsmPageSize));
            cmd->SetScissor(static_cast<int>(dp.physX * kVsmPageSize),
                            static_cast<int>(dp.physY * kVsmPageSize),
                            kVsmPageSize,
                            kVsmPageSize);

            cmd->BindPipeline(*m_clearTilePassInfo);
            cmd->Draw(3, 1, 0, 0);

            const mat4 pageCrop = MakeCropMatrix(static_cast<float>(dp.localX) * invPages,
                                                 static_cast<float>(dp.localX + 1u) * invPages,
                                                 static_cast<float>(dp.localY) * invPages,
                                                 static_cast<float>(dp.localY + 1u) * invPages);

            PushConstants_Shadows pc{};
            pc.vp = pageCrop * m_ubo.vsmViewProj[level];
            pc.jointsCount = static_cast<uint32_t>(m_scene->GetMaxJointCount());

            cmd->BindPipeline(*m_passInfo);
            cmd->SetDepthBias(gs.depth_bias[0], gs.depth_bias[1], gs.depth_bias[2]);
            cmd->SetConstants(pc);
            cmd->PushConstants();
            cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
            cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
            m_scene->BindDrawIdBuffer(cmd);

            if (regularCount > 0u)
            {
                if (useBinning && p < kVsmMaxDirtyPagesPerLevel)
                {
                    cmd->DrawIndexedIndirectCount(
                        m_binIndirect[frame],
                        static_cast<size_t>(p) * kVsmMaxDrawsPerPage * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE,
                        m_binCounters[frame],
                        static_cast<size_t>(p) * sizeof(uint32_t),
                        kVsmMaxDrawsPerPage);
                    cmd->DrawIndexedIndirectCount(
                        regularIndirect,
                        0,
                        m_binCounters[frame],
                        static_cast<size_t>(kVsmMaxDirtyPagesPerLevel + p) * sizeof(uint32_t),
                        m_scene->GetIndirectCapacity());
                }
                else
                {
                    cmd->DrawIndexedIndirectCount(regularIndirect, 0, counters, 0, m_scene->GetIndirectCapacity());
                }
            }

            if (drawVoxels)
            {
                cmd->BindPipeline(*m_voxelPassInfo);
                cmd->SetDepthBias(gs.depth_bias[0], gs.depth_bias[1], gs.depth_bias[2]);
                cmd->SetConstants(pc);
                cmd->PushConstants();
                cmd->BindIndexBuffer(m_scene->GetVoxelIndexBuffer(), 0, PE_INDEX_TYPE_UINT16);
                cmd->BindVertexBuffer(m_scene->GetVoxelVertexBuffer(), 0);
                cmd->DrawIndexedIndirectCount(voxelIndirect, 0, counters, sizeof(uint32_t), voxelCount);
            }
        }
        cmd->EndPass();
    }

    void VirtualShadowMapPass::RecordPageMarking(CommandBuffer *cmd, uint32_t frame)
    {
        if (!m_depthStencil || !m_markPagesPassInfo || !m_markPagesPassInfo->pCompShader)
            return;

        const uint32_t width = m_depthStencil->GetWidth();
        const uint32_t height = m_depthStencil->GetHeight();
        if (width == 0u || height == 0u)
            return;

        Buffer *reqBuf = m_pageRequests[frame];
        Buffer *readbackBuf = m_pageRequestsReadback[frame];
        const size_t reqBytes = static_cast<size_t>(kVsmTotalVirtualPages) * sizeof(uint32_t);

        cmd->FillBuffer(reqBuf, 0, reqBytes, 0);

        BufferBarrierInfo rwBarrier{};
        rwBarrier.buffer = reqBuf;
        rwBarrier.stageMask = PE_STAGE_COMPUTE_SHADER;
        rwBarrier.accessMask = PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE;
        rwBarrier.size = reqBytes;
        cmd->BufferBarrier(rwBarrier);

        cmd->BindPipeline(*m_markPagesPassInfo);
        cmd->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

        BufferTrackInfo &reqTrack = reqBuf->GetTrackInfo();
        reqTrack.stageMask = PE_STAGE_COMPUTE_SHADER;
        reqTrack.accessMask = PE_ACCESS_SHADER_STORAGE_WRITE;

        BufferBarrierInfo readBarrier{};
        readBarrier.buffer = reqBuf;
        readBarrier.stageMask = PE_STAGE_TRANSFER;
        readBarrier.accessMask = PE_ACCESS_TRANSFER_READ;
        readBarrier.size = reqBytes;
        cmd->BufferBarrier(readBarrier);

        cmd->CopyBuffer(reqBuf, readbackBuf, reqBytes, 0, 0);

        readbackBuf->GetTrackInfo().stageMask = PE_STAGE_TRANSFER;
        readbackBuf->GetTrackInfo().accessMask = PE_ACCESS_TRANSFER_WRITE;
        BufferBarrierInfo hostRead{};
        hostRead.buffer = readbackBuf;
        hostRead.stageMask = PE_STAGE_HOST;
        hostRead.accessMask = PE_ACCESS_MEMORY_READ;
        hostRead.size = reqBytes;
        hostRead.queueFamilyIndex = readbackBuf->GetTrackInfo().queueFamilyIndex;
        cmd->BufferBarrier(hostRead);

        m_requestsRecorded[frame] = true;
        if (frame < m_recordedGridGeneration.size())
            m_recordedGridGeneration[frame] = m_gridGeneration;
        if (frame < m_recordedOriginX.size() && frame < m_recordedOriginY.size())
        {
            m_recordedOriginX[frame] = m_originPageX;
            m_recordedOriginY[frame] = m_originPageY;
        }
    }

    void VirtualShadowMapPass::ExecutePass(CommandBuffer *cmd)
    {
        PE_ERROR_IF(m_scene == nullptr, "Scene was not set");

        if (!HasLiveResources())
        {
            m_scene = nullptr;
            return;
        }

        const uint64_t rhiFrame = RHII.GetFrameCounter();
        if (m_lastExecuteFrameCounter != ~0ull && rhiFrame != m_lastExecuteFrameCounter + 1u)
        {
            std::fill(m_requestsRecorded.begin(), m_requestsRecorded.end(), false);
            ++m_gridGeneration;
        }
        m_lastExecuteFrameCounter = rhiFrame;

        ++m_frameCounter;
        m_stats.enabled = true;

        const uint32_t frame = RHII.GetFrameIndex();
        const uint64_t fullInvVersion = m_scene->GetShadowFullInvalidationVersion();
        const uint64_t transformVersion = m_scene->GetTransformVersion();

        const bool fullInvalidate = m_pendingFullInvalidate ||
                                    !m_cacheInitialized ||
                                    fullInvVersion != m_lastFullInvalidationVersion;
        if (m_pendingGridChanged)
            ++m_gridGeneration;
        m_pendingGridChanged = false;
        m_pendingFullInvalidate = false;

        if (fullInvalidate)
        {
            (void)m_scene->ConsumeDirtyShadowBounds();
            InvalidateCache(m_lightDir,
                            m_pendingDepthCenterZ,
                            m_pendingShadowDistance,
                            m_pendingDepthBias,
                            m_pendingShadowLodBias,
                            m_pendingClusterErrorPixels,
                            m_pendingClusterGeometry,
                            m_pendingLodEnabled,
                            m_pendingLodBias,
                            m_pendingLodDistances,
                            fullInvVersion,
                            transformVersion);
        }
        else if (transformVersion != m_lastTransformVersion)
        {
            const std::vector<AABB> dirtyBounds = m_scene->ConsumeDirtyShadowBounds();
            InvalidatePagesInBounds(dirtyBounds);
            m_lastTransformVersion = transformVersion;
        }

        const bool invalidate = fullInvalidate;

        cmd->BeginDebugRegion("VirtualShadowMapPass");

        if (m_scene->GetMeshCount() == 0u)
        {
            std::fill(m_cpuPageTable.begin(), m_cpuPageTable.end(), 0u);
            m_stats.allocatedPages = 0u;
            m_stats.dirtyPagesLastFrame = 0u;
            m_stats.cachedHitsLastFrame = 0u;
            m_cpuPageTableDirty = true;
            UploadPageTableIfDirty(cmd);

            if (m_atlasNeedsFullClear)
            {
                cmd->ClearDepthStencils({m_physicalAtlas});
                m_atlasNeedsFullClear = false;
            }

            if (frame < m_requestsRecorded.size())
                m_requestsRecorded[frame] = false;

            cmd->EndDebugRegion();
            m_scene = nullptr;
            return;
        }

        ProcessPageRequests(frame, invalidate);

        const bool tableChanged = m_cpuPageTableDirty || !m_pageTableUploadedOnce;
        if (m_cpuPageTableDirty)
        {
            RebuildCpuPageTable();
            m_cpuPageTableDirty = false;
        }

        if (tableChanged)
            UploadPageTableIfDirty(cmd);

        if (m_atlasNeedsFullClear)
        {
            cmd->ClearDepthStencils({m_physicalAtlas});
            m_atlasNeedsFullClear = false;
        }

        const uint32_t arenaBase = m_scene->GetArenaSlotBase();
        const bool voxelBuffersReady = m_scene->HasArenaVoxels() &&
                                       m_scene->GetVoxelVertexBuffer() &&
                                       m_scene->GetVoxelIndexBuffer();
        const bool voxelPipelineReady = m_voxelPassInfo && m_voxelPassInfo->pVertShader;
        const bool hasVoxels = voxelBuffersReady && voxelPipelineReady;
        const uint32_t meshCount = m_scene->GetMeshCount();
        const uint32_t regularCount = hasVoxels ? arenaBase : meshCount;
        const uint32_t voxelCount = hasVoxels ? meshCount - arenaBase : 0u;

        for (uint32_t level = 0; level < kVsmClipmapCount; ++level)
        {
            if (m_dirtyPagesByLevel[level].empty())
                continue;

            RenderDirtyLevelPages(cmd, level, m_dirtyPagesByLevel[level], frame, regularCount, hasVoxels, voxelCount);
        }

        RecordPageMarking(cmd, frame);

        PE_PROFILE_COUNTER("VSM/PagesAllocated", m_stats.allocatedPages);
        PE_PROFILE_COUNTER("VSM/PagesPhysical", m_stats.physicalPages);
        PE_PROFILE_COUNTER("VSM/PagesDirty", m_stats.dirtyPagesLastFrame);
        PE_PROFILE_COUNTER("VSM/PagesCachedHits", m_stats.cachedHitsLastFrame);
        PE_PROFILE_COUNTER("VSM/PageRendersTotal", m_stats.totalPageRenders);
        PE_PROFILE_COUNTER("VSM/Invalidations", m_stats.invalidations);

        cmd->EndDebugRegion();
        m_scene = nullptr;
    }

    void VirtualShadowMapPass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;

        m_depthStencil = RequireActiveSceneRendererHost().GetDepthStencilTarget("depthStencil");
        EnsurePerFrameBuffers();
    }

    void VirtualShadowMapPass::Destroy()
    {
        CommandBuffer::ClearFramebufferCache();

        Image::Destroy(m_physicalAtlas);
        Buffer::Destroy(m_pageTableBuffer);
        DestroyPerFrameBuffers();

        auto destroyCompute = [](std::shared_ptr<PassInfo> &info)
        {
            if (!info)
                return;
            Shader::Destroy(info->pCompShader);
            info.reset();
        };

        if (m_passInfo)
            m_passInfo->DestroyShaders();

        if (m_voxelPassInfo)
        {
            Shader::Destroy(m_voxelPassInfo->pVertShader);
            m_voxelPassInfo.reset();
        }

        if (m_clearTilePassInfo)
        {
            Shader::Destroy(m_clearTilePassInfo->pVertShader);
            m_clearTilePassInfo.reset();
        }

        destroyCompute(m_markPagesPassInfo);
        destroyCompute(m_cullPassInfo);
        destroyCompute(m_binPassInfo);
        destroyCompute(m_clusterTraversePassInfo);
        destroyCompute(m_clusterEmitPassInfo);

        for (PhysicalPageSlot &slot : m_physicalSlots)
            slot = {};
        m_worldKeyToSlot.clear();
        m_cpuPageTable.clear();
        m_prevUploadedPageTable.clear();
        m_pendingMisses.clear();
        m_pendingMisses.shrink_to_fit();
        m_queuedMissKeys = {};
        for (std::vector<DirtyPage> &levelPages : m_dirtyPagesByLevel)
        {
            levelPages.clear();
            levelPages.shrink_to_fit();
        }

        m_frameCounter = 0u;
        m_lastExecuteFrameCounter = ~0ull;
        m_gridGeneration = 0u;
        m_lastFullInvalidationVersion = ~0ull;
        m_lastTransformVersion = ~0ull;
        m_cachedDepthBias = {0.0f, 0.0f, 0.0f};
        m_pendingDepthBias = {0.0f, 0.0f, 0.0f};
        m_cachedShadowLodBias = -1.0f;
        m_pendingShadowLodBias = -1.0f;
        m_cachedClusterErrorPixels = -1.0f;
        m_pendingClusterErrorPixels = -1.0f;
        m_cachedClusterGeometry = false;
        m_pendingClusterGeometry = false;
        m_cachedLodEnabled = false;
        m_pendingLodEnabled = false;
        m_cachedLodBias = -1.0f;
        m_pendingLodBias = -1.0f;
        m_cachedLodDistances = {0.0f, 0.0f, 0.0f};
        m_pendingLodDistances = {0.0f, 0.0f, 0.0f};
        m_cacheInitialized = false;
        m_pendingFullInvalidate = false;
        m_pendingGridChanged = false;
        m_atlasNeedsFullClear = true;
        m_pageTableUploadedOnce = false;
        m_cpuPageTableDirty = true;
        m_stats = {};
        m_depthStencil = nullptr;
        m_scene = nullptr;
    }
} // namespace pe
