#include "VirtualShadowMapPass.h"
#include "ShadowPass.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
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
#include "Scene/Material.h"
#include "Scene/MeshConstants.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    namespace
    {
        inline constexpr uint32_t kMaxDirtyPagesPerFrame = 64u;
        static_assert(kMaxDirtyPagesPerFrame <= kVsmMaxDirtyPagesPerLevel,
                      "Dirty page budget per frame must not exceed per-level bin capacity");

        struct PushConstants_VsmBinDraws
        {
            mat4 levelViewProj;
            uint32_t dirtyPageOffset;
            uint32_t dirtyPageCount;
            uint32_t maxInputDraws;
            uint32_t maxDrawsPerPage;
            uint32_t dispatchStride;
            uint32_t counterIndex;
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
                                           const std::string &shaderPath,
                                           const std::vector<Define> &vertDefines = {},
                                           const std::string &fragShaderPath = {})
        {
            const auto &gs = Settings::Get<SceneSettings>();
            info.name = name;
            info.pVertShader = Shader::Create({.sourcePath = shaderPath,
                                               .entryPoint = "mainVS",
                                               .stage = PE_SHADER_STAGE_VERTEX,
                                               .defines = vertDefines});
            if (!fragShaderPath.empty())
            {
                info.pFragShader = Shader::Create({.sourcePath = fragShaderPath,
                                                   .entryPoint = "mainPS",
                                                   .stage = PE_SHADER_STAGE_FRAGMENT,
                                                   .defines = vertDefines});
            }
            else
            {
                info.pFragShader = nullptr;
            }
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

        void ConfigureComputePassInfo(std::shared_ptr<PassInfo> &info,
                                      const std::string &name,
                                      const std::string &shaderPath,
                                      const std::vector<Define> &defines = {})
        {
            if (!info)
                info = std::make_shared<PassInfo>();

            info->name = name;
            info->pCompShader = Shader::Create({.sourcePath = shaderPath,
                                                .entryPoint = "mainCS",
                                                .stage = PE_SHADER_STAGE_COMPUTE,
                                                .defines = defines});
            info->Update();
        }

        void RetireAndResetPassInfo(std::shared_ptr<PassInfo> &info)
        {
            if (!info)
                return;

            CommandBuffer::RetirePipelines(*info);
            info->DestroyShaders();
            info.reset();
        }

        bool IsMeshVsmAlphaCut(const Mesh &mesh)
        {
            if (mesh.renderType == RenderType::AlphaCut)
                return true;

            const int baseSlot = static_cast<int>(TextureType::BaseColor);
            const float baseAlpha = mesh.materialInstance
                                        ? mesh.materialInstance->GetBaseColorFactor().a
                                        : (mesh.material ? mesh.material->baseColorFactor.a : 1.0f);
            Image *baseImg = mesh.materialInstance
                                 ? mesh.materialInstance->GetTexture(baseSlot)
                                 : (mesh.material ? mesh.material->textures[baseSlot].get() : nullptr);
            const bool zeroAlpha = baseImg && baseImg->HasZeroAlpha();

            return baseAlpha <= 0.0f || zeroAlpha;
        }

        float MeshWpoPad(const Mesh &mesh)
        {
            const uint32_t mode = mesh.materialInstance
                                      ? mesh.materialInstance->GetWpoMode()
                                      : (mesh.material ? mesh.material->wpoMode : 0u);
            if (mode == 0u)
                return 0.0f;

            const float amp = mesh.materialInstance
                                  ? mesh.materialInstance->GetWpoAmplitude()
                                  : (mesh.material ? mesh.material->wpoAmplitude : 0.0f);
            return (std::abs(amp) > 1e-6f) ? std::abs(amp) : 0.0f;
        }

        float NodeWpoPad(const Scene &scene, const NodeId *node)
        {
            float pad = 0.0f;
            for (int meshIdx : scene.GetMeshRefs(node))
            {
                if (!scene.IsValidMeshIndex(meshIdx))
                    continue;

                pad = std::max(pad, MeshWpoPad(scene.GetMesh(meshIdx)));
            }
            return pad;
        }

        bool IsValidAabb(const AABB &box)
        {
            const bool finiteMin =
                std::isfinite(box.min.x) && std::isfinite(box.min.y) && std::isfinite(box.min.z);
            const bool finiteMax =
                std::isfinite(box.max.x) && std::isfinite(box.max.y) && std::isfinite(box.max.z);
            const bool ordered =
                box.min.x <= box.max.x && box.min.y <= box.max.y && box.min.z <= box.max.z;

            return finiteMin && finiteMax && ordered;
        }

        bool AabbApproxEqual(const AABB &a, const AABB &b)
        {
            constexpr float kEps = 1e-4f;
            const vec3 dMin = glm::abs(a.min - b.min);
            const vec3 dMax = glm::abs(a.max - b.max);

            return dMin.x <= kEps && dMin.y <= kEps && dMin.z <= kEps &&
                   dMax.x <= kEps && dMax.y <= kEps && dMax.z <= kEps;
        }

        bool IsShadowCasterRenderType(RenderType rt)
        {
            return rt != RenderType::Transmission &&
                   rt != RenderType::Lines &&
                   rt != RenderType::SpriteOutline &&
                   rt != RenderType::Additive &&
                   rt != RenderType::UnlitAlpha;
        }

        bool AabbIntersectsFrustumPlanes(const AABB &aabb, const std::array<vec4, 6> &planes)
        {
            for (const vec4 &p : planes)
            {
                const vec3 positive(p.x >= 0.0f ? aabb.max.x : aabb.min.x,
                                    p.y >= 0.0f ? aabb.max.y : aabb.min.y,
                                    p.z >= 0.0f ? aabb.max.z : aabb.min.z);
                if (glm::dot(vec3(p), positive) + p.w < 0.0f)
                    return false;
            }

            return true;
        }

        bool ComputeCasterLevelPageRange(const AABB &aabb,
                                         const mat4 &levelVP,
                                         uint32_t pagesPerAxis,
                                         uint32_t virtualSize,
                                         bool isPerspective,
                                         uint32_t &outMinPx,
                                         uint32_t &outMaxPx,
                                         uint32_t &outMinPy,
                                         uint32_t &outMaxPy)
        {
            if (isPerspective)
            {
                const std::array<vec4, 6> planes = ExtractFrustumPlanes(levelVP);
                if (!AabbIntersectsFrustumPlanes(aabb, planes))
                    return false;
            }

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

            float minU = 1e30f;
            float minV = 1e30f;
            float maxU = -1e30f;
            float maxV = -1e30f;
            float minZ = 1e30f;
            float maxZ = -1e30f;
            bool anyValid = false;

            for (const vec3 &c : corners)
            {
                const vec4 clip = levelVP * vec4(c, 1.0f);
                if (isPerspective && clip.w <= 1e-4f)
                {
                    // AABB passed frustum plane test and straddles the eye plane: cover all pages conservatively.
                    outMinPx = 0u;
                    outMaxPx = pagesPerAxis - 1u;
                    outMinPy = 0u;
                    outMaxPy = pagesPerAxis - 1u;
                    return true;
                }

                if (std::abs(clip.w) < 1e-6f)
                    continue;

                const float invW = 1.0f / clip.w;
                const float ndcX = clip.x * invW;
                const float ndcY = clip.y * invW;
                const float ndcZ = clip.z * invW;
                const float u = ndcX * 0.5f + 0.5f;
                const float v = ndcY * 0.5f + 0.5f;

                minU = std::min(minU, u);
                minV = std::min(minV, v);
                maxU = std::max(maxU, u);
                maxV = std::max(maxV, v);
                minZ = std::min(minZ, ndcZ);
                maxZ = std::max(maxZ, ndcZ);
                anyValid = true;
            }

            if (!anyValid)
                return false;

            const float padUV = 1.5f / static_cast<float>(virtualSize);
            minU -= padUV;
            minV -= padUV;
            maxU += padUV;
            maxV += padUV;

            if (maxU < 0.0f || minU > 1.0f || maxV < 0.0f || minV > 1.0f || maxZ < 0.0f || minZ > 1.0f)
                return false;

            const int32_t maxIdx = static_cast<int32_t>(pagesPerAxis) - 1;
            const float pagesF = static_cast<float>(pagesPerAxis);
            outMinPx = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(std::floor(minU * pagesF)), 0, maxIdx));
            outMaxPx = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(std::floor(maxU * pagesF)), 0, maxIdx));
            outMinPy = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(std::floor(minV * pagesF)), 0, maxIdx));
            outMaxPy = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(std::floor(maxV * pagesF)), 0, maxIdx));
            return true;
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

        atlasDesc.name = "VsmStaticPhysicalAtlas";
        m_staticPhysicalAtlas = Image::Create(atlasDesc);
        m_staticPhysicalAtlas->SetClearColor(atlasDesc.clearColor);
        m_staticPhysicalAtlas->CreateRTV();
        m_staticPhysicalAtlas->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);

        m_pageTableBuffer = Buffer::Create({
            .size = static_cast<size_t>(kVsmTotalPageTableEntries) * sizeof(uint32_t),
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
            .name = "VsmPageTable",
        });

        m_cpuPageTable.assign(kVsmTotalPageTableEntries, 0u);
        m_prevUploadedPageTable.clear();
        m_lastExecuteFrameCounter = ~0ull;
        m_pageRemovalVersion = 1ull;
        m_staticMaskVersion = 1ull;
        m_lastReqScanHits = 0u;
        m_spotCache = {};
        m_pendingSpotInvalidate.fill(false);
        m_pointCache = {};
        m_pendingPointInvalidate.fill(false);
        m_alphaCutPresenceGeoVersion = ~0ull;
        m_alphaCutPresenceFullInvVersion = ~0ull;
        m_alphaCutPresenceMeshConstantsVersion = ~0ull;
        m_hasAlphaCutCasters = false;
        m_dynamicScanCursor.fill(0u);
        m_cacheInitialized = false;
        m_pendingFullInvalidate = false;
        m_pendingSceneInvalidated = false;
        m_pendingGridChanged = false;
        m_atlasNeedsFullClear = true;
        m_pageTableUploadedOnce = false;
        m_cpuPageTableDirty = true;
        m_stats = {};
        m_stats.physicalPages = kVsmPhysicalPageCount;
        m_scene = nullptr;
    }

    void VirtualShadowMapPass::UpdatePassInfo()
    {
        const std::string shadowsVsPath = Path::RuntimeAssets + "Shaders/Shadows/ShadowsVS.hlsl";
        const std::string alphaCutPsPath = Path::RuntimeAssets + "Shaders/Shadows/VsmAlphaCutPS.hlsl";

        // Generated-mask casters (ShadowPass::ShadowMasksEnabled): the alpha-cut pipelines leave their eligible
        // triangles to m_masks / m_dynamicMasks.
        m_maskEnabled = SceneUsesOpenPBR() && !SceneUsesWebProfile();
        std::vector<Define> alphaCutDefines{Define{"PE_VSM_ALPHA_CUT", "1"}};
        if (m_maskEnabled)
        {
            alphaCutDefines.push_back(Define{"PE_GENERATED_MASK", "1"});
            alphaCutDefines.push_back(Define{"VISIBILITY", "1"});
        }

        std::vector<Define> alphaCutPullDefines = alphaCutDefines;
        alphaCutPullDefines.push_back(Define{"PE_CLUSTER_VERTEX_PULL", "1"});

        ConfigureShadowRasterPassInfo(*m_passInfo, "vsm_shadows_pipeline", shadowsVsPath);

        if (!SceneUsesWebProfile())
        {
            if (!m_clusterPullPassInfo)
                m_clusterPullPassInfo = std::make_shared<PassInfo>();

            ConfigureShadowRasterPassInfo(*m_clusterPullPassInfo,
                                          "vsm_shadows_cluster_pull_pipeline",
                                          shadowsVsPath,
                                          {Define{"PE_CLUSTER_VERTEX_PULL", "1"}});

            if (!m_alphaCutClusterPullPassInfo)
                m_alphaCutClusterPullPassInfo = std::make_shared<PassInfo>();

            ConfigureShadowRasterPassInfo(*m_alphaCutClusterPullPassInfo,
                                          "vsm_alphacut_shadows_cluster_pull_pipeline",
                                          shadowsVsPath,
                                          alphaCutPullDefines,
                                          alphaCutPsPath);

            if (!m_dynamicClusterPullPassInfo)
                m_dynamicClusterPullPassInfo = std::make_shared<PassInfo>();

            ConfigureShadowRasterPassInfo(*m_dynamicClusterPullPassInfo,
                                          "vsm_dynamic_shadows_cluster_pull_pipeline",
                                          shadowsVsPath,
                                          {Define{"PE_CLUSTER_VERTEX_PULL", "1"}});

            if (!m_dynamicAlphaCutClusterPullPassInfo)
                m_dynamicAlphaCutClusterPullPassInfo = std::make_shared<PassInfo>();

            ConfigureShadowRasterPassInfo(*m_dynamicAlphaCutClusterPullPassInfo,
                                          "vsm_dynamic_alphacut_shadows_cluster_pull_pipeline",
                                          shadowsVsPath,
                                          alphaCutPullDefines,
                                          alphaCutPsPath);
        }
        else
        {
            RetireAndResetPassInfo(m_clusterPullPassInfo);
            RetireAndResetPassInfo(m_alphaCutClusterPullPassInfo);
            RetireAndResetPassInfo(m_dynamicClusterPullPassInfo);
            RetireAndResetPassInfo(m_dynamicAlphaCutClusterPullPassInfo);
        }

        if (!m_alphaCutPassInfo)
            m_alphaCutPassInfo = std::make_shared<PassInfo>();

        ConfigureShadowRasterPassInfo(*m_alphaCutPassInfo,
                                      "vsm_alphacut_shadows_pipeline",
                                      shadowsVsPath,
                                      alphaCutDefines,
                                      alphaCutPsPath);

        if (!m_dynamicPassInfo)
            m_dynamicPassInfo = std::make_shared<PassInfo>();

        ConfigureShadowRasterPassInfo(*m_dynamicPassInfo, "vsm_dynamic_shadows_pipeline", shadowsVsPath);

        if (!m_dynamicAlphaCutPassInfo)
            m_dynamicAlphaCutPassInfo = std::make_shared<PassInfo>();

        ConfigureShadowRasterPassInfo(*m_dynamicAlphaCutPassInfo,
                                      "vsm_dynamic_alphacut_shadows_pipeline",
                                      shadowsVsPath,
                                      alphaCutDefines,
                                      alphaCutPsPath);

        if (!m_copyTilePassInfo)
            m_copyTilePassInfo = std::make_shared<PassInfo>();

        m_copyTilePassInfo->name = "vsm_copy_tile_pipeline";
        m_copyTilePassInfo->pVertShader = Shader::Create({
            .sourcePath = Path::RuntimeAssets + "Shaders/Common/Quad.hlsl",
            .entryPoint = "mainVS",
            .stage = PE_SHADER_STAGE_VERTEX,
            .defines = std::vector<Define>{},
        });
        m_copyTilePassInfo->pFragShader = Shader::Create({
            .sourcePath = Path::RuntimeAssets + "Shaders/Utilities/RTDepthResolvePS.hlsl",
            .entryPoint = "mainPS",
            .stage = PE_SHADER_STAGE_FRAGMENT,
            .defines = std::vector<Define>{},
        });
        m_copyTilePassInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        m_copyTilePassInfo->cullMode = PE_CULL_MODE_NONE;
        m_copyTilePassInfo->depthFormat = RHII.GetDepthFormat();
        m_copyTilePassInfo->depthTestEnable = true;
        m_copyTilePassInfo->depthWriteEnable = true;
        m_copyTilePassInfo->depthCompareOp = PE_COMPARE_OP_ALWAYS;
        m_copyTilePassInfo->Update();

        if (!m_voxelPassInfo)
            m_voxelPassInfo = std::make_shared<PassInfo>();
        ConfigureShadowRasterPassInfo(*m_voxelPassInfo,
                                      "vsm_shadows_voxel_pipeline",
                                      Path::RuntimeAssets + "Shaders/Voxel/VoxelShadowVS.hlsl");

        ConfigureComputePassInfo(m_markPagesPassInfo,
                                 "vsm_mark_pages_pipeline",
                                 Path::RuntimeAssets + "Shaders/Compute/VsmMarkPagesCS.hlsl");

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

        const std::string cullCsPath = Path::RuntimeAssets + "Shaders/Compute/ShadowCullCS.hlsl";
        const std::vector<Define> vsmAlphaDefines{Define{"VSM_ALPHA_CUT", "1"}};
        ConfigureComputePassInfo(m_cullPassInfo, "vsm_shadow_cull_pipeline", cullCsPath, vsmAlphaDefines);
        ConfigureComputePassInfo(m_dynamicCullPassInfo, "vsm_dynamic_shadow_cull_pipeline", cullCsPath, vsmAlphaDefines);

        const std::string binCsPath = Path::RuntimeAssets + "Shaders/Compute/VsmBinDrawsCS.hlsl";
        ConfigureComputePassInfo(m_binOpaquePassInfo, "vsm_bin_draws_opaque_pipeline", binCsPath);
        ConfigureComputePassInfo(m_binAlphaCutPassInfo, "vsm_bin_draws_alphacut_pipeline", binCsPath);
        ConfigureComputePassInfo(m_dynamicBinOpaquePassInfo, "vsm_dynamic_bin_draws_opaque_pipeline", binCsPath);
        ConfigureComputePassInfo(m_dynamicBinAlphaCutPassInfo, "vsm_dynamic_bin_draws_alphacut_pipeline", binCsPath);

        const std::string traverseCsPath = Path::RuntimeAssets + "Shaders/Compute/ClusterBvhTraverseCS.hlsl";
        ConfigureComputePassInfo(m_clusterTraversePassInfo, "vsm_cluster_bvh_traverse_pipeline", traverseCsPath);
        ConfigureComputePassInfo(m_dynamicClusterTraversePassInfo,
                                 "vsm_dynamic_cluster_bvh_traverse_pipeline",
                                 traverseCsPath);

        const std::string emitCsPath = Path::RuntimeAssets + "Shaders/Compute/ClusterEmitCS.hlsl";
        const std::vector<Define> shadowEmitDefines{Define{"SHADOW", "1"}, Define{"VSM_ALPHA_CUT", "1"}};
        ConfigureComputePassInfo(m_clusterEmitPassInfo, "vsm_cluster_emit_pipeline", emitCsPath, shadowEmitDefines);
        ConfigureComputePassInfo(m_dynamicClusterEmitPassInfo,
                                 "vsm_dynamic_cluster_emit_pipeline",
                                 emitCsPath,
                                 shadowEmitDefines);

        m_masks.Rebuild();
        m_dynamicMasks.Rebuild();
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

        const size_t reqBytes = static_cast<size_t>(kVsmRequestBufferCount) * sizeof(uint32_t);
        m_uniforms.resize(swapCount, nullptr);
        m_pageRequests.resize(swapCount, nullptr);
        m_pageRequestsReadback.resize(swapCount, nullptr);
        m_requestsRecorded.assign(swapCount, false);
        m_recordedGridGeneration.assign(swapCount, 0ull);
        m_recordedPageRemovalVersion.assign(swapCount, 0ull);
        m_recordedOriginX.assign(swapCount, {});
        m_recordedOriginY.assign(swapCount, {});
        m_recordedSpotOwnerGenerations.assign(swapCount, {});
        m_recordedSpotProjectionGenerations.assign(swapCount, {});
        m_recordedPointOwnerGenerations.assign(swapCount, {});
        m_recordedPointProjectionGenerations.assign(swapCount, {});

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
        DestroyAlphaCutBinBuffers();
        DestroyStaticMeshConstants();
        DestroyDynamicMeshConstants();
        m_pageRequestsReadback.clear();
        m_requestsRecorded.clear();
        m_recordedGridGeneration.clear();
        m_recordedPageRemovalVersion.clear();
        m_recordedOriginX.clear();
        m_recordedOriginY.clear();
        m_recordedSpotOwnerGenerations.clear();
        m_recordedSpotProjectionGenerations.clear();
        m_recordedPointOwnerGenerations.clear();
        m_recordedPointProjectionGenerations.clear();
    }

    void VirtualShadowMapPass::DestroyStaticMeshConstants()
    {
        for (Buffer *&buf : m_staticMeshConstants)
            Buffer::Destroy(buf);

        m_staticMeshConstants.clear();
        m_staticMcSyncedVersion.clear();
    }

    void VirtualShadowMapPass::DestroyDynamicMeshConstants()
    {
        for (Buffer *&buf : m_dynamicMeshConstants)
            Buffer::Destroy(buf);

        m_dynamicMeshConstants.clear();
        m_dynamicMcSyncedVersion.clear();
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

        // Reserve two halves: [0..kVsmClipmapCount) for static pages and [kVsmClipmapCount..2*kVsmClipmapCount)
        // for dynamic composite pages so CPU uploads never clobber an in-flight static bin dispatch.
        const size_t dirtyPagesBytes =
            2u * static_cast<size_t>(kVsmClipmapCount) * kVsmMaxDirtyPagesPerLevel * sizeof(DirtyPage);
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

    void VirtualShadowMapPass::EnsureAlphaCutBinBuffers()
    {
        const uint32_t swapCount = RHII.GetSwapchainImageCount();
        if (m_binAlphaCutCounters.size() == swapCount && m_binAlphaCutIndirect.size() == swapCount)
            return;

        DestroyAlphaCutBinBuffers();

        const size_t countersBytes = 2u * static_cast<size_t>(kVsmMaxDirtyPagesPerLevel) * sizeof(uint32_t);
        const size_t indirectBytes = static_cast<size_t>(kVsmMaxDirtyPagesPerLevel) *
                                     kVsmMaxAlphaCutDrawsPerPage *
                                     PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;

        m_binAlphaCutCounters.resize(swapCount, nullptr);
        m_binAlphaCutIndirect.resize(swapCount, nullptr);

        for (uint32_t i = 0; i < swapCount; ++i)
        {
            m_binAlphaCutCounters[i] = Buffer::Create({
                .size = countersBytes,
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER |
                         PE_BUFFER_USAGE_INDIRECT_BUFFER |
                         PE_BUFFER_USAGE_TRANSFER_DST,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "VsmBinAlphaCutCounters_" + std::to_string(i),
            });

            m_binAlphaCutIndirect[i] = Buffer::Create({
                .size = indirectBytes,
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER |
                         PE_BUFFER_USAGE_INDIRECT_BUFFER |
                         PE_BUFFER_USAGE_TRANSFER_DST,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "VsmBinAlphaCutIndirect_" + std::to_string(i),
            });
        }
    }

    void VirtualShadowMapPass::DestroyAlphaCutBinBuffers()
    {
        for (Buffer *&counters : m_binAlphaCutCounters)
            Buffer::Destroy(counters);

        m_binAlphaCutCounters.clear();

        for (Buffer *&indirect : m_binAlphaCutIndirect)
            Buffer::Destroy(indirect);

        m_binAlphaCutIndirect.clear();
    }

    void VirtualShadowMapPass::CreateUniforms(CommandBuffer *cmd)
    {
        (void)cmd;
        EnsurePerFrameBuffers();
    }

    std::vector<PassInfo *> VirtualShadowMapPass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> passInfos{m_passInfo.get()};
        auto append = [&passInfos](const std::shared_ptr<PassInfo> &info)
        {
            if (info)
                passInfos.push_back(info.get());
        };

        append(m_clusterPullPassInfo);
        append(m_alphaCutPassInfo);
        append(m_alphaCutClusterPullPassInfo);
        append(m_dynamicPassInfo);
        append(m_dynamicClusterPullPassInfo);
        append(m_dynamicAlphaCutPassInfo);
        append(m_dynamicAlphaCutClusterPullPassInfo);
        append(m_copyTilePassInfo);
        append(m_voxelPassInfo);
        append(m_markPagesPassInfo);
        append(m_clearTilePassInfo);
        append(m_cullPassInfo);
        append(m_dynamicCullPassInfo);
        append(m_binOpaquePassInfo);
        append(m_binAlphaCutPassInfo);
        append(m_dynamicBinOpaquePassInfo);
        append(m_dynamicBinAlphaCutPassInfo);
        append(m_clusterTraversePassInfo);
        append(m_dynamicClusterTraversePassInfo);
        append(m_clusterEmitPassInfo);
        append(m_dynamicClusterEmitPassInfo);
        m_masks.AppendPassInfos(passInfos);
        m_dynamicMasks.AppendPassInfos(passInfos);
        return passInfos;
    }

    // ShadowPass::SyncMaskModules for the VSM: the alpha-cut pipelines follow the effective generated-mask route.
    void VirtualShadowMapPass::SyncMaskModules(Scene &scene, bool enabled)
    {
        if (!enabled)
        {
            m_masks.Clear();
            m_dynamicMasks.Clear();
            return;
        }

        if (m_maskEnabled != (SceneUsesOpenPBR() && !SceneUsesWebProfile()))
        {
            for (PassInfo *info : GetPassInfos())
            {
                if (info)
                {
                    CommandBuffer::RetirePipelines(*info);
                    info->DestroyShaders();
                }
            }

            UpdatePassInfo();
        }

        m_masks.Sync(scene, true);
        m_dynamicMasks.Sync(scene, true);
    }

    bool VirtualShadowMapPass::HasLiveResources() const
    {
        const uint32_t swapCount = RHII.GetSwapchainImageCount();
        const bool baseReady = m_physicalAtlas && m_staticPhysicalAtlas && m_pageTableBuffer;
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

    void VirtualShadowMapPass::BindScene(PassInfo &info, Scene &scene, uint32_t frame, Buffer *meshConstants)
    {
        const auto &sets = info.GetDescriptors(frame);
        if (sets.empty() || !sets[0])
            return;

        Descriptor *set = sets[0];
        set->SetBuffer(0, scene.GetUniforms(frame));
        set->SetBuffer(1, meshConstants ? meshConstants : scene.GetMeshConstants());
        if (set->HasBinding(2))
            set->SetBuffer(2, scene.GetIndirectAll());
        if (set->HasBinding(3))
            set->SetBuffer(3, scene.GetOpenPBRSkinningBinding(frame));
        Buffer *fallback = scene.GetBuffer();
        if (set->HasBinding(5))
            set->SetBuffer(5, fallback);
        if (set->HasBinding(6))
            set->SetBuffer(6, scene.GetClusterPositionBuffer() ? scene.GetClusterPositionBuffer() : fallback);
        if (set->HasBinding(7))
            set->SetBuffer(7, scene.GetClusterAttributeBuffer() ? scene.GetClusterAttributeBuffer() : fallback);
        if (set->HasBinding(8))
        {
            if (Buffer *lodUbo = scene.UpdateLodUniforms(frame))
                set->SetBuffer(8, lodUbo);
        }
        set->Update();
    }

    void VirtualShadowMapPass::BindAlphaCutScene(PassInfo &info, Scene &scene, uint32_t frame, Buffer *meshConstants)
    {
        BindScene(info, scene, frame, meshConstants);

        const auto &sets = info.GetDescriptors(frame);
        if (sets.size() > 1 && sets[1])
        {
            sets[1]->SetBuffer(0, meshConstants ? meshConstants : scene.GetMeshConstants());
            sets[1]->SetSampler(1, scene.GetDefaultSampler());
            sets[1]->Update();
        }
    }

    // The page's alpha-cut casters through their generated mask modules: the page's bin and its overflow replay when
    // BinBucketDraws binned the level, else the level's whole culled list.
    void VirtualShadowMapPass::DrawMaskCasters(CommandBuffer *cmd,
                                               const OpenPBRMask &masks,
                                               const mat4 &vp,
                                               uint32_t frame,
                                               uint32_t page,
                                               bool binned,
                                               Buffer *alphaCutIndirect,
                                               Buffer *counters) const
    {
        const uint32_t capacity = m_scene->GetIndirectCapacity();
        if (!binned)
        {
            masks.Draw(cmd, *m_scene, alphaCutIndirect, counters, 3u, capacity, true, &vp);
            return;
        }

        const size_t binOffset = static_cast<size_t>(page) *
                                 kVsmMaxAlphaCutDrawsPerPage *
                                 PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        masks.Draw(cmd,
                   *m_scene,
                   m_binAlphaCutIndirect[frame],
                   m_binAlphaCutCounters[frame],
                   page,
                   kVsmMaxAlphaCutDrawsPerPage,
                   true,
                   &vp,
                   binOffset);
        masks.Draw(cmd,
                   *m_scene,
                   alphaCutIndirect,
                   m_binAlphaCutCounters[frame],
                   kVsmMaxDirtyPagesPerLevel + page,
                   capacity,
                   true,
                   &vp);
    }

    void VirtualShadowMapPass::UpdateFrameDescriptors(uint32_t frame, Scene *scene)
    {
        if (scene &&
            scene->GetMeshCount() > 0 &&
            scene->GetUniforms(frame) &&
            scene->GetMeshConstants() &&
            m_voxelPassInfo &&
            m_voxelPassInfo->pVertShader)
        {
            BindScene(*m_voxelPassInfo, *scene, frame, scene->GetMeshConstants());
        }

        if (m_copyTilePassInfo && m_copyTilePassInfo->pFragShader && m_staticPhysicalAtlas)
        {
            const auto &sets = m_copyTilePassInfo->GetDescriptors(frame);
            if (!sets.empty() && sets[0])
            {
                Descriptor *set = sets[0];
                set->SetImageView(0, m_staticPhysicalAtlas->GetSRV());
                set->Update();
            }
        }

        if (m_markPagesPassInfo &&
            m_markPagesPassInfo->pCompShader &&
            m_depthStencil &&
            frame < m_uniforms.size() &&
            m_uniforms[frame] &&
            frame < m_pageRequests.size() &&
            m_pageRequests[frame] &&
            m_pageTableBuffer)
        {
            const auto &sets = m_markPagesPassInfo->GetDescriptors(frame);
            if (!sets.empty() && sets[0])
            {
                Descriptor *set = sets[0];
                set->SetImageView(0, m_depthStencil->GetSRV());
                set->SetBuffer(1, m_uniforms[frame]);
                set->SetBuffer(2, m_pageRequests[frame]);
                if (set->HasBinding(3))
                    set->SetBuffer(3, m_pageTableBuffer);
                set->Update();
            }
        }
    }

    void VirtualShadowMapPass::UpdateDescriptorSets()
    {
        if (!HasLiveResources())
            return;

        EnsurePerFrameBuffers();

        Scene *scene = GetActiveScene();
        const uint32_t swapCount = RHII.GetSwapchainImageCount();
        for (uint32_t frame = 0u; frame < swapCount; ++frame)
            UpdateFrameDescriptors(frame, scene);
    }

    VirtualShadowMapPass::ClusterPullDecision VirtualShadowMapPass::EvaluateClusterPull(
        float texelSizeWorld,
        const PassInfo *cullPass,
        const PassInfo *traversePass,
        const PassInfo *emitPass,
        const PassInfo *pullOpaquePass,
        const PassInfo *pullAlphaCutPass,
        bool needsAlphaCut) const
    {
        ClusterPullDecision decision{};
        if (!m_scene)
            return decision;

        const auto &gs = Settings::Get<SceneSettings>();
        const uint32_t frame = RHII.GetFrameIndex();
        const ClusterCullPipelines clusterPipelines{
            const_cast<PassInfo *>(traversePass),
            const_cast<PassInfo *>(emitPass),
        };
        const bool canTraverse = gs.shadow_lod_bias > 0.0f &&
                                 texelSizeWorld > 0.0f &&
                                 cullPass &&
                                 cullPass->pCompShader &&
                                 m_scene->IsClusterTraversalActive(frame, clusterPipelines);
        if (!canTraverse)
            return decision;

        const bool hasStreamed = m_scene->HasClusterStreamedVertices();
        if (!hasStreamed)
        {
            decision.runClusterTraversal = true;
            return decision;
        }

        if (!m_scene->GetClusterPositionBuffer() || !m_scene->GetClusterAttributeBuffer())
            return decision;

        const bool pullOpaqueReady = pullOpaquePass && pullOpaquePass->pVertShader;
        const bool pullAlphaReady =
            !needsAlphaCut ||
            (pullAlphaCutPass && pullAlphaCutPass->pVertShader && pullAlphaCutPass->pFragShader);
        if (pullOpaqueReady && pullAlphaReady)
        {
            decision.runClusterTraversal = true;
            decision.useClusterPull = true;
        }

        return decision;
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

        // Keep outer clipmap (level 5) wide enough to cover +/-shadow_distance around the camera,
        // with a 32 m L0 floor (3.9 mm texels, 0.5 m pages) so dense courtyards never saturate the
        // 1,024-page physical atlas and thrash visible tiles.
        const float level0Width = std::max(32.0f,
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
        m_pendingSceneInvalidated = m_pendingSceneInvalidated || !m_cacheInitialized || sceneInvalidated;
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
        m_ubo.vsmPointNormalBias = std::abs(gs.shadow_normal_bias);
        m_ubo.vsmPointFilterRadius = std::max(0.0f, gs.shadow_filter_radius);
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

    const mat4 &VirtualShadowMapPass::LevelViewProj(uint32_t level) const
    {
        if (level < kVsmClipmapCount)
            return m_ubo.vsmViewProj[level];

        if (level < kVsmPointLevelBase)
            return m_ubo.vsmSpotViewProj[level - kVsmSpotLevelBase];

        return m_ubo.vsmPointFaceViewProj[level - kVsmPointLevelBase];
    }

    uint32_t VirtualShadowMapPass::LevelPagesPerAxis(uint32_t level) const
    {
        if (level < kVsmClipmapCount)
            return kVsmPagesPerAxis;

        if (level < kVsmPointLevelBase)
            return kVsmSpotPagesPerAxis;

        return kVsmPointPagesPerAxis;
    }

    uint32_t VirtualShadowMapPass::LevelVirtualSize(uint32_t level) const
    {
        if (level < kVsmClipmapCount)
            return kVsmVirtualSize;

        if (level < kVsmPointLevelBase)
            return kVsmSpotVirtualSize;

        return kVsmPointVirtualSize;
    }

    uint32_t VirtualShadowMapPass::LevelPageTableOffset(uint32_t level) const
    {
        if (level < kVsmClipmapCount)
            return level * kVsmPagesPerLevel;

        if (level < kVsmPointLevelBase)
            return kVsmTotalVirtualPages + (level - kVsmSpotLevelBase) * kVsmSpotPagesPerLevel;

        return kVsmPointPageTableOffset + (level - kVsmPointLevelBase) * kVsmPointPagesPerLevel;
    }

    int32_t VirtualShadowMapPass::LevelOriginX(uint32_t level) const
    {
        return level < kVsmClipmapCount ? m_originPageX[level] : 0;
    }

    int32_t VirtualShadowMapPass::LevelOriginY(uint32_t level) const
    {
        return level < kVsmClipmapCount ? m_originPageY[level] : 0;
    }

    float VirtualShadowMapPass::LevelTexelSizeWorld(uint32_t level) const
    {
        if (level < kVsmClipmapCount)
            return m_ubo.vsmLevelParams[level].x;

        if (level < kVsmPointLevelBase)
            return m_spotCache[level - kVsmSpotLevelBase].texelSizeWorld;

        const uint32_t pointSlot = (level - kVsmPointLevelBase) / kVsmPointFacesPerLight;
        return m_pointCache[pointSlot].texelSizeWorld;
    }

    void VirtualShadowMapPass::CalculateSpotLights(Scene *scene)
    {
        std::array<SpotLightCacheState, kVsmMaxSpotLights> nextStates{};
        uint32_t spotCount = 0u;

        if (scene)
        {
            uint32_t gpuSpotIndex = 0u;
            for (const SceneSpotLight &sl : scene->GetSpotLights())
            {
                if (sl.nodeId && !scene->IsNodeHierarchyEnabled(sl.nodeId))
                    continue;

                const uint32_t currentGpuIndex = gpuSpotIndex++;
                if (spotCount >= kVsmMaxSpotLights)
                    continue;

                const float intensity = sl.color.w;
                const float range = sl.position.w;
                const float rawOuterDeg = sl.params.x + sl.params.y;
                if (intensity <= 0.0f || range <= 1e-3f || rawOuterDeg <= 0.0f)
                    continue;

                const vec3 pos = vec3(sl.position);
                const glm::quat rot(sl.rotation.w, sl.rotation.x, sl.rotation.y, sl.rotation.z);
                vec3 dir = rot * vec3(0.0f, 0.0f, -1.0f);
                const float dirLen = glm::length(dir);
                dir = (dirLen > 1e-6f) ? (dir / dirLen) : vec3(0.0f, -1.0f, 0.0f);

                const float outerHalfDeg = std::clamp(rawOuterDeg, 1.0f, 89.0f);
                const float fovy = glm::radians(outerHalfDeg * 2.0f);
                const float nearPlane = std::min(std::clamp(range * 0.005f, 0.02f, 0.25f), range * 0.5f);
                constexpr float kSpotUpPoleThreshold = 0.95f;
                const vec3 spotUp = std::abs(glm::dot(dir, vec3(0.0f, 1.0f, 0.0f))) > kSpotUpPoleThreshold
                                        ? vec3(0.0f, 0.0f, 1.0f)
                                        : vec3(0.0f, 1.0f, 0.0f);

                const mat4 spotView = lookAt(pos, pos + dir, spotUp);
                const mat4 spotProj = perspective(fovy, 1.0f, nearPlane, range);
                const float midRangeWidth = 2.0f * (range * 0.5f) * std::tan(glm::radians(outerHalfDeg));

                SpotLightCacheState &dst = nextStates[spotCount];
                dst.active = true;
                dst.gpuSpotIndex = currentGpuIndex;
                dst.nodeId = sl.nodeId;
                dst.position = pos;
                dst.direction = dir;
                dst.outerHalfAngleDeg = outerHalfDeg;
                dst.range = range;
                dst.viewProj = spotProj * spotView;
                dst.texelSizeWorld = midRangeWidth / static_cast<float>(kVsmSpotVirtualSize);
                ++spotCount;
            }
        }

        m_ubo.vsmSpotCount = spotCount;

        for (uint32_t s = 0u; s < kVsmMaxSpotLights; ++s)
        {
            SpotLightCacheState &next = nextStates[s];
            SpotLightCacheState &prev = m_spotCache[s];
            next.nodeRevision = next.nodeId ? next.nodeId->revision : 0u;
            const bool differentNode = next.nodeId != prev.nodeId || next.nodeRevision != prev.nodeRevision;
            const bool differentAnonymousLight = !next.nodeId && next.gpuSpotIndex != prev.gpuSpotIndex;
            const bool ownerChanged = next.active != prev.active ||
                                      (next.active && (differentNode || differentAnonymousLight));
            constexpr float kSpotUpPoleThreshold = 0.95f;
            const float moveDist = glm::length(next.position - prev.position);
            const float dirDelta = glm::length(next.direction - prev.direction);
            const float dirDot = glm::dot(next.direction, prev.direction);
            const bool upBasisFlipped =
                (std::abs(prev.direction.y) > kSpotUpPoleThreshold) !=
                (std::abs(next.direction.y) > kSpotUpPoleThreshold);
            const float angleDelta = std::abs(next.outerHalfAngleDeg - prev.outerHalfAngleDeg);
            const float rangeDelta = std::abs(next.range - prev.range);
            const float prevNearPlane = std::min(std::clamp(prev.range * 0.005f, 0.02f, 0.25f), prev.range * 0.5f);
            const float nearTexelWorld =
                (2.0f * prevNearPlane * std::tan(glm::radians(prev.outerHalfAngleDeg))) /
                static_cast<float>(kVsmSpotVirtualSize);
            const float posEps = std::clamp(nearTexelWorld * 0.25f, 1e-6f, 1e-4f);
            const float rangeEps = std::max(prev.range * 1e-5f, 1e-4f);
            const bool projectionChanged = next.active &&
                                           prev.active &&
                                           (moveDist > posEps ||
                                            dirDelta > 1e-4f ||
                                            upBasisFlipped ||
                                            angleDelta > 1e-3f ||
                                            rangeDelta > rangeEps);
            const float posThreshold = std::max(next.range * 0.1f, 0.5f);
            const bool discontinuousMove = next.active &&
                                           prev.active &&
                                           (moveDist > posThreshold ||
                                            dirDot < 0.9659f ||
                                            upBasisFlipped ||
                                            angleDelta > 5.0f ||
                                            rangeDelta > std::max(prev.range * 0.2f, 0.5f));

            if (ownerChanged || projectionChanged)
            {
                next.ownerGeneration = prev.ownerGeneration + (ownerChanged || discontinuousMove);
                next.projectionGeneration = prev.projectionGeneration + 1ull;
                m_pendingSpotInvalidate[s] = true;
                prev = next;
            }
            else if (next.active)
            {
                prev.gpuSpotIndex = next.gpuSpotIndex;
            }

            if (prev.active)
            {
                const float biasScale = std::max(prev.range / static_cast<float>(kVsmSpotVirtualSize), 0.002f);
                m_ubo.vsmSpotParams[s] = vec4(static_cast<float>(prev.gpuSpotIndex),
                                              prev.range,
                                              biasScale,
                                              1.0f);
                m_ubo.vsmSpotViewProj[s] = prev.viewProj;
            }
            else
            {
                m_ubo.vsmSpotParams[s] = vec4(0.0f);
                m_ubo.vsmSpotViewProj[s] = mat4(1.0f);
            }
        }
    }

    void VirtualShadowMapPass::InvalidateSpotSlot(uint32_t spotSlot)
    {
        const uint32_t spotLevel = kVsmClipmapCount + spotSlot;
        bool erasedAny = false;

        for (uint32_t i = 0u; i < kVsmPhysicalPageCount; ++i)
        {
            PhysicalPageSlot &slot = m_physicalSlots[i];
            if (!slot.occupied || slot.level != spotLevel)
                continue;

            m_worldKeyToSlot.erase(WorldPageKey{slot.level, slot.worldPageX, slot.worldPageY});
            slot = {};
            erasedAny = true;
        }

        if (erasedAny)
        {
            ++m_stats.invalidations;
            ++m_pageRemovalVersion;
            m_cpuPageTableDirty = true;
        }
    }

    void VirtualShadowMapPass::CalculatePointLights(Scene *scene, Camera *camera)
    {
        static const std::array<vec3, kVsmPointFacesPerLight> kCubeDirs = {
            vec3(1.0f, 0.0f, 0.0f),
            vec3(-1.0f, 0.0f, 0.0f),
            vec3(0.0f, 1.0f, 0.0f),
            vec3(0.0f, -1.0f, 0.0f),
            vec3(0.0f, 0.0f, 1.0f),
            vec3(0.0f, 0.0f, -1.0f),
        };
        static const std::array<vec3, kVsmPointFacesPerLight> kCubeUps = {
            vec3(0.0f, 1.0f, 0.0f),
            vec3(0.0f, 1.0f, 0.0f),
            vec3(0.0f, 0.0f, -1.0f),
            vec3(0.0f, 0.0f, 1.0f),
            vec3(0.0f, 1.0f, 0.0f),
            vec3(0.0f, 1.0f, 0.0f),
        };

        struct PointCandidate
        {
            uint32_t gpuIndex = 0u;
            const NodeId *nodeId = nullptr;
            vec3 position = vec3(0.f);
            float range = 0.f;
            float distSq = 0.f;
        };

        std::vector<PointCandidate> candidates;
        if (scene)
        {
            const vec3 camPos = camera ? camera->GetPosition() : vec3(0.f);
            uint32_t gpuPointIndex = 0u;

            for (const ScenePointLight &pl : scene->GetPointLights())
            {
                if (pl.nodeId && !scene->IsNodeHierarchyEnabled(pl.nodeId))
                    continue;

                const uint32_t currentGpuIndex = gpuPointIndex++;
                const float intensity = pl.color.w;
                const float range = pl.position.w;
                if (intensity <= 0.0f || range <= 1e-3f)
                    continue;

                const vec3 pos = vec3(pl.position);
                const vec3 diff = pos - camPos;
                candidates.push_back({currentGpuIndex, pl.nodeId, pos, range, glm::dot(diff, diff)});
            }
        }

        std::sort(candidates.begin(),
                  candidates.end(),
                  [](const PointCandidate &a, const PointCandidate &b)
                  {
                      if (a.distSq != b.distSq)
                          return a.distSq < b.distSq;

                      return a.gpuIndex < b.gpuIndex;
                  });

        if (candidates.size() > kVsmMaxPointLights)
            candidates.resize(kVsmMaxPointLights);

        std::array<PointLightCacheState, kVsmMaxPointLights> nextStates{};
        std::array<bool, kVsmMaxPointLights> slotTaken{};
        std::vector<size_t> unassignedCandidates;

        // Keep existing point lights pinned to their previous slots to prevent cache churn when distances cross.
        for (size_t c = 0; c < candidates.size(); ++c)
        {
            bool matched = false;
            for (uint32_t p = 0u; p < kVsmMaxPointLights; ++p)
            {
                if (slotTaken[p] || !m_pointCache[p].active)
                    continue;

                const bool sameOwner = (m_pointCache[p].nodeId != nullptr && candidates[c].nodeId != nullptr)
                                           ? (m_pointCache[p].nodeId == candidates[c].nodeId)
                                           : (m_pointCache[p].nodeId == candidates[c].nodeId &&
                                              m_pointCache[p].gpuPointIndex == candidates[c].gpuIndex);
                if (sameOwner)
                {
                    slotTaken[p] = true;
                    nextStates[p].active = true;
                    nextStates[p].gpuPointIndex = candidates[c].gpuIndex;
                    nextStates[p].nodeId = candidates[c].nodeId;
                    nextStates[p].position = candidates[c].position;
                    nextStates[p].range = candidates[c].range;
                    matched = true;
                    break;
                }
            }

            if (!matched)
                unassignedCandidates.push_back(c);
        }

        for (size_t c : unassignedCandidates)
        {
            for (uint32_t p = 0u; p < kVsmMaxPointLights; ++p)
            {
                if (slotTaken[p])
                    continue;

                slotTaken[p] = true;
                nextStates[p].active = true;
                nextStates[p].gpuPointIndex = candidates[c].gpuIndex;
                nextStates[p].nodeId = candidates[c].nodeId;
                nextStates[p].position = candidates[c].position;
                nextStates[p].range = candidates[c].range;
                break;
            }
        }

        uint32_t activeSlotBound = 0u;
        for (uint32_t p = 0u; p < kVsmMaxPointLights; ++p)
        {
            PointLightCacheState &dst = nextStates[p];
            if (dst.active)
            {
                const float nearPlane = std::min(std::clamp(dst.range * 0.005f, 0.02f, 0.25f), dst.range * 0.5f);
                const mat4 faceProj = perspective(glm::radians(90.0f), 1.0f, nearPlane, dst.range);
                for (uint32_t f = 0u; f < kVsmPointFacesPerLight; ++f)
                {
                    const mat4 faceView = lookAt(dst.position, dst.position + kCubeDirs[f], kCubeUps[f]);
                    dst.faceViewProj[f] = faceProj * faceView;
                }

                dst.texelSizeWorld = dst.range / static_cast<float>(kVsmPointVirtualSize);
                activeSlotBound = p + 1u;
            }

            PointLightCacheState &prev = m_pointCache[p];
            dst.nodeRevision = dst.nodeId ? dst.nodeId->revision : 0u;
            const bool differentNode = dst.nodeId != prev.nodeId || dst.nodeRevision != prev.nodeRevision;
            const bool differentAnonymousLight = !dst.nodeId && dst.gpuPointIndex != prev.gpuPointIndex;
            const bool ownerChanged = dst.active != prev.active ||
                                      (dst.active && (differentNode || differentAnonymousLight));
            const float moveDist = glm::length(dst.position - prev.position);
            const float rangeDelta = std::abs(dst.range - prev.range);
            const float prevNearPlane = std::min(std::clamp(prev.range * 0.005f, 0.02f, 0.25f), prev.range * 0.5f);
            const float nearTexelWorld = (2.0f * prevNearPlane) / static_cast<float>(kVsmPointVirtualSize);
            const float posEps = std::clamp(nearTexelWorld * 0.25f, 1e-6f, 1e-4f);
            const float rangeEps = std::max(prev.range * 1e-5f, 1e-4f);
            const bool projectionChanged = dst.active &&
                                           prev.active &&
                                           (moveDist > posEps || rangeDelta > rangeEps);
            const float posThreshold = std::max(dst.range * 0.1f, 0.5f);
            const bool discontinuousMove = dst.active &&
                                           prev.active &&
                                           (moveDist > posThreshold ||
                                            rangeDelta > std::max(prev.range * 0.2f, 0.5f));

            if (ownerChanged || projectionChanged)
            {
                dst.ownerGeneration = prev.ownerGeneration + (ownerChanged || discontinuousMove);
                dst.projectionGeneration = prev.projectionGeneration + 1ull;
                m_pendingPointInvalidate[p] = true;
                prev = dst;
            }
            else if (dst.active)
            {
                prev.gpuPointIndex = dst.gpuPointIndex;
            }

            if (prev.active)
            {
                const float biasScale = std::max(prev.texelSizeWorld, 0.002f);
                m_ubo.vsmPointPosRange[p] = vec4(prev.position, prev.range);
                m_ubo.vsmPointParams[p] = vec4(static_cast<float>(prev.gpuPointIndex),
                                               biasScale,
                                               1.0f,
                                               0.0f);
                for (uint32_t f = 0u; f < kVsmPointFacesPerLight; ++f)
                    m_ubo.vsmPointFaceViewProj[p * kVsmPointFacesPerLight + f] = prev.faceViewProj[f];
            }
            else
            {
                m_ubo.vsmPointPosRange[p] = vec4(0.0f);
                m_ubo.vsmPointParams[p] = vec4(0.0f);
                for (uint32_t f = 0u; f < kVsmPointFacesPerLight; ++f)
                    m_ubo.vsmPointFaceViewProj[p * kVsmPointFacesPerLight + f] = mat4(1.0f);
            }
        }

        m_ubo.vsmPointLightCount = activeSlotBound;
    }

    void VirtualShadowMapPass::InvalidatePointSlot(uint32_t pointSlot)
    {
        const uint32_t faceBegin = kVsmPointLevelBase + pointSlot * kVsmPointFacesPerLight;
        const uint32_t faceEnd = faceBegin + kVsmPointFacesPerLight;
        bool erasedAny = false;

        for (uint32_t i = 0u; i < kVsmPhysicalPageCount; ++i)
        {
            PhysicalPageSlot &slot = m_physicalSlots[i];
            if (!slot.occupied || slot.level < faceBegin || slot.level >= faceEnd)
                continue;

            m_worldKeyToSlot.erase(WorldPageKey{slot.level, slot.worldPageX, slot.worldPageY});
            slot = {};
            erasedAny = true;
        }

        if (erasedAny)
        {
            ++m_stats.invalidations;
            ++m_pageRemovalVersion;
            m_cpuPageTableDirty = true;
        }
    }

    void VirtualShadowMapPass::RefreshAlphaCutCasterPresence()
    {
        if (!m_scene)
        {
            m_hasAlphaCutCasters = false;
            return;
        }

        const uint64_t geoVersion = m_scene->GetGeometryVersion();
        const uint64_t fullInvVersion = m_scene->GetShadowFullInvalidationVersion();
        const uint64_t meshConstantsVersion = m_scene->GetMeshConstantsVersion();
        if (geoVersion == m_alphaCutPresenceGeoVersion &&
            fullInvVersion == m_alphaCutPresenceFullInvVersion &&
            meshConstantsVersion == m_alphaCutPresenceMeshConstantsVersion)
        {
            return;
        }

        m_alphaCutPresenceGeoVersion = geoVersion;
        m_alphaCutPresenceFullInvVersion = fullInvVersion;
        m_alphaCutPresenceMeshConstantsVersion = meshConstantsVersion;
        m_hasAlphaCutCasters = false;

        for (const Mesh &mesh : m_scene->GetMeshes())
        {
            if (!mesh.live || mesh.indexCount == 0u || !IsShadowCasterRenderType(mesh.renderType))
                continue;

            if (mesh.material && !mesh.material->castShadows)
                continue;

            if (IsMeshVsmAlphaCut(mesh))
            {
                m_hasAlphaCutCasters = true;
                break;
            }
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
        CalculateSpotLights(scene);
        CalculatePointLights(scene, camera);

        const uint32_t frame = RHII.GetFrameIndex();
        BufferRange range{};
        range.data = &m_ubo;
        range.size = sizeof(VsmUniforms);
        range.offset = 0;
        m_uniforms[frame]->Copy(1, &range, false);

        UpdateFrameDescriptors(frame, scene);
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
        ++m_pageRemovalVersion;
        ++m_staticMaskVersion;
        m_lastReqScanHits = 0u;
        m_dynamicScanCursor.fill(0u);
        m_cacheInitialized = true;
        m_atlasNeedsFullClear = true;
        m_cpuPageTableDirty = true;
        ++m_stats.invalidations;
    }

    void VirtualShadowMapPass::RebuildDynamicNodeTracking()
    {
        if (!m_scene)
            return;

        const uint32_t nodeCount = m_scene->GetNodeCount();
        m_nodeIsDynamic.assign(nodeCount, 0u);
        m_nodePrevVisible.assign(nodeCount, 0u);
        m_nodeLastAabb.assign(nodeCount, AABB{});

        for (uint32_t ni = 0u; ni < nodeCount; ++ni)
        {
            const NodeId *node = m_scene->GetNodeId(ni);
            if (!node || !m_scene->IsNodeHierarchyEnabled(node))
                continue;

            const NodeRuntime &rt = m_scene->GetNodeRuntime(node);
            if (rt.gpuPending)
                continue;

            const float wpoPad = NodeWpoPad(*m_scene, node);
            AABB paddedAabb = rt.worldAABB;
            if (wpoPad > 0.0f && IsValidAabb(paddedAabb))
            {
                paddedAabb.min -= vec3(wpoPad);
                paddedAabb.max += vec3(wpoPad);
            }

            m_nodePrevVisible[ni] = rt.gpuData.renderVisible != 0u ? 1u : 0u;
            m_nodeLastAabb[ni] = paddedAabb;

            bool isDynamic = (rt.gpuData.worldMatrix != rt.gpuData.previousWorldMatrix) || (wpoPad > 0.0f);
            if (!isDynamic)
            {
                for (int meshIdx : m_scene->GetMeshRefs(node))
                {
                    if (m_scene->IsValidMeshIndex(meshIdx) && m_scene->GetMesh(meshIdx).skinned)
                    {
                        isDynamic = true;
                        break;
                    }
                }
            }

            if (isDynamic)
                m_nodeIsDynamic[ni] = 1u;
        }

        RebuildDynamicSlots();
    }

    void VirtualShadowMapPass::RebuildDynamicSlots()
    {
        m_dynamicNodeIndices.clear();
        m_dynamicSlotList.clear();

        if (!m_scene)
            return;

        const uint32_t nodeCount = static_cast<uint32_t>(m_nodeIsDynamic.size());
        const uint32_t meshCount = m_scene->GetMeshCount();
        for (uint32_t ni = 0u; ni < nodeCount; ++ni)
        {
            if (m_nodeIsDynamic[ni] == 0u)
                continue;

            const NodeId *node = m_scene->GetNodeId(ni);
            if (!node || !m_scene->IsNodeHierarchyEnabled(node))
                continue;

            const NodeRuntime &rt = m_scene->GetNodeRuntime(node);
            if (rt.gpuPending)
                continue;

            const auto &refs = m_scene->GetMeshRefs(node);
            if (refs.empty())
                continue;

            m_dynamicNodeIndices.push_back(ni);
            for (uint32_t refSlot = 0u; refSlot < static_cast<uint32_t>(refs.size()); ++refSlot)
            {
                const uint32_t slot = m_scene->GetMeshRefIndirectSlot(node, refSlot);
                if (slot != UINT32_MAX && slot < meshCount)
                    m_dynamicSlotList.push_back(slot);
            }
        }

        ++m_staticMaskVersion;
    }

    void VirtualShadowMapPass::ProcessTransformUpdates()
    {
        const std::vector<AABB> dirtyBounds = m_scene->ConsumeDirtyShadowBounds();
        const uint32_t nodeCount = m_scene->GetNodeCount();
        if (nodeCount < m_nodeIsDynamic.size())
        {
            InvalidatePagesInBounds(dirtyBounds, true);
            RebuildDynamicNodeTracking();
            return;
        }

        if (nodeCount > m_nodeIsDynamic.size())
        {
            m_nodeIsDynamic.resize(nodeCount, 0u);
            m_nodePrevVisible.resize(nodeCount, 0u);
            m_nodeLastAabb.resize(nodeCount, AABB{});
        }

        std::vector<AABB> staticInvalidationBounds;
        std::vector<AABB> dynamicInvalidationBounds;
        std::vector<AABB> matchedDynamicBounds;
        bool dynamicSetChanged = false;

        for (uint32_t ni = 0u; ni < nodeCount; ++ni)
        {
            const NodeId *node = m_scene->GetNodeId(ni);
            if (!node || !m_scene->IsNodeHierarchyEnabled(node) || m_scene->GetNodeRuntime(node).gpuPending)
            {
                if (m_nodePrevVisible[ni] != 0u)
                {
                    if (IsValidAabb(m_nodeLastAabb[ni]))
                        staticInvalidationBounds.push_back(m_nodeLastAabb[ni]);
                    m_nodePrevVisible[ni] = 0u;
                }
                continue;
            }

            const NodeRuntime &rt = m_scene->GetNodeRuntime(node);
            const float wpoPad = NodeWpoPad(*m_scene, node);
            const bool hasWpo = (wpoPad > 0.0f);
            AABB curAabb = rt.worldAABB;
            if (hasWpo && IsValidAabb(curAabb))
            {
                curAabb.min -= vec3(wpoPad);
                curAabb.max += vec3(wpoPad);
            }

            const bool moved = (rt.gpuData.worldMatrix != rt.gpuData.previousWorldMatrix);
            const uint8_t vis = rt.gpuData.renderVisible != 0u ? 1u : 0u;
            const bool visChanged = (vis != m_nodePrevVisible[ni]);
            const bool aabbValid = IsValidAabb(curAabb);
            const bool prevAabbValid = IsValidAabb(m_nodeLastAabb[ni]);
            const bool aabbChanged = aabbValid && (!prevAabbValid || !AabbApproxEqual(curAabb, m_nodeLastAabb[ni]));

            if (m_nodeIsDynamic[ni] == 0u)
            {
                if (!moved && !visChanged && !hasWpo)
                    continue;

                m_nodeIsDynamic[ni] = 1u;
                dynamicSetChanged = true;

                if (prevAabbValid)
                {
                    staticInvalidationBounds.push_back(m_nodeLastAabb[ni]);
                    matchedDynamicBounds.push_back(m_nodeLastAabb[ni]);
                }
                if (aabbValid)
                {
                    staticInvalidationBounds.push_back(curAabb);
                    matchedDynamicBounds.push_back(curAabb);
                }

                m_nodePrevVisible[ni] = vis;
                m_nodeLastAabb[ni] = curAabb;
            }
            else if (moved || visChanged || aabbChanged)
            {
                if (prevAabbValid)
                {
                    dynamicInvalidationBounds.push_back(m_nodeLastAabb[ni]);
                    matchedDynamicBounds.push_back(m_nodeLastAabb[ni]);
                }
                if (aabbValid)
                {
                    dynamicInvalidationBounds.push_back(curAabb);
                    matchedDynamicBounds.push_back(curAabb);
                }

                m_nodePrevVisible[ni] = vis;
                m_nodeLastAabb[ni] = curAabb;
            }
        }

        for (const AABB &b : dirtyBounds)
        {
            const bool alreadyMatched = std::any_of(matchedDynamicBounds.begin(),
                                                    matchedDynamicBounds.end(),
                                                    [&](const AABB &m)
                                                    { return AabbApproxEqual(b, m); });
            if (!alreadyMatched)
                staticInvalidationBounds.push_back(b);
        }

        if (!staticInvalidationBounds.empty())
        {
            InvalidatePagesInBounds(staticInvalidationBounds, true);
            ++m_staticMaskVersion;
        }

        if (!dynamicInvalidationBounds.empty())
            InvalidatePagesInBounds(dynamicInvalidationBounds, false);

        if (dynamicSetChanged)
            RebuildDynamicSlots();
    }

    void VirtualShadowMapPass::InvalidateWpoDynamicPages()
    {
        if (!m_scene || m_dynamicNodeIndices.empty())
            return;

        struct WpoEntry
        {
            AABB bounds;
            float pad = 0.0f;
        };

        std::vector<WpoEntry> wpoEntries;
        for (uint32_t ni : m_dynamicNodeIndices)
        {
            const NodeId *node = m_scene->GetNodeId(ni);
            if (!node || !m_scene->IsNodeHierarchyEnabled(node))
                continue;

            const NodeRuntime &rt = m_scene->GetNodeRuntime(node);
            if (rt.gpuPending || rt.gpuData.renderVisible == 0u)
                continue;

            const float wpoPad = NodeWpoPad(*m_scene, node);
            if (wpoPad <= 0.0f || !IsValidAabb(rt.worldAABB))
                continue;

            AABB padded = rt.worldAABB;
            padded.min -= vec3(wpoPad);
            padded.max += vec3(wpoPad);
            wpoEntries.push_back({padded, wpoPad});
        }

        if (wpoEntries.empty())
            return;

        std::array<std::vector<uint32_t>, kVsmTotalLevels> occupiedPerLevel;
        for (uint32_t i = 0u; i < kVsmPhysicalPageCount; ++i)
        {
            const PhysicalPageSlot &slot = m_physicalSlots[i];
            if (slot.occupied && slot.staticValid && !slot.dynamicDirty && slot.level < kVsmTotalLevels)
                occupiedPerLevel[slot.level].push_back(i);
        }

        for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
        {
            std::vector<uint32_t> &levelSlots = occupiedPerLevel[level];
            if (levelSlots.empty())
                continue;

            // Keep near clipmaps (L0/L1) animating every frame; stagger coarser clipmaps where world texels
            // are large so animated foliage/curtains stay smooth without redundant full-atlas re-composites.
            if (level < kVsmClipmapCount && level >= 2u)
            {
                const uint32_t stride = 1u << (level - 1u);
                if ((m_frameCounter & (stride - 1u)) != 0u)
                    continue;
            }

            const uint32_t pagesPerAxis = LevelPagesPerAxis(level);
            const uint32_t virtualSize = LevelVirtualSize(level);
            const bool isPerspective = (level >= kVsmClipmapCount);
            const float minResolvablePad = isPerspective ? 0.0f : (LevelTexelSizeWorld(level) * 0.5f);
            const int64_t originX = static_cast<int64_t>(LevelOriginX(level));
            const int64_t originY = static_cast<int64_t>(LevelOriginY(level));

            for (const WpoEntry &entry : wpoEntries)
            {
                if (entry.pad < minResolvablePad)
                    continue;

                uint32_t localMinPx = 0u;
                uint32_t localMaxPx = 0u;
                uint32_t localMinPy = 0u;
                uint32_t localMaxPy = 0u;
                if (!ComputeCasterLevelPageRange(entry.bounds,
                                                 LevelViewProj(level),
                                                 pagesPerAxis,
                                                 virtualSize,
                                                 isPerspective,
                                                 localMinPx,
                                                 localMaxPx,
                                                 localMinPy,
                                                 localMaxPy))
                {
                    continue;
                }

                const int64_t worldMinPx = originX + static_cast<int64_t>(localMinPx);
                const int64_t worldMaxPx = originX + static_cast<int64_t>(localMaxPx);
                const int64_t worldMinPy = originY + static_cast<int64_t>(localMinPy);
                const int64_t worldMaxPy = originY + static_cast<int64_t>(localMaxPy);

                for (size_t idx = levelSlots.size(); idx > 0; --idx)
                {
                    const uint32_t slotIndex = levelSlots[idx - 1u];
                    PhysicalPageSlot &slot = m_physicalSlots[slotIndex];
                    const int64_t wx = static_cast<int64_t>(slot.worldPageX);
                    const int64_t wy = static_cast<int64_t>(slot.worldPageY);
                    if (wx < worldMinPx || wx > worldMaxPx || wy < worldMinPy || wy > worldMaxPy)
                        continue;

                    slot.dynamicDirty = true;
                    levelSlots[idx - 1u] = levelSlots.back();
                    levelSlots.pop_back();
                }
            }
        }
    }

    void VirtualShadowMapPass::InvalidatePagesInBounds(const std::vector<AABB> &bounds, bool staticInvalidate)
    {
        if (bounds.empty())
            return;

        std::array<std::vector<uint32_t>, kVsmTotalLevels> occupiedPerLevel;
        for (uint32_t i = 0; i < kVsmPhysicalPageCount; ++i)
        {
            const PhysicalPageSlot &slot = m_physicalSlots[i];
            if (slot.occupied && slot.level < kVsmTotalLevels)
                occupiedPerLevel[slot.level].push_back(i);
        }

        bool invalidatedAny = false;
        bool removedAny = false;

        for (const AABB &aabb : bounds)
        {
            for (uint32_t level = 0; level < kVsmTotalLevels; ++level)
            {
                std::vector<uint32_t> &levelSlots = occupiedPerLevel[level];
                if (levelSlots.empty())
                    continue;

                const uint32_t pagesPerAxis = LevelPagesPerAxis(level);
                const uint32_t virtualSize = LevelVirtualSize(level);
                const bool isPerspective = (level >= kVsmClipmapCount);

                uint32_t localMinPx = 0u;
                uint32_t localMaxPx = 0u;
                uint32_t localMinPy = 0u;
                uint32_t localMaxPy = 0u;
                if (!ComputeCasterLevelPageRange(aabb,
                                                 LevelViewProj(level),
                                                 pagesPerAxis,
                                                 virtualSize,
                                                 isPerspective,
                                                 localMinPx,
                                                 localMaxPx,
                                                 localMinPy,
                                                 localMaxPy))
                {
                    continue;
                }

                const int64_t originX = static_cast<int64_t>(LevelOriginX(level));
                const int64_t originY = static_cast<int64_t>(LevelOriginY(level));
                const int64_t worldMinPx = originX + static_cast<int64_t>(localMinPx);
                const int64_t worldMaxPx = originX + static_cast<int64_t>(localMaxPx);
                const int64_t worldMinPy = originY + static_cast<int64_t>(localMinPy);
                const int64_t worldMaxPy = originY + static_cast<int64_t>(localMaxPy);

                for (size_t idx = levelSlots.size(); idx > 0; --idx)
                {
                    const uint32_t slotIndex = levelSlots[idx - 1u];
                    PhysicalPageSlot &slot = m_physicalSlots[slotIndex];
                    const int64_t wx = static_cast<int64_t>(slot.worldPageX);
                    const int64_t wy = static_cast<int64_t>(slot.worldPageY);
                    if (wx < worldMinPx || wx > worldMaxPx || wy < worldMinPy || wy > worldMaxPy)
                        continue;

                    if (staticInvalidate)
                    {
                        m_worldKeyToSlot.erase(WorldPageKey{slot.level, slot.worldPageX, slot.worldPageY});
                        slot = {};
                        levelSlots[idx - 1u] = levelSlots.back();
                        levelSlots.pop_back();
                        invalidatedAny = true;
                        removedAny = true;
                    }
                    else if (slot.staticValid && !slot.dynamicDirty)
                    {
                        slot.dynamicDirty = true;
                        invalidatedAny = true;
                    }
                }
            }
        }

        if (invalidatedAny)
        {
            ++m_stats.invalidations;
            if (removedAny)
            {
                ++m_pageRemovalVersion;
                m_cpuPageTableDirty = true;
            }
        }
    }

    uint32_t VirtualShadowMapPass::AllocateOrEvictSlot(bool allowEvictFallback)
    {
        uint32_t bestColdSlot = UINT32_MAX;
        uint64_t oldestColdFrame = UINT64_MAX;
        uint32_t bestSlot = UINT32_MAX;
        uint64_t oldestFrame = UINT64_MAX;
        uint32_t bestFallbackSlot = UINT32_MAX;
        uint64_t oldestFallbackFrame = UINT64_MAX;
        const uint64_t graceFrames = static_cast<uint64_t>(RHII.GetSwapchainImageCount()) + 2ull;

        for (uint32_t i = 0; i < kVsmPhysicalPageCount; ++i)
        {
            const PhysicalPageSlot &slot = m_physicalSlots[i];
            if (!slot.occupied)
                return i;

            if (slot.lastUsedFrame < m_frameCounter)
            {
                if (slot.lastUsedFrame + graceFrames < m_frameCounter && slot.lastUsedFrame < oldestColdFrame)
                {
                    oldestColdFrame = slot.lastUsedFrame;
                    bestColdSlot = i;
                }

                if (slot.lastUsedFrame < oldestFrame)
                {
                    oldestFrame = slot.lastUsedFrame;
                    bestSlot = i;
                }
            }

            if (allowEvictFallback && slot.fallbackOnly && slot.lastUsedFrame < oldestFallbackFrame)
            {
                oldestFallbackFrame = slot.lastUsedFrame;
                bestFallbackSlot = i;
            }
        }

        if (bestColdSlot != UINT32_MAX)
            return bestColdSlot;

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
        for (std::vector<DirtyPage> &levelPages : m_dynamicDirtyPagesByLevel)
            levelPages.clear();

        if (invalidate)
        {
            m_lastReqScanHits = 0u;
            m_lastActiveSlots.clear();
        }

        uint32_t cachedHits = 0u;
        bool recordActiveSlots = false;

        auto enqueueRequest = [&](uint32_t level, uint32_t localX, uint32_t localY, bool fallbackOnly) -> bool
        {
            const WorldPageKey key{
                level,
                LevelOriginX(level) + static_cast<int32_t>(localX),
                LevelOriginY(level) + static_cast<int32_t>(localY),
            };

            const auto hitIt = m_worldKeyToSlot.find(key);
            if (hitIt != m_worldKeyToSlot.end())
            {
                const uint32_t slotIdx = hitIt->second;
                PhysicalPageSlot &slot = m_physicalSlots[slotIdx];
                if (slot.lastUsedFrame != m_frameCounter)
                {
                    slot.lastUsedFrame = m_frameCounter;
                    slot.fallbackOnly = fallbackOnly;
                }
                else if (!fallbackOnly)
                {
                    slot.fallbackOnly = false;
                }

                if (recordActiveSlots)
                    m_lastActiveSlots.push_back(slotIdx);

                ++cachedHits;
                return true;
            }

            const auto [missIt, inserted] = m_queuedMissKeys.emplace(key, m_pendingMisses.size());
            if (inserted)
                m_pendingMisses.push_back({level, localX, localY, key.worldX, key.worldY, fallbackOnly});
            else if (!fallbackOnly)
                m_pendingMisses[missIt->second].fallbackOnly = false;

            return false;
        };

        // Keep the coarsest center 4x4 pages of L5 (+-32 m) and L4 (+-16 m) LRU-pinned around
        // the camera so fast turns/pans always have cached fallback coverage during readback latency.
        for (uint32_t py = 30u; py <= 33u; ++py)
        {
            for (uint32_t px = 30u; px <= 33u; ++px)
                enqueueRequest(5u, px, py, true);
        }

        for (uint32_t py = 30u; py <= 33u; ++py)
        {
            for (uint32_t px = 30u; px <= 33u; ++px)
                enqueueRequest(4u, px, py, true);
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
            static_assert(kVsmSpotPagesPerLevel % 2u == 0u,
                          "kVsmSpotPagesPerLevel must be a multiple of 2 for 64-bit chunk scan");
            static_assert(kVsmPointPagesPerLevel % 2u == 0u,
                          "kVsmPointPagesPerLevel must be a multiple of 2 for 64-bit chunk scan");

            const uint32_t *req = static_cast<const uint32_t *>(m_pageRequestsReadback[frame]->Data());
            const uint32_t summary = req[kVsmRequestSummarySlot];
            const bool anyRequest = (summary & 1u) != 0u;
            const bool anyMiss = (summary & 2u) != 0u;
            const auto &recOriginX = m_recordedOriginX[frame];
            const auto &recOriginY = m_recordedOriginY[frame];
            const bool originsMatch = (recOriginX == m_originPageX) && (recOriginY == m_originPageY);
            const bool removalVersionMatch =
                frame < m_recordedPageRemovalVersion.size() &&
                m_recordedPageRemovalVersion[frame] == m_pageRemovalVersion;

            bool spotProjectionGenerationsMatch = frame < m_recordedSpotProjectionGenerations.size();
            if (spotProjectionGenerationsMatch)
            {
                for (uint32_t s = 0u; s < kVsmMaxSpotLights; ++s)
                {
                    if (m_recordedSpotProjectionGenerations[frame][s] != m_spotCache[s].projectionGeneration)
                    {
                        spotProjectionGenerationsMatch = false;
                        break;
                    }
                }
            }

            bool pointProjectionGenerationsMatch = frame < m_recordedPointProjectionGenerations.size();
            if (pointProjectionGenerationsMatch)
            {
                for (uint32_t p = 0u; p < kVsmMaxPointLights; ++p)
                {
                    if (m_recordedPointProjectionGenerations[frame][p] != m_pointCache[p].projectionGeneration)
                    {
                        pointProjectionGenerationsMatch = false;
                        break;
                    }
                }
            }

            if (!anyRequest)
            {
                m_lastReqScanHits = 0u;
                m_lastActiveSlots.clear();
            }
            else if (!anyMiss &&
                     !invalidate &&
                     originsMatch &&
                     removalVersionMatch &&
                     spotProjectionGenerationsMatch &&
                     pointProjectionGenerationsMatch)
            {
                for (uint32_t slotIdx : m_lastActiveSlots)
                {
                    if (slotIdx < kVsmPhysicalPageCount && m_physicalSlots[slotIdx].occupied)
                        m_physicalSlots[slotIdx].lastUsedFrame = m_frameCounter;
                }

                cachedHits += m_lastReqScanHits;
            }
            else
            {
                m_lastActiveSlots.clear();
                recordActiveSlots = true;
                uint32_t scanHits = 0u;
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
                                    if (enqueueRequest(level,
                                                       static_cast<uint32_t>(curLocalX),
                                                       static_cast<uint32_t>(curLocalY),
                                                       fallbackOnly))
                                    {
                                        ++scanHits;
                                    }
                                }
                            }
                        }
                    }
                }

                for (uint32_t s = 0u; s < kVsmMaxSpotLights; ++s)
                {
                    if (!m_spotCache[s].active)
                        continue;

                    if (frame >= m_recordedSpotOwnerGenerations.size() ||
                        m_recordedSpotOwnerGenerations[frame][s] != m_spotCache[s].ownerGeneration)
                    {
                        continue;
                    }

                    const uint32_t spotLevel = kVsmClipmapCount + s;
                    const uint32_t spotBase = kVsmTotalVirtualPages + s * kVsmSpotPagesPerLevel;
                    const uint32_t *spotReq = req + spotBase;

                    for (uint32_t i = 0u; i < kVsmSpotPagesPerLevel; i += 2u)
                    {
                        uint64_t pair = 0ull;
                        std::memcpy(&pair, spotReq + i, sizeof(pair));
                        if (pair == 0ull)
                            continue;

                        uint32_t words[2]{};
                        std::memcpy(words, &pair, sizeof(words));
                        for (uint32_t sub = 0u; sub < 2u; ++sub)
                        {
                            if (words[sub] == 0u)
                                continue;

                            const uint32_t idx = i + sub;
                            const uint32_t px = idx % kVsmSpotPagesPerAxis;
                            const uint32_t py = idx / kVsmSpotPagesPerAxis;
                            if (enqueueRequest(spotLevel, px, py, false))
                                ++scanHits;
                        }
                    }
                }

                for (uint32_t p = 0u; p < kVsmMaxPointLights; ++p)
                {
                    if (!m_pointCache[p].active)
                        continue;

                    if (frame >= m_recordedPointOwnerGenerations.size() ||
                        m_recordedPointOwnerGenerations[frame][p] != m_pointCache[p].ownerGeneration)
                    {
                        continue;
                    }

                    for (uint32_t face = 0u; face < kVsmPointFacesPerLight; ++face)
                    {
                        const uint32_t faceIndex = p * kVsmPointFacesPerLight + face;
                        const uint32_t pointLevel = kVsmPointLevelBase + faceIndex;
                        const uint32_t pointBase = kVsmPointPageTableOffset + faceIndex * kVsmPointPagesPerLevel;
                        const uint32_t *pointReq = req + pointBase;

                        for (uint32_t i = 0u; i < kVsmPointPagesPerLevel; i += 2u)
                        {
                            uint64_t pair = 0ull;
                            std::memcpy(&pair, pointReq + i, sizeof(pair));
                            if (pair == 0ull)
                                continue;

                            uint32_t words[2]{};
                            std::memcpy(words, &pair, sizeof(words));
                            for (uint32_t sub = 0u; sub < 2u; ++sub)
                            {
                                if (words[sub] == 0u)
                                    continue;

                                const uint32_t idx = i + sub;
                                const uint32_t px = idx % kVsmPointPagesPerAxis;
                                const uint32_t py = idx / kVsmPointPagesPerAxis;
                                if (enqueueRequest(pointLevel, px, py, false))
                                    ++scanHits;
                            }
                        }
                    }
                }

                m_lastReqScanHits = scanHits;
            }
        }

        uint32_t dirtyCount = 0u;
        if (!m_pendingMisses.empty())
        {
            // Fill coarsest clipmap levels (L5/L4) first so fallback directional coverage is ready on frame 1,
            // then local light (spot/point) receiver requests, then finer clipmaps (L3..L0).
            std::stable_sort(m_pendingMisses.begin(), m_pendingMisses.end(), [](const RequestedMiss &a, const RequestedMiss &b)
                             {
                auto rank = [](uint32_t level) -> uint32_t
                {
                    if (level == 5u || level == 4u)
                        return 2u;
                    if (level >= kVsmClipmapCount)
                        return 1u;
                    return 0u;
                };
                const uint32_t rankA = rank(a.level);
                const uint32_t rankB = rank(b.level);
                if (rankA != rankB)
                    return rankA > rankB;
                if (a.level != b.level)
                    return a.level > b.level;
                if (a.fallbackOnly != b.fallbackOnly)
                    return !a.fallbackOnly;
                return false; });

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
                    ++m_pageRemovalVersion;
                }

                slot.occupied = true;
                slot.fallbackOnly = miss.fallbackOnly;
                slot.staticValid = false;
                slot.dynamicDirty = false;
                slot.hasDynamicOverlay = false;
                slot.level = miss.level;
                slot.worldPageX = miss.worldX;
                slot.worldPageY = miss.worldY;
                slot.lastUsedFrame = m_frameCounter;
                if (miss.fallbackOnly)
                    ++fallbackOnlyCount;
                m_worldKeyToSlot[WorldPageKey{miss.level, miss.worldX, miss.worldY}] = physSlot;
                m_lastActiveSlots.push_back(physSlot);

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

        uint32_t dynamicCompositeCount = 0u;
        uint32_t staticCachedCount = 0u;
        const auto startCursor = m_dynamicScanCursor;
        uint32_t wrapEnd = 0u;
        // Visit each level's suffix first, then its prefix, without rescanning the atlas per level.
        for (uint32_t round = 0u; round < 2u; ++round)
        {
            const uint32_t scanEnd = round == 0u ? kVsmPhysicalPageCount : wrapEnd;
            for (uint32_t physSlot = 0u; physSlot < scanEnd; ++physSlot)
            {
                const PhysicalPageSlot &slot = m_physicalSlots[physSlot];
                if (!slot.occupied || !slot.staticValid)
                    continue;

                if (round == 0u)
                    ++staticCachedCount;

                if (!slot.dynamicDirty || slot.level >= kVsmTotalLevels)
                    continue;

                const bool beforeCursor = physSlot < startCursor[slot.level];
                if (beforeCursor != (round != 0u))
                {
                    if (beforeCursor)
                        wrapEnd = physSlot + 1u;
                    continue;
                }

                const int32_t localX = slot.worldPageX - LevelOriginX(slot.level);
                const int32_t localY = slot.worldPageY - LevelOriginY(slot.level);
                const int32_t pagesPerAxis = static_cast<int32_t>(LevelPagesPerAxis(slot.level));
                const bool inBounds = localX >= 0 &&
                                      localX < pagesPerAxis &&
                                      localY >= 0 &&
                                      localY < pagesPerAxis;
                if (!inBounds)
                    continue;

                if (m_dynamicDirtyPagesByLevel[slot.level].size() + m_dirtyPagesByLevel[slot.level].size() >=
                    kVsmMaxDirtyPagesPerLevel)
                {
                    continue;
                }

                DirtyPage dp{};
                dp.localX = static_cast<uint32_t>(localX);
                dp.localY = static_cast<uint32_t>(localY);
                dp.physX = physSlot % kVsmAtlasPagesPerAxis;
                dp.physY = physSlot / kVsmAtlasPagesPerAxis;
                m_dynamicDirtyPagesByLevel[slot.level].push_back(dp);
                ++dynamicCompositeCount;
                m_dynamicScanCursor[slot.level] = (physSlot + 1u) % kVsmPhysicalPageCount;
            }
        }

        m_stats.dirtyPagesLastFrame = dirtyCount;
        m_stats.cachedHitsLastFrame = cachedHits;
        m_stats.totalPageRenders += dirtyCount;
        m_stats.staticPagesCached = staticCachedCount;
        m_stats.dynamicPagesComposited = dynamicCompositeCount;
        m_stats.totalDynamicComposites += dynamicCompositeCount;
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
            const int32_t localX = slot.worldPageX - LevelOriginX(slot.level);
            const int32_t localY = slot.worldPageY - LevelOriginY(slot.level);
            const uint32_t pagesPerAxis = LevelPagesPerAxis(slot.level);
            const int32_t pagesPerAxisI = static_cast<int32_t>(pagesPerAxis);
            const bool inBounds = localX >= 0 &&
                                  localX < pagesPerAxisI &&
                                  localY >= 0 &&
                                  localY < pagesPerAxisI;
            if (!inBounds)
                continue;

            const uint32_t physX = physSlot % kVsmAtlasPagesPerAxis;
            const uint32_t physY = physSlot / kVsmAtlasPagesPerAxis;
            const uint32_t idx = LevelPageTableOffset(slot.level) +
                                 static_cast<uint32_t>(localY) * pagesPerAxis +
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
                                                      Buffer *srcIndirect,
                                                      Buffer *srcCounters,
                                                      Buffer *dstCounters,
                                                      Buffer *dstIndirect,
                                                      bool uploadDirtyPages,
                                                      uint32_t dirtyPageSlotOffset)
    {
        EnsureBinBuffers();

        if (frame >= m_binDirtyPages.size() || !m_binDirtyPages[frame] || !dstCounters || !dstIndirect)
            return false;

        if (uploadDirtyPages)
        {
            const uint32_t dirtyCount =
                std::min<uint32_t>(static_cast<uint32_t>(dirtyPages.size()), kVsmMaxDirtyPagesPerLevel);

            BufferRange dirtyRange{};
            dirtyRange.data = const_cast<DirtyPage *>(dirtyPages.data());
            dirtyRange.size = static_cast<size_t>(dirtyCount) * sizeof(DirtyPage);
            dirtyRange.offset = static_cast<size_t>(dirtyPageSlotOffset) * sizeof(DirtyPage);
            m_binDirtyPages[frame]->Copy(1, &dirtyRange, true);
            m_binDirtyPages[frame]->Flush(dirtyRange.size, dirtyRange.offset);
        }

        cmd->FillBuffer(dstCounters,
                        0,
                        2u * static_cast<size_t>(kVsmMaxDirtyPagesPerLevel) * sizeof(uint32_t),
                        0);

        const PeBarrierAccess compRead = PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ;
        const PeBarrierAccess compRW = PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE;

        std::vector<BufferBarrierInfo> preBarriers{
            {srcIndirect, PE_STAGE_COMPUTE_SHADER, compRead, PE_QUEUE_FAMILY_IGNORED, 0, srcIndirect->Size()},
            {srcCounters, PE_STAGE_COMPUTE_SHADER, compRead, PE_QUEUE_FAMILY_IGNORED, 0, srcCounters->Size()},
            {dstCounters, PE_STAGE_COMPUTE_SHADER, compRW, PE_QUEUE_FAMILY_IGNORED, 0, dstCounters->Size()},
            {dstIndirect, PE_STAGE_COMPUTE_SHADER, compRW, PE_QUEUE_FAMILY_IGNORED, 0, dstIndirect->Size()},
        };
        cmd->BufferBarriers(preBarriers);
        return true;
    }

    bool VirtualShadowMapPass::BinBucketDraws(CommandBuffer *cmd,
                                              PassInfo &binPassInfo,
                                              uint32_t level,
                                              const std::vector<DirtyPage> &dirtyPages,
                                              uint32_t frame,
                                              Buffer *srcIndirect,
                                              Buffer *srcCounters,
                                              uint32_t srcCounterIndex,
                                              uint32_t maxInputDraws,
                                              Buffer *dstCounters,
                                              Buffer *dstIndirect,
                                              uint32_t maxDrawsPerPage,
                                              bool uploadDirtyPages,
                                              Buffer *meshConstantsOverride,
                                              uint32_t dirtyPageSlotOffset)
    {
        if (!binPassInfo.pCompShader)
            return false;

        if (maxInputDraws == 0u || !srcIndirect || !srcCounters || !dstCounters || !dstIndirect)
            return false;

        const auto &sets = binPassInfo.GetDescriptors(frame);
        if (sets.empty() || !sets[0])
            return false;

        if (!PrepareBinLevelBuffers(cmd,
                                    level,
                                    dirtyPages,
                                    frame,
                                    srcIndirect,
                                    srcCounters,
                                    dstCounters,
                                    dstIndirect,
                                    uploadDirtyPages,
                                    dirtyPageSlotOffset))
        {
            return false;
        }

        cmd->BindPipeline(binPassInfo, false);

        Descriptor *set = sets[0];
        set->SetBuffer(0, srcIndirect);
        set->SetBuffer(1, srcCounters);
        set->SetBuffer(2, meshConstantsOverride ? meshConstantsOverride : m_scene->GetMeshConstants());
        set->SetBuffer(3, m_scene->GetUniforms(frame));
        set->SetBuffer(4, m_binDirtyPages[frame]);
        set->SetBuffer(5, dstCounters);
        set->SetBuffer(6, dstIndirect);
        set->Update();
        cmd->BindDescriptors(1, &set);

        const uint32_t dirtyCount =
            std::min<uint32_t>(static_cast<uint32_t>(dirtyPages.size()), kVsmMaxDirtyPagesPerLevel);
        const uint32_t groupCount = std::clamp((maxInputDraws + 63u) / 64u, 1u, 512u);

        PushConstants_VsmBinDraws binPc{};
        binPc.levelViewProj = LevelViewProj(level);
        binPc.dirtyPageOffset = dirtyPageSlotOffset;
        binPc.dirtyPageCount = dirtyCount;
        binPc.maxInputDraws = maxInputDraws;
        binPc.maxDrawsPerPage = maxDrawsPerPage;
        binPc.dispatchStride = groupCount * 64u;
        binPc.counterIndex = srcCounterIndex;

        cmd->SetConstants(binPc);
        cmd->PushConstants();
        cmd->Dispatch(groupCount, 1u, 1u);

        dstCounters->GetTrackInfo().stageMask = PE_STAGE_COMPUTE_SHADER;
        dstCounters->GetTrackInfo().accessMask = PE_ACCESS_SHADER_STORAGE_WRITE;
        dstIndirect->GetTrackInfo().stageMask = PE_STAGE_COMPUTE_SHADER;
        dstIndirect->GetTrackInfo().accessMask = PE_ACCESS_SHADER_STORAGE_WRITE;

        std::vector<BufferBarrierInfo> postBarriers{
            {srcIndirect, PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ, PE_QUEUE_FAMILY_IGNORED, 0, srcIndirect->Size()},
            {dstIndirect, PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ, PE_QUEUE_FAMILY_IGNORED, 0, dstIndirect->Size()},
            {dstCounters, PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ, PE_QUEUE_FAMILY_IGNORED, 0, dstCounters->Size()},
            {srcCounters, PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ, PE_QUEUE_FAMILY_IGNORED, 0, srcCounters->Size()},
        };

        cmd->BufferBarriers(postBarriers);
        return true;
    }

    void VirtualShadowMapPass::RenderDirtyLevelPages(CommandBuffer *cmd,
                                                     uint32_t level,
                                                     const std::vector<DirtyPage> &dirtyPages,
                                                     uint32_t frame,
                                                     uint32_t regularCount,
                                                     bool hasVoxels,
                                                     uint32_t voxelCount,
                                                     Buffer *staticMc)
    {
        const uint32_t pagesPerAxis = LevelPagesPerAxis(level);
        uint32_t minPx = pagesPerAxis;
        uint32_t minPy = pagesPerAxis;
        uint32_t maxPx = 0u;
        uint32_t maxPy = 0u;
        for (const DirtyPage &dp : dirtyPages)
        {
            minPx = std::min(minPx, dp.localX);
            minPy = std::min(minPy, dp.localY);
            maxPx = std::max(maxPx, dp.localX);
            maxPy = std::max(maxPy, dp.localY);
        }

        const float invPages = 1.0f / static_cast<float>(pagesPerAxis);
        const mat4 &levelVP = LevelViewProj(level);
        const mat4 subCrop = MakeCropMatrix(static_cast<float>(minPx) * invPages,
                                            static_cast<float>(maxPx + 1u) * invPages,
                                            static_cast<float>(minPy) * invPages,
                                            static_cast<float>(maxPy + 1u) * invPages);
        const mat4 subVP = subCrop * levelVP;
        const std::array<vec4, 6> subPlanes = ExtractFrustumPlanes(subVP);

        const auto &gs = Settings::Get<SceneSettings>();
        std::array<vec4, 6> keepAll{};
        keepAll.fill(vec4(0.0f, 0.0f, 0.0f, 1.0f));
        const vec4 *planes = gs.frustum_culling ? subPlanes.data() : keepAll.data();

        const float texelSizeWorld = LevelTexelSizeWorld(level);
        Buffer *alphaCutIndirect = m_scene->GetShadowIndirectMask(frame);
        const bool hasAlphaCutCandidate = m_hasAlphaCutCasters && alphaCutIndirect != nullptr;
        const ClusterPullDecision clusterDecision = EvaluateClusterPull(texelSizeWorld,
                                                                        m_cullPassInfo.get(),
                                                                        m_clusterTraversePassInfo.get(),
                                                                        m_clusterEmitPassInfo.get(),
                                                                        m_clusterPullPassInfo.get(),
                                                                        m_alphaCutClusterPullPassInfo.get(),
                                                                        hasAlphaCutCandidate);
        const ClusterCullPipelines clusterPipelines =
            clusterDecision.runClusterTraversal
                ? ClusterCullPipelines{m_clusterTraversePassInfo.get(), m_clusterEmitPassInfo.get()}
                : ClusterCullPipelines{};

        m_scene->DispatchShadowCull(cmd,
                                    m_cullPassInfo.get(),
                                    planes,
                                    m_maskEnabled,
                                    texelSizeWorld,
                                    clusterPipelines,
                                    true,
                                    staticMc);

        Attachment atlasAtt{};
        atlasAtt.image = m_staticPhysicalAtlas;
        atlasAtt.loadOp = PE_LOAD_OP_LOAD;
        atlasAtt.storeOp = PE_STORE_OP_STORE;

        Buffer *regularIndirect = m_scene->GetShadowIndirectRegular(frame);
        Buffer *voxelIndirect = m_scene->GetShadowIndirectVoxels(frame);
        Buffer *counters = m_scene->GetShadowCullCounters(frame);

        const bool useClusterPull = clusterDecision.useClusterPull;
        PassInfo *opaquePipeline = useClusterPull ? m_clusterPullPassInfo.get() : m_passInfo.get();
        PassInfo *alphaCutPipeline = useClusterPull ? m_alphaCutClusterPullPassInfo.get() : m_alphaCutPassInfo.get();

        const bool drawVoxels = hasVoxels && voxelCount > 0u;
        const bool drawAlphaCut = hasAlphaCutCandidate &&
                                  alphaCutPipeline &&
                                  alphaCutPipeline->pVertShader &&
                                  alphaCutPipeline->pFragShader;
        const bool canBin = (level < kVsmClipmapCount);
        const bool wantBinning = canBin && RHII.GetCaps().indirectCount && regularCount > 0u && dirtyPages.size() > 1u;

        const uint32_t staticDirtySlotBase = level * kVsmMaxDirtyPagesPerLevel;
        bool useRegularBinning = false;
        if (wantBinning && m_binOpaquePassInfo)
        {
            EnsureBinBuffers();
            if (frame < m_binCounters.size() && frame < m_binIndirect.size())
            {
                useRegularBinning = BinBucketDraws(cmd,
                                                   *m_binOpaquePassInfo,
                                                   level,
                                                   dirtyPages,
                                                   frame,
                                                   regularIndirect,
                                                   counters,
                                                   0u,
                                                   m_scene->GetIndirectCapacity(),
                                                   m_binCounters[frame],
                                                   m_binIndirect[frame],
                                                   kVsmMaxDrawsPerPage,
                                                   true,
                                                   staticMc,
                                                   staticDirtySlotBase);
            }
        }

        bool useAlphaCutBinning = false;
        if (wantBinning && drawAlphaCut && m_binAlphaCutPassInfo)
        {
            EnsureAlphaCutBinBuffers();
            if (frame < m_binAlphaCutCounters.size() && frame < m_binAlphaCutIndirect.size())
            {
                useAlphaCutBinning = BinBucketDraws(cmd,
                                                    *m_binAlphaCutPassInfo,
                                                    level,
                                                    dirtyPages,
                                                    frame,
                                                    alphaCutIndirect,
                                                    counters,
                                                    3u,
                                                    m_scene->GetIndirectCapacity(),
                                                    m_binAlphaCutCounters[frame],
                                                    m_binAlphaCutIndirect[frame],
                                                    kVsmMaxAlphaCutDrawsPerPage,
                                                    !useRegularBinning,
                                                    staticMc,
                                                    staticDirtySlotBase);
            }
        }

        cmd->BeginPass(1, &atlasAtt, "VSM_Static_Level_" + std::to_string(level));
        for (uint32_t p = 0u; p < dirtyPages.size(); ++p)
        {
            const DirtyPage &dp = dirtyPages[p];
            const uint32_t physSlot = dp.physY * kVsmAtlasPagesPerAxis + dp.physX;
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
            pc.vp = pageCrop * levelVP;
            pc.jointsCount = static_cast<uint32_t>(m_scene->GetMaxJointCount());

            if (opaquePipeline && opaquePipeline->pVertShader)
            {
                cmd->BindPipeline(*opaquePipeline);
                cmd->SetDepthBias(gs.depth_bias[0], gs.depth_bias[1], gs.depth_bias[2]);
                cmd->SetConstants(pc);
                cmd->PushConstants();
                cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
                if (!useClusterPull)
                    cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
                m_scene->BindDrawIdBuffer(cmd);

                if (regularCount > 0u)
                {
                    if (useRegularBinning && p < kVsmMaxDirtyPagesPerLevel)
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
                        cmd->DrawIndexedIndirectCount(regularIndirect,
                                                      0,
                                                      counters,
                                                      0,
                                                      m_scene->GetIndirectCapacity());
                    }
                }
            }

            if (drawAlphaCut)
            {
                cmd->BindPipeline(*alphaCutPipeline);
                cmd->SetDepthBias(gs.depth_bias[0], gs.depth_bias[1], gs.depth_bias[2]);
                if (!opaquePipeline || !opaquePipeline->pVertShader)
                {
                    cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
                    if (!useClusterPull)
                        cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
                    m_scene->BindDrawIdBuffer(cmd);
                }
                cmd->SetConstants(pc);
                cmd->PushConstants();

                if (useAlphaCutBinning && p < kVsmMaxDirtyPagesPerLevel)
                {
                    cmd->DrawIndexedIndirectCount(
                        m_binAlphaCutIndirect[frame],
                        static_cast<size_t>(p) * kVsmMaxAlphaCutDrawsPerPage * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE,
                        m_binAlphaCutCounters[frame],
                        static_cast<size_t>(p) * sizeof(uint32_t),
                        kVsmMaxAlphaCutDrawsPerPage);
                    cmd->DrawIndexedIndirectCount(
                        alphaCutIndirect,
                        0,
                        m_binAlphaCutCounters[frame],
                        static_cast<size_t>(kVsmMaxDirtyPagesPerLevel + p) * sizeof(uint32_t),
                        m_scene->GetIndirectCapacity());
                }
                else
                {
                    cmd->DrawIndexedIndirectCount(alphaCutIndirect,
                                                  0,
                                                  counters,
                                                  3u * sizeof(uint32_t),
                                                  m_scene->GetIndirectCapacity());
                }

                DrawMaskCasters(cmd,
                                m_masks,
                                pc.vp,
                                frame,
                                p,
                                useAlphaCutBinning && p < kVsmMaxDirtyPagesPerLevel,
                                alphaCutIndirect,
                                counters);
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

            if (physSlot < kVsmPhysicalPageCount)
                m_physicalSlots[physSlot].staticValid = true;
        }
        cmd->EndPass();
    }

    Buffer *VirtualShadowMapPass::SyncStaticMeshConstants(CommandBuffer *cmd, uint32_t frame)
    {
        Buffer *srcMc = m_scene ? m_scene->GetMeshConstants() : nullptr;
        if (!srcMc || m_dynamicSlotList.empty())
            return srcMc;

        const uint32_t swapCount = RHII.GetSwapchainImageCount();
        if (m_staticMeshConstants.size() != swapCount || m_staticMcSyncedVersion.size() != swapCount)
        {
            DestroyStaticMeshConstants();
            m_staticMeshConstants.assign(swapCount, nullptr);
            m_staticMcSyncedVersion.assign(swapCount, {});
        }

        const size_t mcBytes = srcMc->Size();
        if (mcBytes == 0u)
            return srcMc;

        if (!m_staticMeshConstants[frame] || m_staticMeshConstants[frame]->Size() < mcBytes)
        {
            if (m_staticMeshConstants[frame])
            {
                RHII.AddToDeletionQueue([b = m_staticMeshConstants[frame]]()
                                        {
                                            Buffer *buf = b;
                                            Buffer::Destroy(buf); });
                m_staticMeshConstants[frame] = nullptr;
            }

            m_staticMeshConstants[frame] = Buffer::Create({
                .size = mcBytes,
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "VsmStaticMeshConstants_" + std::to_string(frame),
            });
            m_staticMcSyncedVersion[frame] = {};
        }

        const CachedMeshConstantsVersion desiredVersion{
            m_staticMaskVersion,
            m_scene->GetMeshConstantsVersion(),
            srcMc->GetUniqueId(),
            m_scene->GetMeshCount(),
            true,
        };
        Buffer *dstMc = m_staticMeshConstants[frame];
        if (m_staticMcSyncedVersion[frame] == desiredVersion)
            return dstMc;

        std::vector<BufferBarrierInfo> preBarriers;
        preBarriers.push_back({srcMc, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_READ, PE_QUEUE_FAMILY_IGNORED, 0, srcMc->Size()});
        if (dstMc->GetTrackInfo().stageMask != PE_STAGE_NONE)
            preBarriers.push_back({dstMc, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_WRITE, PE_QUEUE_FAMILY_IGNORED, 0, dstMc->Size()});

        cmd->BufferBarriers(preBarriers);
        cmd->CopyBuffer(srcMc, dstMc, mcBytes, 0, 0);

        BufferBarrierInfo midBarrier{
            dstMc,
            PE_STAGE_TRANSFER,
            PE_ACCESS_TRANSFER_WRITE,
            PE_QUEUE_FAMILY_IGNORED,
            0,
            dstMc->Size(),
        };
        cmd->BufferBarrier(midBarrier);

        uint32_t noShadowFlags = 256u;
        const uint32_t meshCount = m_scene->GetMeshCount();
        for (uint32_t slot : m_dynamicSlotList)
        {
            if (slot >= meshCount)
                continue;

            const size_t offset = static_cast<size_t>(slot) * sizeof(Mesh_Constants) +
                                  offsetof(Mesh_Constants, editorFlags);
            if (offset + sizeof(uint32_t) <= dstMc->Size())
                cmd->CopyBufferStaged(dstMc, &noShadowFlags, sizeof(uint32_t), offset);
        }

        std::vector<BufferBarrierInfo> postBarriers{
            {dstMc,
             PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER,
             PE_ACCESS_SHADER_STORAGE_READ,
             PE_QUEUE_FAMILY_IGNORED,
             0,
             dstMc->Size()},
            {srcMc,
             PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER,
             PE_ACCESS_SHADER_STORAGE_READ,
             PE_QUEUE_FAMILY_IGNORED,
             0,
             srcMc->Size()},
        };
        cmd->BufferBarriers(postBarriers);

        m_staticMcSyncedVersion[frame] = desiredVersion;
        return dstMc;
    }

    Buffer *VirtualShadowMapPass::SyncDynamicMeshConstants(CommandBuffer *cmd, uint32_t frame)
    {
        Buffer *srcMc = m_scene ? m_scene->GetMeshConstants() : nullptr;
        if (!srcMc || m_dynamicSlotList.empty())
            return nullptr;

        const uint32_t swapCount = RHII.GetSwapchainImageCount();
        if (m_dynamicMeshConstants.size() != swapCount || m_dynamicMcSyncedVersion.size() != swapCount)
        {
            DestroyDynamicMeshConstants();
            m_dynamicMeshConstants.assign(swapCount, nullptr);
            m_dynamicMcSyncedVersion.assign(swapCount, {});
        }

        const size_t mcBytes = srcMc->Size();
        if (mcBytes == 0u)
            return nullptr;

        if (!m_dynamicMeshConstants[frame] || m_dynamicMeshConstants[frame]->Size() < mcBytes)
        {
            if (m_dynamicMeshConstants[frame])
            {
                RHII.AddToDeletionQueue([b = m_dynamicMeshConstants[frame]]()
                                        {
                                            Buffer *buf = b;
                                            Buffer::Destroy(buf); });
                m_dynamicMeshConstants[frame] = nullptr;
            }

            m_dynamicMeshConstants[frame] = Buffer::Create({
                .size = mcBytes,
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "VsmDynamicMeshConstants_" + std::to_string(frame),
            });
            m_dynamicMcSyncedVersion[frame] = {};
        }

        const CachedMeshConstantsVersion desiredVersion{
            m_staticMaskVersion,
            m_scene->GetMeshConstantsVersion(),
            srcMc->GetUniqueId(),
            m_scene->GetMeshCount(),
            true,
        };
        Buffer *dstMc = m_dynamicMeshConstants[frame];
        if (m_dynamicMcSyncedVersion[frame] == desiredVersion)
            return dstMc;

        std::vector<BufferBarrierInfo> preBarriers;
        preBarriers.push_back({srcMc, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_READ, PE_QUEUE_FAMILY_IGNORED, 0, srcMc->Size()});
        if (dstMc->GetTrackInfo().stageMask != PE_STAGE_NONE)
            preBarriers.push_back({dstMc, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_WRITE, PE_QUEUE_FAMILY_IGNORED, 0, dstMc->Size()});

        cmd->BufferBarriers(preBarriers);
        cmd->CopyBuffer(srcMc, dstMc, mcBytes, 0, 0);

        BufferBarrierInfo midBarrier{
            dstMc,
            PE_STAGE_TRANSFER,
            PE_ACCESS_TRANSFER_WRITE,
            PE_QUEUE_FAMILY_IGNORED,
            0,
            dstMc->Size(),
        };
        cmd->BufferBarrier(midBarrier);

        const uint32_t meshCount = m_scene->GetMeshCount();
        std::vector<uint8_t> isDynamic(meshCount, 0u);
        for (uint32_t slot : m_dynamicSlotList)
        {
            if (slot < meshCount)
                isDynamic[slot] = 1u;
        }

        uint32_t noShadowFlags = 256u;
        for (uint32_t slot = 0u; slot < meshCount; ++slot)
        {
            if (isDynamic[slot] != 0u)
                continue;

            const size_t offset = static_cast<size_t>(slot) * sizeof(Mesh_Constants) +
                                  offsetof(Mesh_Constants, editorFlags);
            if (offset + sizeof(uint32_t) <= dstMc->Size())
                cmd->CopyBufferStaged(dstMc, &noShadowFlags, sizeof(uint32_t), offset);
        }

        std::vector<BufferBarrierInfo> postBarriers{
            {dstMc,
             PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER,
             PE_ACCESS_SHADER_STORAGE_READ,
             PE_QUEUE_FAMILY_IGNORED,
             0,
             dstMc->Size()},
            {srcMc,
             PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER,
             PE_ACCESS_SHADER_STORAGE_READ,
             PE_QUEUE_FAMILY_IGNORED,
             0,
             srcMc->Size()},
        };
        cmd->BufferBarriers(postBarriers);

        m_dynamicMcSyncedVersion[frame] = desiredVersion;
        return dstMc;
    }

    void VirtualShadowMapPass::GatherDynamicDrawItems()
    {
        m_dynamicDrawItems.clear();
        if (!m_scene || m_dynamicNodeIndices.empty())
            return;

        const uint32_t meshCount = m_scene->GetMeshCount();
        for (uint32_t ni : m_dynamicNodeIndices)
        {
            const NodeId *node = m_scene->GetNodeId(ni);
            if (!node || !m_scene->IsNodeHierarchyEnabled(node))
                continue;

            const NodeRuntime &rt = m_scene->GetNodeRuntime(node);
            if (rt.gpuPending || rt.gpuData.renderVisible == 0u)
                continue;

            const auto &refs = m_scene->GetMeshRefs(node);
            for (uint32_t refSlot = 0u; refSlot < static_cast<uint32_t>(refs.size()); ++refSlot)
            {
                const int meshIdx = refs[refSlot];
                if (!m_scene->IsValidMeshIndex(meshIdx))
                    continue;

                const Mesh &mesh = m_scene->GetMesh(meshIdx);
                if (!mesh.live || mesh.indexCount == 0u || !IsShadowCasterRenderType(mesh.renderType))
                    continue;

                if (mesh.material && !mesh.material->castShadows)
                    continue;

                const uint32_t slot = m_scene->GetMeshRefIndirectSlot(node, refSlot);
                if (slot == UINT32_MAX || slot >= meshCount)
                    continue;

                AABB worldAabb{};
                if (mesh.skinned && rt.gpuData.skinBoundsOffset != 0u && IsValidAabb(rt.worldAABB))
                    worldAabb = rt.worldAABB;
                else if (IsValidAabb(mesh.boundingBox))
                    worldAabb = TransformAabb(mesh.boundingBox, rt.gpuData.worldMatrix);
                else if (IsValidAabb(rt.worldAABB))
                    worldAabb = rt.worldAABB;
                else
                    continue;

                const float wpoPad = MeshWpoPad(mesh);
                if (wpoPad > 0.0f && IsValidAabb(worldAabb))
                {
                    worldAabb.min -= vec3(wpoPad);
                    worldAabb.max += vec3(wpoPad);
                }

                DynamicDrawItem item{};
                item.slot = slot;
                item.indexCount = mesh.indexCount;
                item.firstIndex = mesh.indexOffset;
                item.vertexOffset = static_cast<int32_t>(mesh.vertexOffset);
                item.lodCount = mesh.lodCount;
                item.lodShift = mesh.lodShift;
                item.lodEnabled = mesh.lodEnabled;
                item.isAlphaCut = IsMeshVsmAlphaCut(mesh);
                item.lodBias = mesh.lodBias;
                for (uint32_t l = 0u; l < Mesh::kMaxLods; ++l)
                {
                    item.lodIndexOffset[l] = mesh.lodIndexOffset[l];
                    item.lodIndexCount[l] = mesh.lodIndexCount[l];
                }
                item.worldAABB = worldAabb;
                m_dynamicDrawItems.push_back(item);
            }
        }
    }

    void VirtualShadowMapPass::CompositeAndDrawDynamicPages(
        CommandBuffer *cmd,
        const std::array<std::vector<DirtyPage>, kVsmTotalLevels> &compositePagesByLevel,
        uint32_t frame)
    {
        if (!m_copyTilePassInfo || !m_copyTilePassInfo->pFragShader || !m_staticPhysicalAtlas)
            return;

        ImageBarrierInfo staticReadBarrier{};
        staticReadBarrier.image = m_staticPhysicalAtlas;
        staticReadBarrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        staticReadBarrier.stageFlags = PE_STAGE_FRAGMENT_SHADER;
        staticReadBarrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;
        cmd->ImageBarrier(staticReadBarrier);

        GatherDynamicDrawItems();

        const auto &gs = Settings::Get<SceneSettings>();
        const uint32_t maxJoints = static_cast<uint32_t>(m_scene->GetMaxJointCount());
        const uint32_t itemCount = static_cast<uint32_t>(m_dynamicDrawItems.size());

        std::array<std::vector<std::pair<uint32_t, std::array<uint32_t, 4>>>, kVsmTotalLevels> levelItemBounds;
        std::vector<uint32_t> levelFirstIndex(itemCount, 0u);
        std::vector<uint32_t> levelIndexCount(itemCount, 0u);
        bool anyDynamicCaster = false;

        if (itemCount > 0u)
        {
            for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
            {
                if (compositePagesByLevel[level].empty())
                    continue;

                const mat4 &levelVP = LevelViewProj(level);
                const uint32_t pagesPerAxis = LevelPagesPerAxis(level);
                const uint32_t virtualSize = LevelVirtualSize(level);
                const bool isPerspective = (level >= kVsmClipmapCount);

                for (uint32_t i = 0u; i < itemCount; ++i)
                {
                    const DynamicDrawItem &item = m_dynamicDrawItems[i];
                    uint32_t minPx = 0u;
                    uint32_t maxPx = 0u;
                    uint32_t minPy = 0u;
                    uint32_t maxPy = 0u;
                    if (!ComputeCasterLevelPageRange(item.worldAABB,
                                                     levelVP,
                                                     pagesPerAxis,
                                                     virtualSize,
                                                     isPerspective,
                                                     minPx,
                                                     maxPx,
                                                     minPy,
                                                     maxPy))
                    {
                        continue;
                    }

                    levelItemBounds[level].push_back({i, {minPx, maxPx, minPy, maxPy}});
                    anyDynamicCaster = true;
                }
            }
        }

        Attachment atlasAtt{};
        atlasAtt.image = m_physicalAtlas;
        atlasAtt.loadOp = PE_LOAD_OP_LOAD;
        atlasAtt.storeOp = PE_STORE_OP_STORE;

        cmd->BeginPass(1, &atlasAtt, "VSM_Composite");

        cmd->BindPipeline(*m_copyTilePassInfo);
        for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
        {
            for (const DirtyPage &dp : compositePagesByLevel[level])
            {
                const float vx = static_cast<float>(dp.physX * kVsmPageSize);
                const float vy = static_cast<float>(dp.physY * kVsmPageSize);
                cmd->SetViewport(vx, vy, static_cast<float>(kVsmPageSize), static_cast<float>(kVsmPageSize));
                cmd->SetScissor(static_cast<int>(dp.physX * kVsmPageSize),
                                static_cast<int>(dp.physY * kVsmPageSize),
                                kVsmPageSize,
                                kVsmPageSize);
                cmd->Draw(3, 1, 0, 0);

                const uint32_t physSlot = dp.physY * kVsmAtlasPagesPerAxis + dp.physX;
                if (physSlot < kVsmPhysicalPageCount)
                {
                    m_physicalSlots[physSlot].dynamicDirty = false;
                    m_physicalSlots[physSlot].hasDynamicOverlay = false;
                }
            }
        }

        const bool useGpuDynamicClusterPath =
            anyDynamicCaster &&
            RHII.GetCaps().indirectCount &&
            m_dynamicCullPassInfo &&
            m_dynamicCullPassInfo->pCompShader &&
            m_dynamicPassInfo &&
            m_dynamicPassInfo->pVertShader;

        if (useGpuDynamicClusterPath)
        {
            cmd->EndPass();

            bool anyDynamicAlphaCut = false;
            for (const DynamicDrawItem &item : m_dynamicDrawItems)
            {
                if (item.isAlphaCut)
                {
                    anyDynamicAlphaCut = true;
                    break;
                }
            }

            Buffer *alphaCutIndirect = m_scene->GetShadowIndirectMask(frame);
            const bool hasAlphaCutOrdinary = m_dynamicAlphaCutPassInfo &&
                                             m_dynamicAlphaCutPassInfo->pVertShader &&
                                             m_dynamicAlphaCutPassInfo->pFragShader;
            const bool hasAlphaCutPull = m_dynamicAlphaCutClusterPullPassInfo &&
                                         m_dynamicAlphaCutClusterPullPassInfo->pVertShader &&
                                         m_dynamicAlphaCutClusterPullPassInfo->pFragShader;
            const bool drawDynamicAlphaCut = anyDynamicAlphaCut &&
                                             alphaCutIndirect &&
                                             (hasAlphaCutOrdinary || hasAlphaCutPull);

            struct DynLevelBatch
            {
                std::vector<DirtyPage> pages;
                std::vector<uint8_t> hasOpaque;
                std::vector<uint8_t> hasAlphaCut;
                bool anyOpaque = false;
                bool anyAlphaCut = false;
            };

            std::array<DynLevelBatch, kVsmTotalLevels> dynBatches;
            bool anyDynBatch = false;

            for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
            {
                const auto &candidates = levelItemBounds[level];
                const auto &levelPages = compositePagesByLevel[level];
                if (candidates.empty() || levelPages.empty())
                    continue;

                DynLevelBatch &batch = dynBatches[level];
                for (const DirtyPage &dp : levelPages)
                {
                    bool pageHasOpaque = false;
                    bool pageHasAlphaCut = false;
                    for (const auto &[itemIdx, bounds] : candidates)
                    {
                        if (dp.localX < bounds[0] ||
                            dp.localX > bounds[1] ||
                            dp.localY < bounds[2] ||
                            dp.localY > bounds[3])
                        {
                            continue;
                        }

                        if (m_dynamicDrawItems[itemIdx].isAlphaCut)
                        {
                            if (drawDynamicAlphaCut)
                                pageHasAlphaCut = true;
                        }
                        else
                        {
                            pageHasOpaque = true;
                        }

                        if (pageHasOpaque && (pageHasAlphaCut || !drawDynamicAlphaCut))
                            break;
                    }

                    if (!pageHasOpaque && !pageHasAlphaCut)
                        continue;

                    batch.pages.push_back(dp);
                    batch.hasOpaque.push_back(pageHasOpaque ? 1u : 0u);
                    batch.hasAlphaCut.push_back(pageHasAlphaCut ? 1u : 0u);
                    batch.anyOpaque |= pageHasOpaque;
                    batch.anyAlphaCut |= pageHasAlphaCut;
                }

                if (!batch.pages.empty())
                    anyDynBatch = true;
            }

            if (!anyDynBatch)
                return;

            Buffer *dynamicMc = SyncDynamicMeshConstants(cmd, frame);
            if (!dynamicMc)
                return;

            m_dynamicMasks.Update(*m_scene, dynamicMc);

            std::array<ClusterPullDecision, kVsmTotalLevels> batchDecisions{};
            bool needDynPullOpaque = false;
            bool needDynOrdOpaque = false;
            bool needDynPullAlphaCut = false;
            bool needDynOrdAlphaCut = false;

            for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
            {
                const DynLevelBatch &batch = dynBatches[level];
                if (batch.pages.empty())
                    continue;

                const bool needsAlpha = drawDynamicAlphaCut && batch.anyAlphaCut;
                const ClusterPullDecision decision = EvaluateClusterPull(LevelTexelSizeWorld(level) * 2.0f,
                                                                         m_dynamicCullPassInfo.get(),
                                                                         m_dynamicClusterTraversePassInfo.get(),
                                                                         m_dynamicClusterEmitPassInfo.get(),
                                                                         m_dynamicClusterPullPassInfo.get(),
                                                                         m_dynamicAlphaCutClusterPullPassInfo.get(),
                                                                         needsAlpha);
                batchDecisions[level] = decision;

                if (batch.anyOpaque)
                {
                    if (decision.useClusterPull)
                        needDynPullOpaque = true;
                    else
                        needDynOrdOpaque = true;
                }

                if (needsAlpha)
                {
                    if (decision.useClusterPull)
                        needDynPullAlphaCut = true;
                    else
                        needDynOrdAlphaCut = true;
                }
            }

            if (needDynPullOpaque && m_dynamicClusterPullPassInfo && m_dynamicClusterPullPassInfo->pVertShader)
                BindScene(*m_dynamicClusterPullPassInfo, *m_scene, frame, dynamicMc);

            if (needDynOrdOpaque && m_dynamicPassInfo && m_dynamicPassInfo->pVertShader)
                BindScene(*m_dynamicPassInfo, *m_scene, frame, dynamicMc);

            if (needDynPullAlphaCut && hasAlphaCutPull)
                BindAlphaCutScene(*m_dynamicAlphaCutClusterPullPassInfo, *m_scene, frame, dynamicMc);

            if (needDynOrdAlphaCut && hasAlphaCutOrdinary)
                BindAlphaCutScene(*m_dynamicAlphaCutPassInfo, *m_scene, frame, dynamicMc);

            Buffer *regularIndirect = m_scene->GetShadowIndirectRegular(frame);
            Buffer *counters = m_scene->GetShadowCullCounters(frame);

            std::array<vec4, 6> keepAll{};
            keepAll.fill(vec4(0.0f, 0.0f, 0.0f, 1.0f));

            for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
            {
                const DynLevelBatch &batch = dynBatches[level];
                if (batch.pages.empty())
                    continue;

                const uint32_t pagesPerAxis = LevelPagesPerAxis(level);
                uint32_t minPx = pagesPerAxis;
                uint32_t minPy = pagesPerAxis;
                uint32_t maxPx = 0u;
                uint32_t maxPy = 0u;
                for (const DirtyPage &dp : batch.pages)
                {
                    minPx = std::min(minPx, dp.localX);
                    minPy = std::min(minPy, dp.localY);
                    maxPx = std::max(maxPx, dp.localX);
                    maxPy = std::max(maxPy, dp.localY);
                }

                const float invPages = 1.0f / static_cast<float>(pagesPerAxis);
                const mat4 &levelVP = LevelViewProj(level);
                const mat4 subCrop = MakeCropMatrix(static_cast<float>(minPx) * invPages,
                                                    static_cast<float>(maxPx + 1u) * invPages,
                                                    static_cast<float>(minPy) * invPages,
                                                    static_cast<float>(maxPy + 1u) * invPages);
                const std::array<vec4, 6> subPlanes = ExtractFrustumPlanes(subCrop * levelVP);
                const vec4 *planes = gs.frustum_culling ? subPlanes.data() : keepAll.data();

                const ClusterPullDecision &decision = batchDecisions[level];
                const ClusterCullPipelines dynClusterPipelines =
                    decision.runClusterTraversal
                        ? ClusterCullPipelines{m_dynamicClusterTraversePassInfo.get(), m_dynamicClusterEmitPassInfo.get()}
                        : ClusterCullPipelines{};

                m_scene->DispatchShadowCull(cmd,
                                            m_dynamicCullPassInfo.get(),
                                            planes,
                                            m_maskEnabled,
                                            LevelTexelSizeWorld(level) * 2.0f,
                                            dynClusterPipelines,
                                            true,
                                            dynamicMc);

                const bool useClusterPull = decision.useClusterPull;
                PassInfo &dynOpaquePipeline =
                    useClusterPull ? *m_dynamicClusterPullPassInfo : *m_dynamicPassInfo;
                PassInfo *dynAlphaCutPipeline =
                    useClusterPull ? m_dynamicAlphaCutClusterPullPassInfo.get() : m_dynamicAlphaCutPassInfo.get();
                const bool drawBatchAlphaCut = drawDynamicAlphaCut &&
                                               batch.anyAlphaCut &&
                                               dynAlphaCutPipeline &&
                                               dynAlphaCutPipeline->pVertShader &&
                                               dynAlphaCutPipeline->pFragShader;

                const bool canBin = (level < kVsmClipmapCount) && (batch.pages.size() > 1u);
                const uint32_t dynDirtySlotBase = (kVsmClipmapCount + level) * kVsmMaxDirtyPagesPerLevel;
                bool dirtyPagesUploaded = false;
                bool useRegularBinning = false;
                if (canBin && batch.anyOpaque && m_dynamicBinOpaquePassInfo)
                {
                    EnsureBinBuffers();
                    if (frame < m_binCounters.size() && frame < m_binIndirect.size())
                    {
                        useRegularBinning = BinBucketDraws(cmd,
                                                           *m_dynamicBinOpaquePassInfo,
                                                           level,
                                                           batch.pages,
                                                           frame,
                                                           regularIndirect,
                                                           counters,
                                                           0u,
                                                           m_scene->GetIndirectCapacity(),
                                                           m_binCounters[frame],
                                                           m_binIndirect[frame],
                                                           kVsmMaxDrawsPerPage,
                                                           true,
                                                           dynamicMc,
                                                           dynDirtySlotBase);
                        dirtyPagesUploaded = useRegularBinning;
                    }
                }

                bool useAlphaCutBinning = false;
                if (canBin && drawBatchAlphaCut && m_dynamicBinAlphaCutPassInfo)
                {
                    EnsureAlphaCutBinBuffers();
                    if (frame < m_binAlphaCutCounters.size() && frame < m_binAlphaCutIndirect.size())
                    {
                        useAlphaCutBinning = BinBucketDraws(cmd,
                                                            *m_dynamicBinAlphaCutPassInfo,
                                                            level,
                                                            batch.pages,
                                                            frame,
                                                            alphaCutIndirect,
                                                            counters,
                                                            3u,
                                                            m_scene->GetIndirectCapacity(),
                                                            m_binAlphaCutCounters[frame],
                                                            m_binAlphaCutIndirect[frame],
                                                            kVsmMaxAlphaCutDrawsPerPage,
                                                            !dirtyPagesUploaded,
                                                            dynamicMc,
                                                            dynDirtySlotBase);
                    }
                }

                auto beginPage = [&](const DirtyPage &dp) -> mat4
                {
                    const float vx = static_cast<float>(dp.physX * kVsmPageSize);
                    const float vy = static_cast<float>(dp.physY * kVsmPageSize);
                    cmd->SetViewport(vx, vy, static_cast<float>(kVsmPageSize), static_cast<float>(kVsmPageSize));
                    cmd->SetScissor(static_cast<int>(dp.physX * kVsmPageSize),
                                    static_cast<int>(dp.physY * kVsmPageSize),
                                    kVsmPageSize,
                                    kVsmPageSize);

                    const mat4 pageCrop = MakeCropMatrix(static_cast<float>(dp.localX) * invPages,
                                                         static_cast<float>(dp.localX + 1u) * invPages,
                                                         static_cast<float>(dp.localY) * invPages,
                                                         static_cast<float>(dp.localY + 1u) * invPages);
                    return pageCrop * levelVP;
                };

                auto setupPageDraw = [&](const DirtyPage &dp)
                {
                    PushConstants_Shadows pc{};
                    pc.vp = beginPage(dp);
                    pc.jointsCount = maxJoints;
                    cmd->SetConstants(pc);
                    cmd->PushConstants();
                };

                cmd->BeginPass(1, &atlasAtt, "VSM_Dynamic_Level_" + std::to_string(level));

                if (batch.anyOpaque)
                {
                    cmd->BindPipeline(dynOpaquePipeline);
                    cmd->SetDepthBias(gs.depth_bias[0], gs.depth_bias[1], gs.depth_bias[2]);
                    cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
                    if (!useClusterPull)
                        cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
                    m_scene->BindDrawIdBuffer(cmd);

                    for (uint32_t p = 0u; p < batch.pages.size(); ++p)
                    {
                        if (batch.hasOpaque[p] == 0u)
                            continue;

                        setupPageDraw(batch.pages[p]);

                        if (useRegularBinning && p < kVsmMaxDirtyPagesPerLevel)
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
                            cmd->DrawIndexedIndirectCount(regularIndirect,
                                                          0,
                                                          counters,
                                                          0,
                                                          m_scene->GetIndirectCapacity());
                        }
                    }
                }

                if (drawBatchAlphaCut)
                {
                    cmd->BindPipeline(*dynAlphaCutPipeline);
                    cmd->SetDepthBias(gs.depth_bias[0], gs.depth_bias[1], gs.depth_bias[2]);
                    cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
                    if (!useClusterPull)
                        cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
                    m_scene->BindDrawIdBuffer(cmd);

                    for (uint32_t p = 0u; p < batch.pages.size(); ++p)
                    {
                        if (batch.hasAlphaCut[p] == 0u)
                            continue;

                        setupPageDraw(batch.pages[p]);

                        if (useAlphaCutBinning && p < kVsmMaxDirtyPagesPerLevel)
                        {
                            cmd->DrawIndexedIndirectCount(
                                m_binAlphaCutIndirect[frame],
                                static_cast<size_t>(p) * kVsmMaxAlphaCutDrawsPerPage *
                                    PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE,
                                m_binAlphaCutCounters[frame],
                                static_cast<size_t>(p) * sizeof(uint32_t),
                                kVsmMaxAlphaCutDrawsPerPage);
                            cmd->DrawIndexedIndirectCount(
                                alphaCutIndirect,
                                0,
                                m_binAlphaCutCounters[frame],
                                static_cast<size_t>(kVsmMaxDirtyPagesPerLevel + p) * sizeof(uint32_t),
                                m_scene->GetIndirectCapacity());
                        }
                        else
                        {
                            cmd->DrawIndexedIndirectCount(alphaCutIndirect,
                                                          0,
                                                          counters,
                                                          3u * sizeof(uint32_t),
                                                          m_scene->GetIndirectCapacity());
                        }
                    }

                    for (uint32_t p = 0u; p < batch.pages.size() && m_dynamicMasks.GetModuleCount() > 0u; ++p)
                    {
                        if (batch.hasAlphaCut[p] == 0u)
                            continue;

                        DrawMaskCasters(cmd,
                                        m_dynamicMasks,
                                        beginPage(batch.pages[p]),
                                        frame,
                                        p,
                                        useAlphaCutBinning && p < kVsmMaxDirtyPagesPerLevel,
                                        alphaCutIndirect,
                                        counters);
                    }
                }

                for (const DirtyPage &dp : batch.pages)
                {
                    const uint32_t physSlot = dp.physY * kVsmAtlasPagesPerAxis + dp.physX;
                    if (physSlot < kVsmPhysicalPageCount)
                        m_physicalSlots[physSlot].hasDynamicOverlay = true;
                }

                cmd->EndPass();
            }

            return;
        }

        // ponytail: this CPU path (no indirect-count draws or no dynamic cull pipeline) draws no MaterialX generated-mask
        // casters: the alpha-cut pipelines leave their eligible triangles to m_dynamicMasks, which replays indirect lists
        // only. Ceiling: moving mask casters cast no VSM shadow here. Upgrade: per-item m_dynamicMasks draws (a direct
        // DrawIndexed entry on OpenPBRMask) for items with PeUsesGeneratedMask.
        if (anyDynamicCaster && m_dynamicPassInfo && m_dynamicPassInfo->pVertShader)
        {
            const bool hasDynamicAlphaCutPipeline =
                m_dynamicAlphaCutPassInfo && m_dynamicAlphaCutPassInfo->pVertShader && m_dynamicAlphaCutPassInfo->pFragShader;
            Buffer *cpuFallbackMc = m_scene->GetMeshConstants();
            BindScene(*m_dynamicPassInfo, *m_scene, frame, cpuFallbackMc);
            if (hasDynamicAlphaCutPipeline)
                BindAlphaCutScene(*m_dynamicAlphaCutPassInfo, *m_scene, frame, cpuFallbackMc);
            PassInfo *boundDynamicPipeline = nullptr;
            bool buffersBound = false;

            auto ensureDynamicPipeline = [&](PassInfo *pipeline, const PushConstants_Shadows &pc)
            {
                if (boundDynamicPipeline != pipeline)
                {
                    cmd->BindPipeline(*pipeline);
                    cmd->SetDepthBias(gs.depth_bias[0], gs.depth_bias[1], gs.depth_bias[2]);
                    boundDynamicPipeline = pipeline;
                    if (!buffersBound)
                    {
                        cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
                        cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
                        m_scene->BindDrawIdBuffer(cmd);
                        buffersBound = true;
                    }
                    cmd->SetConstants(pc);
                    cmd->PushConstants();
                }
            };

            for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
            {
                const auto &candidates = levelItemBounds[level];
                if (candidates.empty() || compositePagesByLevel[level].empty())
                    continue;

                const float invPages = 1.0f / static_cast<float>(LevelPagesPerAxis(level));
                const mat4 &levelVP = LevelViewProj(level);
                const float texelSizeWorld = LevelTexelSizeWorld(level);
                const float shadowClusterProjScale =
                    (texelSizeWorld > 0.0f && gs.shadow_lod_bias > 0.0f)
                        ? (1.0f / (texelSizeWorld * gs.shadow_lod_bias))
                        : 0.0f;

                for (const auto &[itemIdx, bounds] : candidates)
                {
                    const DynamicDrawItem &item = m_dynamicDrawItems[itemIdx];
                    uint32_t firstIndex = item.firstIndex;
                    uint32_t indexCount = item.indexCount;
                    if (gs.lod_enabled && item.lodEnabled && item.lodCount > 1u && gs.shadow_lod_bias > 0.0f)
                    {
                        const float lodDist =
                            (shadowClusterProjScale > 0.0f)
                                ? ((8192.0f * 0.45f) / shadowClusterProjScale) * gs.lod_bias * item.lodBias
                                : 0.0f;
                        uint32_t lod = 0u;
                        if (lodDist > gs.lod_distances[0])
                            lod = 1u;
                        if (lodDist > gs.lod_distances[1])
                            lod = 2u;
                        if (lodDist > gs.lod_distances[2])
                            lod = 3u;
                        lod = std::min(lod + item.lodShift, item.lodCount - 1u);
                        firstIndex = item.lodIndexOffset[lod];
                        indexCount = item.lodIndexCount[lod];
                    }
                    levelFirstIndex[itemIdx] = firstIndex;
                    levelIndexCount[itemIdx] = indexCount;
                }

                for (const DirtyPage &dp : compositePagesByLevel[level])
                {
                    bool pageSetupDone = false;
                    bool pageHasAlphaCut = false;
                    bool drewAny = false;
                    PushConstants_Shadows pc{};

                    auto beginPageIfNeeded = [&]()
                    {
                        if (pageSetupDone)
                            return;

                        const float vx = static_cast<float>(dp.physX * kVsmPageSize);
                        const float vy = static_cast<float>(dp.physY * kVsmPageSize);
                        cmd->SetViewport(vx, vy, static_cast<float>(kVsmPageSize), static_cast<float>(kVsmPageSize));
                        cmd->SetScissor(static_cast<int>(dp.physX * kVsmPageSize),
                                        static_cast<int>(dp.physY * kVsmPageSize),
                                        kVsmPageSize,
                                        kVsmPageSize);

                        const mat4 pageCrop = MakeCropMatrix(static_cast<float>(dp.localX) * invPages,
                                                             static_cast<float>(dp.localX + 1u) * invPages,
                                                             static_cast<float>(dp.localY) * invPages,
                                                             static_cast<float>(dp.localY + 1u) * invPages);

                        pc.vp = pageCrop * levelVP;
                        pc.jointsCount = maxJoints;
                        pageSetupDone = true;
                    };

                    for (const auto &[itemIdx, bounds] : candidates)
                    {
                        if (dp.localX < bounds[0] || dp.localX > bounds[1] ||
                            dp.localY < bounds[2] || dp.localY > bounds[3])
                        {
                            continue;
                        }

                        const DynamicDrawItem &item = m_dynamicDrawItems[itemIdx];
                        if (item.isAlphaCut && hasDynamicAlphaCutPipeline)
                        {
                            pageHasAlphaCut = true;
                            continue;
                        }

                        beginPageIfNeeded();
                        if (boundDynamicPipeline == m_dynamicPassInfo.get() && !drewAny)
                        {
                            cmd->SetConstants(pc);
                            cmd->PushConstants();
                        }
                        ensureDynamicPipeline(m_dynamicPassInfo.get(), pc);
                        drewAny = true;

                        cmd->DrawIndexed(levelIndexCount[itemIdx],
                                         1u,
                                         levelFirstIndex[itemIdx],
                                         item.vertexOffset,
                                         item.slot);
                    }

                    if (pageHasAlphaCut)
                    {
                        bool alphaPushedThisPage = false;
                        for (const auto &[itemIdx, bounds] : candidates)
                        {
                            if (dp.localX < bounds[0] || dp.localX > bounds[1] ||
                                dp.localY < bounds[2] || dp.localY > bounds[3])
                            {
                                continue;
                            }

                            const DynamicDrawItem &item = m_dynamicDrawItems[itemIdx];
                            if (!item.isAlphaCut)
                                continue;

                            beginPageIfNeeded();
                            if (boundDynamicPipeline == m_dynamicAlphaCutPassInfo.get() && !alphaPushedThisPage)
                            {
                                cmd->SetConstants(pc);
                                cmd->PushConstants();
                            }
                            ensureDynamicPipeline(m_dynamicAlphaCutPassInfo.get(), pc);
                            alphaPushedThisPage = true;
                            drewAny = true;

                            cmd->DrawIndexed(levelIndexCount[itemIdx],
                                             1u,
                                             levelFirstIndex[itemIdx],
                                             item.vertexOffset,
                                             item.slot);
                        }
                    }

                    if (drewAny)
                    {
                        const uint32_t physSlot = dp.physY * kVsmAtlasPagesPerAxis + dp.physX;
                        if (physSlot < kVsmPhysicalPageCount)
                            m_physicalSlots[physSlot].hasDynamicOverlay = true;
                    }
                }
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
        const size_t reqBytes = static_cast<size_t>(kVsmRequestBufferCount) * sizeof(uint32_t);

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
        if (frame < m_recordedPageRemovalVersion.size())
            m_recordedPageRemovalVersion[frame] = m_pageRemovalVersion;
        if (frame < m_recordedOriginX.size() && frame < m_recordedOriginY.size())
        {
            m_recordedOriginX[frame] = m_originPageX;
            m_recordedOriginY[frame] = m_originPageY;
        }
        if (frame < m_recordedSpotOwnerGenerations.size())
        {
            for (uint32_t s = 0u; s < kVsmMaxSpotLights; ++s)
                m_recordedSpotOwnerGenerations[frame][s] = m_spotCache[s].ownerGeneration;
        }
        if (frame < m_recordedSpotProjectionGenerations.size())
        {
            for (uint32_t s = 0u; s < kVsmMaxSpotLights; ++s)
                m_recordedSpotProjectionGenerations[frame][s] = m_spotCache[s].projectionGeneration;
        }
        if (frame < m_recordedPointOwnerGenerations.size())
        {
            for (uint32_t p = 0u; p < kVsmMaxPointLights; ++p)
                m_recordedPointOwnerGenerations[frame][p] = m_pointCache[p].ownerGeneration;
        }
        if (frame < m_recordedPointProjectionGenerations.size())
        {
            for (uint32_t p = 0u; p < kVsmMaxPointLights; ++p)
                m_recordedPointProjectionGenerations[frame][p] = m_pointCache[p].projectionGeneration;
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

        // Mask modules build asynchronously (SceneRendererCore::SyncModulePipelines): static pages cached before a
        // module arrived lack its casters.
        if (m_masks.GetModuleCount() != m_maskModuleCount)
        {
            m_maskModuleCount = m_masks.GetModuleCount();
            m_pendingFullInvalidate = true;
        }

        const uint64_t transformVersion = m_scene->GetTransformVersion();

        const bool sceneInvalidated = m_pendingSceneInvalidated ||
                                      !m_cacheInitialized ||
                                      fullInvVersion != m_lastFullInvalidationVersion;
        const bool fullInvalidate = m_pendingFullInvalidate || sceneInvalidated;
        if (m_pendingGridChanged)
            ++m_gridGeneration;
        m_pendingGridChanged = false;
        m_pendingFullInvalidate = false;
        m_pendingSceneInvalidated = false;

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
            RebuildDynamicNodeTracking();
            m_pendingSpotInvalidate.fill(false);
            m_pendingPointInvalidate.fill(false);
        }
        else
        {
            for (uint32_t s = 0u; s < kVsmMaxSpotLights; ++s)
            {
                if (m_pendingSpotInvalidate[s])
                {
                    InvalidateSpotSlot(s);
                    m_pendingSpotInvalidate[s] = false;
                }
            }

            for (uint32_t p = 0u; p < kVsmMaxPointLights; ++p)
            {
                if (m_pendingPointInvalidate[p])
                {
                    InvalidatePointSlot(p);
                    m_pendingPointInvalidate[p] = false;
                }
            }

            if (transformVersion != m_lastTransformVersion)
            {
                ProcessTransformUpdates();
                m_lastTransformVersion = transformVersion;
            }

            InvalidateWpoDynamicPages();
        }

        const bool invalidate = fullInvalidate;

        cmd->BeginDebugRegion("VirtualShadowMapPass");

        if (m_scene->GetMeshCount() == 0u)
        {
            std::fill(m_cpuPageTable.begin(), m_cpuPageTable.end(), 0u);
            m_stats.allocatedPages = 0u;
            m_stats.dirtyPagesLastFrame = 0u;
            m_stats.cachedHitsLastFrame = 0u;
            m_stats.staticPagesCached = 0u;
            m_stats.dynamicPagesComposited = 0u;
            m_lastReqScanHits = 0u;
            m_cpuPageTableDirty = true;
            UploadPageTableIfDirty(cmd);

            if (m_atlasNeedsFullClear)
            {
                cmd->ClearDepthStencils({m_physicalAtlas, m_staticPhysicalAtlas});
                m_atlasNeedsFullClear = false;
            }

            if (frame < m_requestsRecorded.size())
                m_requestsRecorded[frame] = false;

            cmd->EndDebugRegion();
            m_scene = nullptr;
            return;
        }

        m_masks.Prepare(cmd, *m_scene);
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
            cmd->ClearDepthStencils({m_physicalAtlas, m_staticPhysicalAtlas});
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

        bool anyStaticDirty = false;
        for (uint32_t level = 0; level < kVsmTotalLevels; ++level)
        {
            if (!m_dirtyPagesByLevel[level].empty())
            {
                anyStaticDirty = true;
                break;
            }
        }

        if (anyStaticDirty)
        {
            RefreshAlphaCutCasterPresence();
            Buffer *staticMc = SyncStaticMeshConstants(cmd, frame);
            m_masks.Update(*m_scene, staticMc);
            const bool hasAlphaCutCandidate = m_hasAlphaCutCasters && m_scene->GetShadowIndirectMask(frame) != nullptr;
            bool needStaticPullOpaque = false;
            bool needStaticOrdOpaque = false;
            bool needStaticPullAlphaCut = false;
            bool needStaticOrdAlphaCut = false;

            for (uint32_t level = 0; level < kVsmTotalLevels; ++level)
            {
                if (m_dirtyPagesByLevel[level].empty())
                    continue;

                const ClusterPullDecision decision = EvaluateClusterPull(LevelTexelSizeWorld(level),
                                                                         m_cullPassInfo.get(),
                                                                         m_clusterTraversePassInfo.get(),
                                                                         m_clusterEmitPassInfo.get(),
                                                                         m_clusterPullPassInfo.get(),
                                                                         m_alphaCutClusterPullPassInfo.get(),
                                                                         hasAlphaCutCandidate);
                if (decision.useClusterPull)
                {
                    needStaticPullOpaque = true;
                    if (m_hasAlphaCutCasters)
                        needStaticPullAlphaCut = true;
                }
                else
                {
                    needStaticOrdOpaque = true;
                    if (m_hasAlphaCutCasters)
                        needStaticOrdAlphaCut = true;
                }
            }

            if (needStaticPullOpaque && m_clusterPullPassInfo && m_clusterPullPassInfo->pVertShader)
                BindScene(*m_clusterPullPassInfo, *m_scene, frame, staticMc);

            if (needStaticOrdOpaque && m_passInfo && m_passInfo->pVertShader)
                BindScene(*m_passInfo, *m_scene, frame, staticMc);

            if (needStaticPullAlphaCut &&
                m_alphaCutClusterPullPassInfo &&
                m_alphaCutClusterPullPassInfo->pVertShader)
            {
                BindAlphaCutScene(*m_alphaCutClusterPullPassInfo, *m_scene, frame, staticMc);
            }

            if (needStaticOrdAlphaCut && m_alphaCutPassInfo && m_alphaCutPassInfo->pVertShader)
                BindAlphaCutScene(*m_alphaCutPassInfo, *m_scene, frame, staticMc);

            for (uint32_t level = 0; level < kVsmTotalLevels; ++level)
            {
                if (m_dirtyPagesByLevel[level].empty())
                    continue;

                RenderDirtyLevelPages(cmd, level, m_dirtyPagesByLevel[level], frame, regularCount, hasVoxels, voxelCount, staticMc);
            }
        }

        std::array<std::vector<DirtyPage>, kVsmTotalLevels> compositePagesByLevel;
        bool anyComposite = false;
        for (uint32_t level = 0; level < kVsmTotalLevels; ++level)
        {
            const auto &staticPages = m_dirtyPagesByLevel[level];
            const auto &dynamicPages = m_dynamicDirtyPagesByLevel[level];
            if (staticPages.empty() && dynamicPages.empty())
                continue;

            compositePagesByLevel[level].reserve(staticPages.size() + dynamicPages.size());
            compositePagesByLevel[level].insert(compositePagesByLevel[level].end(), staticPages.begin(), staticPages.end());
            compositePagesByLevel[level].insert(compositePagesByLevel[level].end(), dynamicPages.begin(), dynamicPages.end());
            anyComposite = true;
        }

        if (anyComposite)
            CompositeAndDrawDynamicPages(cmd, compositePagesByLevel, frame);

        uint32_t staticCachedEnd = 0u;
        for (const PhysicalPageSlot &slot : m_physicalSlots)
        {
            if (slot.occupied && slot.staticValid)
                ++staticCachedEnd;
        }
        m_stats.staticPagesCached = staticCachedEnd;

        RecordPageMarking(cmd, frame);

        PE_PROFILE_COUNTER("VSM/PagesAllocated", m_stats.allocatedPages);
        PE_PROFILE_COUNTER("VSM/PagesPhysical", m_stats.physicalPages);
        PE_PROFILE_COUNTER("VSM/PagesDirty", m_stats.dirtyPagesLastFrame);
        PE_PROFILE_COUNTER("VSM/PagesCachedHits", m_stats.cachedHitsLastFrame);
        PE_PROFILE_COUNTER("VSM/StaticPagesCached", m_stats.staticPagesCached);
        PE_PROFILE_COUNTER("VSM/DynamicPagesComposited", m_stats.dynamicPagesComposited);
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
        UpdateDescriptorSets();
    }

    void VirtualShadowMapPass::Destroy()
    {
        CommandBuffer::ClearFramebufferCache();

        Image::Destroy(m_physicalAtlas);
        Image::Destroy(m_staticPhysicalAtlas);
        Buffer::Destroy(m_pageTableBuffer);
        DestroyPerFrameBuffers();

        if (m_passInfo)
        {
            CommandBuffer::RetirePipelines(*m_passInfo);
            m_passInfo->DestroyShaders();
        }

        RetireAndResetPassInfo(m_clusterPullPassInfo);
        RetireAndResetPassInfo(m_alphaCutPassInfo);
        RetireAndResetPassInfo(m_alphaCutClusterPullPassInfo);
        RetireAndResetPassInfo(m_dynamicPassInfo);
        RetireAndResetPassInfo(m_dynamicClusterPullPassInfo);
        RetireAndResetPassInfo(m_dynamicAlphaCutPassInfo);
        RetireAndResetPassInfo(m_dynamicAlphaCutClusterPullPassInfo);
        RetireAndResetPassInfo(m_copyTilePassInfo);
        RetireAndResetPassInfo(m_voxelPassInfo);
        RetireAndResetPassInfo(m_clearTilePassInfo);
        RetireAndResetPassInfo(m_markPagesPassInfo);
        RetireAndResetPassInfo(m_cullPassInfo);
        RetireAndResetPassInfo(m_dynamicCullPassInfo);
        RetireAndResetPassInfo(m_binOpaquePassInfo);
        RetireAndResetPassInfo(m_binAlphaCutPassInfo);
        RetireAndResetPassInfo(m_dynamicBinOpaquePassInfo);
        RetireAndResetPassInfo(m_dynamicBinAlphaCutPassInfo);
        RetireAndResetPassInfo(m_clusterTraversePassInfo);
        RetireAndResetPassInfo(m_dynamicClusterTraversePassInfo);
        RetireAndResetPassInfo(m_clusterEmitPassInfo);
        RetireAndResetPassInfo(m_dynamicClusterEmitPassInfo);
        m_masks.Clear();
        m_dynamicMasks.Clear();
        m_maskModuleCount = 0;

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
        for (std::vector<DirtyPage> &levelPages : m_dynamicDirtyPagesByLevel)
        {
            levelPages.clear();
            levelPages.shrink_to_fit();
        }
        m_dynamicScanCursor.fill(0u);

        m_nodeIsDynamic.clear();
        m_nodePrevVisible.clear();
        m_nodeLastAabb.clear();
        m_dynamicNodeIndices.clear();
        m_dynamicSlotList.clear();
        m_dynamicDrawItems.clear();

        m_frameCounter = 0u;
        m_lastExecuteFrameCounter = ~0ull;
        m_gridGeneration = 0u;
        m_pageRemovalVersion = 1ull;
        m_staticMaskVersion = 1ull;
        m_lastReqScanHits = 0u;
        m_spotCache = {};
        m_pendingSpotInvalidate.fill(false);
        m_pointCache = {};
        m_pendingPointInvalidate.fill(false);
        m_alphaCutPresenceGeoVersion = ~0ull;
        m_alphaCutPresenceFullInvVersion = ~0ull;
        m_alphaCutPresenceMeshConstantsVersion = ~0ull;
        m_hasAlphaCutCasters = false;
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
        m_pendingSceneInvalidated = false;
        m_pendingGridChanged = false;
        m_atlasNeedsFullClear = true;
        m_pageTableUploadedOnce = false;
        m_cpuPageTableDirty = true;
        m_stats = {};
        m_depthStencil = nullptr;
        m_scene = nullptr;
    }
} // namespace pe
