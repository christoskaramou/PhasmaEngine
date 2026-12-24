#include "VirtualShadowMapPass.h"
#include "PassInfoUtils.h"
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

        constexpr uint32_t kNoShadowEditorFlag = 256u; // Mesh_Constants::editorFlags, ShadowsVS PeSkipsShadowCaster
        constexpr int32_t kClipmapHalfPages = static_cast<int32_t>(kVsmPagesPerAxis / 2u);
        constexpr float kUpPoleThreshold = 0.95f;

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

        // Crops a level projection to an inclusive page rectangle.
        mat4 PageCrop(uint32_t minX, uint32_t minY, uint32_t maxX, uint32_t maxY, uint32_t pagesPerAxis)
        {
            const float pageUV = 1.0f / static_cast<float>(pagesPerAxis);
            return MakeCropMatrix(static_cast<float>(minX) * pageUV,
                                  static_cast<float>(maxX + 1u) * pageUV,
                                  static_cast<float>(minY) * pageUV,
                                  static_cast<float>(maxY + 1u) * pageUV);
        }

        // Confines drawing to one physical atlas tile.
        void SetTileRect(CommandBuffer *cmd, uint32_t physX, uint32_t physY)
        {
            const uint32_t x = physX * kVsmPageSize;
            const uint32_t y = physY * kVsmPageSize;
            cmd->SetViewport(static_cast<float>(x),
                             static_cast<float>(y),
                             static_cast<float>(kVsmPageSize),
                             static_cast<float>(kVsmPageSize));
            cmd->SetScissor(static_cast<int>(x), static_cast<int>(y), kVsmPageSize, kVsmPageSize);
        }

        BufferBarrierInfo WholeBuffer(Buffer *buffer, PeBarrierSync stage, PeBarrierAccess access)
        {
            return {buffer, stage, access, PE_QUEUE_FAMILY_IGNORED, 0, buffer->Size()};
        }

        Attachment LoadedDepth(Image *image)
        {
            Attachment attachment{};
            attachment.image = image;
            attachment.loadOp = PE_LOAD_OP_LOAD;
            attachment.storeOp = PE_STORE_OP_STORE;
            return attachment;
        }

        VsmRasterSettings ReadRasterSettings(const SceneSettings &gs)
        {
            return {
                .depthBias = {gs.depth_bias[0], gs.depth_bias[1], gs.depth_bias[2]},
                .shadowLodBias = gs.shadow_lod_bias,
                .clusterErrorPixels = gs.cluster_error_pixels,
                .clusterGeometry = gs.cluster_geometry,
                .lodEnabled = gs.lod_enabled,
                .lodBias = gs.lod_bias,
                .lodDistances = {gs.lod_distances[0], gs.lod_distances[1], gs.lod_distances[2]},
            };
        }

        vec3 UpForDirection(const vec3 &direction)
        {
            const bool nearPole = std::abs(glm::dot(direction, vec3(0.0f, 1.0f, 0.0f))) > kUpPoleThreshold;
            return nearPole ? vec3(0.0f, 0.0f, 1.0f) : vec3(0.0f, 1.0f, 0.0f);
        }

        bool HasVertexShader(const PassInfo *info)
        {
            return info && info->pVertShader;
        }

        bool HasRasterShaders(const PassInfo *info)
        {
            return info && info->pVertShader && info->pFragShader;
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

        // A full-tile triangle that overwrites the depth of the page under the viewport.
        void ConfigureTilePassInfo(std::shared_ptr<PassInfo> &info,
                                   const std::string &name,
                                   const std::string &vertShaderPath,
                                   const std::string &fragShaderPath = {})
        {
            if (!info)
                info = std::make_shared<PassInfo>();

            info->name = name;
            info->pVertShader = Shader::Create({
                .sourcePath = vertShaderPath,
                .entryPoint = "mainVS",
                .stage = PE_SHADER_STAGE_VERTEX,
                .defines = std::vector<Define>{},
            });
            if (!fragShaderPath.empty())
            {
                info->pFragShader = Shader::Create({
                    .sourcePath = fragShaderPath,
                    .entryPoint = "mainPS",
                    .stage = PE_SHADER_STAGE_FRAGMENT,
                    .defines = std::vector<Define>{},
                });
            }
            info->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
            info->cullMode = PE_CULL_MODE_NONE;
            info->depthFormat = RHII.GetDepthFormat();
            info->depthTestEnable = true;
            info->depthWriteEnable = true;
            info->depthCompareOp = PE_COMPARE_OP_ALWAYS;
            info->Update();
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

        AABB InflateAabb(AABB box, float pad)
        {
            box.min -= vec3(pad);
            box.max += vec3(pad);
            return box;
        }

        bool AabbApproxEqual(const AABB &a, const AABB &b)
        {
            constexpr float kEps = 1e-4f;
            const vec3 dMin = glm::abs(a.min - b.min);
            const vec3 dMax = glm::abs(a.max - b.max);

            return dMin.x <= kEps && dMin.y <= kEps && dMin.z <= kEps &&
                   dMax.x <= kEps && dMax.y <= kEps && dMax.z <= kEps;
        }

        bool ContainsAabb(const std::vector<AABB> &boxes, const AABB &box)
        {
            return std::any_of(boxes.begin(),
                               boxes.end(),
                               [&](const AABB &other)
                               { return AabbApproxEqual(box, other); });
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
                                         VsmPageRange &range,
                                         bool includeCached = false)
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
                    range = {0, pagesPerAxis - 1u, 0, pagesPerAxis - 1u};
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

            if (maxZ < 0.0f || minZ > 1.0f)
                return false;

            // Directional pages survive clipmap scrolling. An edit outside today's window
            // must still reach the old world keys, including negative local coordinates.
            const bool scrolled = includeCached && !isPerspective;
            if (!scrolled && (maxU < 0.0f || minU > 1.0f || maxV < 0.0f || minV > 1.0f))
                return false;

            const auto page = [=](float uv) -> int64_t
            {
                const float index = std::floor(uv * static_cast<float>(pagesPerAxis));

                // A cached offset is the difference of two signed 32-bit world coordinates.
                constexpr float maxOffset = static_cast<float>(UINT32_MAX);
                if (scrolled)
                    return static_cast<int64_t>(std::clamp(index, -maxOffset, maxOffset));

                return static_cast<int64_t>(std::clamp(index, 0.0f, static_cast<float>(pagesPerAxis - 1u)));
            };
            range = {page(minU), page(maxU), page(minV), page(maxV)};
            return true;
        }

        bool CastsVsmShadow(const Mesh &mesh)
        {
            return mesh.live &&
                   mesh.indexCount != 0u &&
                   IsShadowCasterRenderType(mesh.renderType) &&
                   (!mesh.material || mesh.material->castShadows);
        }

        // World bounds of what the mesh draws this frame, WPO included.
        bool MeshWorldBounds(const Mesh &mesh, const NodeRuntime &rt, AABB &out)
        {
            const bool posed = mesh.skinned && rt.gpuData.skinBoundsOffset != 0u;
            if (posed && IsValidAabb(rt.worldAABB))
                out = rt.worldAABB;
            else if (IsValidAabb(mesh.boundingBox))
                out = TransformAabb(mesh.boundingBox, rt.gpuData.worldMatrix);
            else if (IsValidAabb(rt.worldAABB))
                out = rt.worldAABB;
            else
                return false;

            if (IsValidAabb(out))
                out = InflateAabb(out, MeshWpoPad(mesh));

            return true;
        }

        // Largest sun texel, in screen pixels, a page may have while the sun turns. Zero keeps the requested level.
        constexpr std::array<float, 11> kSunTexelPixels = {
            0.0f, 0.71f, 1.0f, 1.41f, 2.0f, 2.83f, 4.0f, 5.66f, 8.0f, 11.3f, 16.0f};
        constexpr float kStillTexelPixels = 0.5f;
        constexpr float kClipmapReach = 0.45f; // share of its width a level serves around the camera

        // The center 4x4 pages of a clipmap, kept ready in the coarsest ones for camera turns.
        constexpr uint32_t kFirstPinnedPage = kVsmPagesPerAxis / 2u - 2u;
        constexpr uint32_t kLastPinnedPage = kVsmPagesPerAxis / 2u + 1u;

        VsmPixelSize MeasurePixel(const Camera &camera, uint32_t screenHeight)
        {
            const float height = static_cast<float>(std::max(screenHeight, 1u));
            const float projectionScale = std::max(std::abs(camera.GetProjection()[1][1]), 1e-6f);
            const float pixel = 2.0f / (projectionScale * height);
            if (camera.IsOrthographic())
                return {.atCamera = pixel, .perMeter = 0.0f, .radians = 1.0f / height};

            return {.atCamera = 0.0f, .perMeter = pixel, .radians = pixel};
        }

        // The page's square around the camera, in the light space of the view it was requested in.
        struct SunPageArea
        {
            vec2 center;
            float halfSize;
            float nearestReceiver;
            float depthReach;
        };

        SunPageArea MeasureSunPage(const VsmSunPage &page, const VsmSunView &view)
        {
            const float levelWidth = view.level0Width * static_cast<float>(1u << page.level);
            const float pageSize = levelWidth / static_cast<float>(kVsmPagesPerAxis);
            const vec2 center((static_cast<float>(page.worldX) + 0.5f) * pageSize,
                              (static_cast<float>(page.worldY) + 0.5f) * pageSize);
            const vec2 fromCamera = glm::abs(center - vec2(view.cameraLightSpace));
            const vec2 toEdge = glm::max(fromCamera - vec2(pageSize * 0.5f), vec2(0.0f));
            const float edgeDistance = glm::length(toEdge);
            const float finerReach = page.level > 0u ? levelWidth * 0.5f * kClipmapReach : 0.0f;
            const float reach = levelWidth * (page.level + 1u < kVsmClipmapCount ? kClipmapReach : 0.5f);

            return {
                .center = center,
                .halfSize = pageSize * 0.5f,
                .nearestReceiver = std::max(edgeDistance, finerReach),
                .depthReach = std::sqrt(std::max(reach * reach - edgeDistance * edgeDistance, 0.0f)),
            };
        }

        uint32_t CoarsenSunLevel(uint32_t level, float level0Width, float largestTexel)
        {
            const float level0Texel = level0Width / static_cast<float>(kVsmVirtualSize);
            while (level + 1u < kVsmClipmapCount && level0Texel * static_cast<float>(2u << level) <= largestTexel)
                ++level;

            return level;
        }

        struct SunPageRange
        {
            uint32_t level;
            ivec2 first;
            ivec2 last;
        };

        // The pages of one view that cover the receivers of a page requested in another. The receivers' depth is unknown,
        // so the range covers every depth the requested level serves, up to one page of shift.
        SunPageRange CoverSunPage(const VsmSunPage &request,
                                  const VsmSunView &recorded,
                                  const VsmSunView &target,
                                  const mat3 &turn,
                                  const VsmPixelSize &pixel,
                                  float texelPixels)
        {
            // VsmMarkPagesCS also requests the neighbour of a receiver this close to the edge of its page.
            constexpr float kMarkedEdge = 2.0f * 2.0f / static_cast<float>(kVsmPageSize);

            const SunPageArea area = MeasureSunPage(request, recorded);
            const float largestTexel = texelPixels * (pixel.atCamera + pixel.perMeter * area.nearestReceiver);
            const uint32_t level = CoarsenSunLevel(request.level, target.level0Width, largestTexel);
            const float pageSize =
                target.level0Width * static_cast<float>(1u << level) / static_cast<float>(kVsmPagesPerAxis);

            const vec2 center = vec2(turn * vec3(area.center, recorded.cameraLightSpace.z));
            const vec2 turnedSquare = glm::abs(vec2(turn[0])) + glm::abs(vec2(turn[1]));
            const vec2 depthShift = glm::min(glm::abs(vec2(turn[2])) * area.depthReach, vec2(pageSize));
            const vec2 half = turnedSquare * area.halfSize * (1.0f - kMarkedEdge) + depthShift;
            return {
                .level = level,
                .first = ivec2(glm::floor((center - half) / pageSize)),
                .last = ivec2(glm::floor((center + half) / pageSize)),
            };
        }

        // A camera that turns before its requests arrive finds these pages, 16 m or more to every side.
        void PlanPinnedPages(const VsmSunView &target, std::vector<VsmSunPage> &plan)
        {
            constexpr uint32_t kCoarsest = kVsmClipmapCount - 1u;

            for (uint32_t y = kFirstPinnedPage; y <= kLastPinnedPage; ++y)
            {
                for (uint32_t x = kFirstPinnedPage; x <= kLastPinnedPage; ++x)
                {
                    plan.push_back({
                        .level = kCoarsest,
                        .worldX = target.originX[kCoarsest] + static_cast<int32_t>(x),
                        .worldY = target.originY[kCoarsest] + static_cast<int32_t>(y),
                        .fallbackOnly = true,
                    });
                }
            }
        }

        // Adds the pages of the target view that cover the requested ones and are not in the plan yet.
        void PlanSunPages(const std::vector<VsmSunPage> &requests,
                          const VsmSunView &recorded,
                          const VsmSunView &target,
                          const VsmPixelSize &pixel,
                          float texelPixels,
                          std::vector<VsmSunPage> &plan)
        {
            const mat3 turn = mat3(target.lightRotation) * glm::transpose(mat3(recorded.lightRotation));
            std::vector<int32_t> planned(kVsmTotalVirtualPages, -1);
            const auto plannedIndex = [&](uint32_t level, uint32_t localX, uint32_t localY) -> int32_t &
            {
                return planned[level * kVsmPagesPerLevel + localY * kVsmPagesPerAxis + localX];
            };

            for (size_t i = 0u; i < plan.size(); ++i)
            {
                const VsmSunPage &page = plan[i];
                plannedIndex(page.level,
                             static_cast<uint32_t>(page.worldX - target.originX[page.level]),
                             static_cast<uint32_t>(page.worldY - target.originY[page.level])) = static_cast<int32_t>(i);
            }

            for (const VsmSunPage &request : requests)
            {
                const SunPageRange range = CoverSunPage(request, recorded, target, turn, pixel, texelPixels);
                for (int32_t worldY = range.first.y; worldY <= range.last.y; ++worldY)
                {
                    for (int32_t worldX = range.first.x; worldX <= range.last.x; ++worldX)
                    {
                        const uint32_t localX = static_cast<uint32_t>(worldX - target.originX[range.level]);
                        const uint32_t localY = static_cast<uint32_t>(worldY - target.originY[range.level]);
                        if (localX >= kVsmPagesPerAxis || localY >= kVsmPagesPerAxis)
                            continue;

                        int32_t &index = plannedIndex(range.level, localX, localY);
                        if (index < 0)
                        {
                            index = static_cast<int32_t>(plan.size());
                            plan.push_back({range.level, worldX, worldY, request.fallbackOnly});
                        }

                        plan[index].fallbackOnly = plan[index].fallbackOnly && request.fallbackOnly;
                    }
                }
            }
        }
    } // namespace

    void SetShadowDepthBias(CommandBuffer *cmd)
    {
        const auto &gs = Settings::Get<SceneSettings>();
        cmd->SetDepthBias(gs.depth_bias[0], gs.depth_bias[1], gs.depth_bias[2]);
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

    void ConfigureShadowRasterPassInfo(std::shared_ptr<PassInfo> &passInfo,
                                       const std::string &name,
                                       const std::string &shaderPath,
                                       const std::vector<Define> &vertDefines,
                                       const std::string &fragShaderPath)
    {
        if (!passInfo)
            passInfo = std::make_shared<PassInfo>();

        const auto &gs = Settings::Get<SceneSettings>();
        PassInfo &info = *passInfo;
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
        info.depthCompareOp = PE_COMPARE_OP_GREATER_OR_EQUAL;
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
                                  const std::vector<Define> &defines)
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

        ResetCacheState();
        m_stats.physicalPages = kVsmPhysicalPageCount;
        m_scene = nullptr;
    }

    void ConfigureAlphaCutShadow(std::shared_ptr<PassInfo> &info, const char *name, bool generated, bool pull)
    {
        std::vector<Define> defines{{"PE_VSM_ALPHA_CUT", "1"}};
        if (generated)
        {
            defines.push_back({"PE_GENERATED_MASK", "1"});
            defines.push_back({"VISIBILITY", "1"});
        }

        if (pull)
            defines.push_back({"PE_CLUSTER_VERTEX_PULL", "1"});

        ConfigureShadowRasterPassInfo(info,
                                      name,
                                      Path::RuntimeAssets + "Shaders/Shadows/ShadowsVS.hlsl",
                                      defines,
                                      Path::RuntimeAssets + "Shaders/Shadows/VsmAlphaCutPS.hlsl");
    }

    void VirtualShadowMapPass::UpdatePassInfo()
    {
        const std::string shadowsVsPath = Path::RuntimeAssets + "Shaders/Shadows/ShadowsVS.hlsl";
        m_maskEnabled = SceneUsesOpenPBR() && !SceneUsesWebProfile();

        ConfigureShadowRasterPassInfo(m_passInfo, "vsm_shadows_pipeline", shadowsVsPath);
        ConfigureShadowRasterPassInfo(m_dynamicPassInfo, "vsm_dynamic_shadows_pipeline", shadowsVsPath);
        ConfigureAlphaCutShadow(m_alphaCutPassInfo, "vsm_alphacut_shadows_pipeline", m_maskEnabled, false);
        ConfigureAlphaCutShadow(m_dynamicAlphaCutPassInfo, "vsm_dynamic_alphacut_shadows_pipeline", m_maskEnabled, false);

        if (SceneUsesWebProfile())
        {
            RetirePassInfo(m_clusterPullPassInfo);
            RetirePassInfo(m_alphaCutClusterPullPassInfo);
            RetirePassInfo(m_dynamicClusterPullPassInfo);
            RetirePassInfo(m_dynamicAlphaCutClusterPullPassInfo);
        }
        else
        {
            const std::vector<Define> pullDefines{Define{"PE_CLUSTER_VERTEX_PULL", "1"}};
            ConfigureShadowRasterPassInfo(m_clusterPullPassInfo,
                                          "vsm_shadows_cluster_pull_pipeline",
                                          shadowsVsPath,
                                          pullDefines);
            ConfigureShadowRasterPassInfo(m_dynamicClusterPullPassInfo,
                                          "vsm_dynamic_shadows_cluster_pull_pipeline",
                                          shadowsVsPath,
                                          pullDefines);
            ConfigureAlphaCutShadow(m_alphaCutClusterPullPassInfo,
                                    "vsm_alphacut_shadows_cluster_pull_pipeline",
                                    m_maskEnabled,
                                    true);
            ConfigureAlphaCutShadow(m_dynamicAlphaCutClusterPullPassInfo,
                                    "vsm_dynamic_alphacut_shadows_cluster_pull_pipeline",
                                    m_maskEnabled,
                                    true);
        }

        ConfigureShadowRasterPassInfo(m_voxelPassInfo,
                                      "vsm_shadows_voxel_pipeline",
                                      Path::RuntimeAssets + "Shaders/Voxel/VoxelShadowVS.hlsl");
        ConfigureTilePassInfo(m_copyTilePassInfo,
                              "vsm_copy_tile_pipeline",
                              Path::RuntimeAssets + "Shaders/Common/Quad.hlsl",
                              Path::RuntimeAssets + "Shaders/Utilities/RTDepthResolvePS.hlsl");
        ConfigureTilePassInfo(m_clearTilePassInfo,
                              "vsm_clear_tile_pipeline",
                              Path::RuntimeAssets + "Shaders/Shadows/VsmClearTileVS.hlsl");

        ConfigureComputePassInfo(m_markPagesPassInfo,
                                 "vsm_mark_pages_pipeline",
                                 Path::RuntimeAssets + "Shaders/Compute/VsmMarkPagesCS.hlsl");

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
        const uint32_t swapCount = RHII.GetFrameSlotCount();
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
        m_recordedRequests.assign(swapCount, {});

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
        DestroyMeshConstants(m_staticMeshConstants);
        DestroyMeshConstants(m_dynamicMeshConstants);
        m_pageRequestsReadback.clear();
        m_recordedRequests.clear();
    }

    void VirtualShadowMapPass::DestroyMeshConstants(MaskedMeshConstants &copies)
    {
        for (Buffer *&buffer : copies.buffers)
            Buffer::Destroy(buffer);

        copies.buffers.clear();
        copies.synced.clear();
    }

    static Buffer *CreateBinBuffer(const std::string &name, size_t size)
    {
        return Buffer::Create({
            .size = size,
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER |
                     PE_BUFFER_USAGE_INDIRECT_BUFFER |
                     PE_BUFFER_USAGE_TRANSFER_DST,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
            .name = name,
        });
    }

    // One draw count per page, then one overflow count per page.
    static constexpr size_t kBinCounterBytes = 2u * static_cast<size_t>(kVsmMaxDirtyPagesPerLevel) * sizeof(uint32_t);

    static constexpr size_t BinIndirectBytes(uint32_t maxDrawsPerPage)
    {
        return static_cast<size_t>(kVsmMaxDirtyPagesPerLevel) * maxDrawsPerPage * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
    }

    // Static and moving casters of both sun views upload to separate ranges: each bin dispatch reads its own.
    static constexpr uint32_t kBinPageSets = 4u;

    static constexpr uint32_t BinPageOffset(uint32_t level, bool movingCasters)
    {
        const uint32_t set = (IsNextSunLevel(level) ? 2u : 0u) + (movingCasters ? 1u : 0u);
        return (set * kVsmClipmapCount + SunClipmap(level)) * kVsmMaxDirtyPagesPerLevel;
    }

    void VirtualShadowMapPass::EnsureBinBuffers()
    {
        const uint32_t swapCount = RHII.GetFrameSlotCount();
        if (m_binDirtyPages.size() == swapCount &&
            m_binCounters.size() == swapCount &&
            m_binIndirect.size() == swapCount)
        {
            return;
        }

        DestroyBinBuffers();

        const size_t dirtyPagesBytes =
            static_cast<size_t>(kBinPageSets) * kVsmClipmapCount * kVsmMaxDirtyPagesPerLevel * sizeof(DirtyPage);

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

            m_binCounters[i] = CreateBinBuffer("VsmBinCounters_" + std::to_string(i), kBinCounterBytes);
            m_binIndirect[i] = CreateBinBuffer("VsmBinIndirect_" + std::to_string(i), BinIndirectBytes(kVsmMaxDrawsPerPage));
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
        const uint32_t swapCount = RHII.GetFrameSlotCount();
        if (m_binAlphaCutCounters.size() == swapCount && m_binAlphaCutIndirect.size() == swapCount)
            return;

        DestroyAlphaCutBinBuffers();

        m_binAlphaCutCounters.resize(swapCount, nullptr);
        m_binAlphaCutIndirect.resize(swapCount, nullptr);

        for (uint32_t i = 0; i < swapCount; ++i)
        {
            m_binAlphaCutCounters[i] = CreateBinBuffer("VsmBinAlphaCutCounters_" + std::to_string(i), kBinCounterBytes);
            m_binAlphaCutIndirect[i] = CreateBinBuffer("VsmBinAlphaCutIndirect_" + std::to_string(i),
                                                       BinIndirectBytes(kVsmMaxAlphaCutDrawsPerPage));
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

    // Every pass this pipeline owns besides the base class's m_passInfo.
    std::array<std::shared_ptr<PassInfo> *, 21> VirtualShadowMapPass::OwnedPassInfos()
    {
        return {
            &m_clusterPullPassInfo,
            &m_alphaCutPassInfo,
            &m_alphaCutClusterPullPassInfo,
            &m_dynamicPassInfo,
            &m_dynamicClusterPullPassInfo,
            &m_dynamicAlphaCutPassInfo,
            &m_dynamicAlphaCutClusterPullPassInfo,
            &m_copyTilePassInfo,
            &m_voxelPassInfo,
            &m_markPagesPassInfo,
            &m_clearTilePassInfo,
            &m_cullPassInfo,
            &m_dynamicCullPassInfo,
            &m_binOpaquePassInfo,
            &m_binAlphaCutPassInfo,
            &m_dynamicBinOpaquePassInfo,
            &m_dynamicBinAlphaCutPassInfo,
            &m_clusterTraversePassInfo,
            &m_dynamicClusterTraversePassInfo,
            &m_clusterEmitPassInfo,
            &m_dynamicClusterEmitPassInfo,
        };
    }

    std::vector<PassInfo *> VirtualShadowMapPass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> passInfos{m_passInfo.get()};
        for (const std::shared_ptr<PassInfo> *info : OwnedPassInfos())
        {
            if (*info)
                passInfos.push_back(info->get());
        }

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
        const uint32_t swapCount = RHII.GetFrameSlotCount();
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
        const bool rasterActive = !IsFullRayTracing(gs.render_mode);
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

    void VirtualShadowMapPass::DrawCasterList(CommandBuffer *cmd, const CasterList &list, uint32_t page) const
    {
        const uint32_t capacity = m_scene->GetIndirectCapacity();
        if (!list.binned || page >= kVsmMaxDirtyPagesPerLevel)
        {
            cmd->DrawIndexedIndirectCount(list.indirect,
                                          0,
                                          list.counters,
                                          list.counterIndex * sizeof(uint32_t),
                                          capacity);
            return;
        }

        const size_t binOffset =
            static_cast<size_t>(page) * list.maxDrawsPerPage * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        cmd->DrawIndexedIndirectCount(list.binIndirect,
                                      binOffset,
                                      list.binCounters,
                                      static_cast<size_t>(page) * sizeof(uint32_t),
                                      list.maxDrawsPerPage);

        // The overflow count stays zero unless this page's bin was too small.
        cmd->DrawIndexedIndirectCount(list.indirect,
                                      0,
                                      list.binCounters,
                                      static_cast<size_t>(kVsmMaxDirtyPagesPerLevel + page) * sizeof(uint32_t),
                                      capacity);
    }

    // DrawCasterList for the alpha-cut casters whose opacity comes from a generated mask module.
    void VirtualShadowMapPass::DrawMaskCasters(CommandBuffer *cmd,
                                               const OpenPBRMask &masks,
                                               const mat4 &pageViewProj,
                                               const CasterList &list,
                                               uint32_t page) const
    {
        const uint32_t capacity = m_scene->GetIndirectCapacity();
        if (!list.binned || page >= kVsmMaxDirtyPagesPerLevel)
        {
            masks.Draw(cmd, *m_scene, list.indirect, list.counters, list.counterIndex, capacity, true, &pageViewProj);
            return;
        }

        const size_t binOffset =
            static_cast<size_t>(page) * list.maxDrawsPerPage * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        masks.Draw(cmd,
                   *m_scene,
                   list.binIndirect,
                   list.binCounters,
                   page,
                   list.maxDrawsPerPage,
                   true,
                   &pageViewProj,
                   binOffset);
        masks.Draw(cmd,
                   *m_scene,
                   list.indirect,
                   list.binCounters,
                   kVsmMaxDirtyPagesPerLevel + page,
                   capacity,
                   true,
                   &pageViewProj);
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
        const uint32_t swapCount = RHII.GetFrameSlotCount();
        for (uint32_t frame = 0u; frame < swapCount; ++frame)
            UpdateFrameDescriptors(frame, scene);
    }

    VirtualShadowMapPass::CasterPipelines VirtualShadowMapPass::StaticPipelines() const
    {
        return {
            .cull = m_cullPassInfo.get(),
            .traverse = m_clusterTraversePassInfo.get(),
            .emit = m_clusterEmitPassInfo.get(),
            .opaque = m_passInfo.get(),
            .opaquePull = m_clusterPullPassInfo.get(),
            .alphaCut = m_alphaCutPassInfo.get(),
            .alphaCutPull = m_alphaCutClusterPullPassInfo.get(),
            .binOpaque = m_binOpaquePassInfo.get(),
            .binAlphaCut = m_binAlphaCutPassInfo.get(),
        };
    }

    VirtualShadowMapPass::CasterPipelines VirtualShadowMapPass::DynamicPipelines() const
    {
        return {
            .cull = m_dynamicCullPassInfo.get(),
            .traverse = m_dynamicClusterTraversePassInfo.get(),
            .emit = m_dynamicClusterEmitPassInfo.get(),
            .opaque = m_dynamicPassInfo.get(),
            .opaquePull = m_dynamicClusterPullPassInfo.get(),
            .alphaCut = m_dynamicAlphaCutPassInfo.get(),
            .alphaCutPull = m_dynamicAlphaCutClusterPullPassInfo.get(),
            .binOpaque = m_dynamicBinOpaquePassInfo.get(),
            .binAlphaCut = m_dynamicBinAlphaCutPassInfo.get(),
        };
    }

    void VirtualShadowMapPass::CasterPipelineUse::Add(bool clusterPull, bool drawsOpaque, bool drawsAlphaCut)
    {
        (clusterPull ? opaquePull : opaque) |= drawsOpaque;
        (clusterPull ? alphaCutPull : alphaCut) |= drawsAlphaCut;
    }

    VirtualShadowMapPass::ClusterPullDecision VirtualShadowMapPass::EvaluateClusterPull(
        float texelSizeWorld,
        const CasterPipelines &pipelines,
        bool needsAlphaCut) const
    {
        ClusterPullDecision decision{};
        if (!m_scene)
            return decision;

        const ClusterCullPipelines clusterPipelines{pipelines.traverse, pipelines.emit};
        const bool canTraverse = Settings::Get<SceneSettings>().shadow_lod_bias > 0.0f &&
                                 texelSizeWorld > 0.0f &&
                                 pipelines.cull &&
                                 pipelines.cull->pCompShader &&
                                 m_scene->IsClusterTraversalActive(RHII.GetFrameIndex(), clusterPipelines);
        if (!canTraverse)
            return decision;

        if (!m_scene->HasClusterStreamedVertices())
        {
            decision.runClusterTraversal = true;
            return decision;
        }

        const bool streamedBuffersReady = m_scene->GetClusterPositionBuffer() && m_scene->GetClusterAttributeBuffer();
        const bool pullOpaqueReady = HasVertexShader(pipelines.opaquePull);
        const bool pullAlphaCutReady = !needsAlphaCut || HasRasterShaders(pipelines.alphaCutPull);
        if (streamedBuffersReady && pullOpaqueReady && pullAlphaCutReady)
        {
            decision.runClusterTraversal = true;
            decision.useClusterPull = true;
        }

        return decision;
    }

    void VirtualShadowMapPass::BindUsedPipelines(const CasterPipelines &pipelines,
                                                 const CasterPipelineUse &use,
                                                 uint32_t frame,
                                                 Buffer *meshConstants)
    {
        if (use.opaquePull && HasVertexShader(pipelines.opaquePull))
            BindScene(*pipelines.opaquePull, *m_scene, frame, meshConstants);

        if (use.opaque && HasVertexShader(pipelines.opaque))
            BindScene(*pipelines.opaque, *m_scene, frame, meshConstants);

        if (use.alphaCutPull && HasRasterShaders(pipelines.alphaCutPull))
            BindAlphaCutScene(*pipelines.alphaCutPull, *m_scene, frame, meshConstants);

        if (use.alphaCut && HasRasterShaders(pipelines.alphaCut))
            BindAlphaCutScene(*pipelines.alphaCut, *m_scene, frame, meshConstants);
    }

    void VirtualShadowMapPass::CalculateClipmaps(Camera *camera)
    {
        constexpr float kSameSunDirection = 0.9999999f;

        Scene *scene = GetActiveScene();
        const auto &gs = Settings::Get<SceneSettings>();

        const vec3 sunDirection = ResolvePrimaryLightDir(scene);
        TrackSunSpeed(sunDirection);

        // Keep outer clipmap (level 5) wide enough to cover +/-shadow_distance around the camera,
        // with a 32 m L0 floor (3.9 mm texels, 0.5 m pages) so dense courtyards never saturate the
        // 1,024-page physical atlas and thrash visible tiles.
        const float level0Width = std::max(32.0f,
                                           (2.0f * gs.shadow_distance) /
                                               static_cast<float>(1u << (kVsmClipmapCount - 1u)));
        const float minCasterDepth = std::max(gs.shadow_distance, level0Width);

        const bool sunMoved = glm::dot(sunDirection, m_sunView.lightDirection) < kSameSunDirection;
        UpdatePendingInvalidation(scene, sunMoved);

        const vec3 newDirection = !m_cacheInitialized || sunMoved ? sunDirection : m_sunView.lightDirection;
        const float cameraDepth = (m_sunView.lightRotation * vec4(camera->GetPosition(), 1.0f)).z;
        const bool depthShifted = std::abs(cameraDepth - m_sunView.depthCenterZ) > minCasterDepth * 0.25f;
        if (m_pendingGridChanged || m_pendingFullInvalidate)
        {
            // Pages of a dropped cache have to be drawn anyway, so they start on the current sun.
            AimSunView(m_sunView, newDirection, *camera);
            m_drawsNextSunView = false;
        }
        else if (!m_drawsNextSunView && (sunMoved || depthShifted))
        {
            AimSunView(m_nextSunView, newDirection, *camera);
            m_drawsNextSunView = true;
            m_nextSunViewPlanned = false;
        }

        const Image *display = RequireActiveSceneRendererHost().GetDisplayRT();
        m_pixelSize = MeasurePixel(*camera, display ? display->GetHeight() : 1080u);

        UpdateMarkingUniforms(*camera);
        PlaceSunView(m_sunView, *camera, level0Width);
        if (m_drawsNextSunView)
            PlaceSunView(m_nextSunView, *camera, level0Width);
    }

    void VirtualShadowMapPass::UpdatePendingInvalidation(const Scene *scene, bool sunMoved)
    {
        const auto &gs = Settings::Get<SceneSettings>();
        const uint32_t nextRhiFrame = static_cast<uint32_t>(m_lastExecuteFrameCounter) + 1u;
        const bool skippedFrames = m_lastExecuteFrameCounter != ~0ull && RHII.GetFrameCounter() != nextRhiFrame;
        const bool shadowDistanceChanged = std::abs(gs.shadow_distance - m_lastShadowDistance) > 1e-4f;
        const uint64_t fullInvVersion = scene ? scene->GetShadowFullInvalidationVersion() : 0ull;
        const bool sceneInvalidated = fullInvVersion != m_lastFullInvalidationVersion;

        m_pendingShadowDistance = gs.shadow_distance;
        m_pendingRasterSettings = ReadRasterSettings(gs);
        m_pendingGridChanged = m_pendingGridChanged ||
                               !m_cacheInitialized ||
                               shadowDistanceChanged ||
                               (skippedFrames && sunMoved);
        m_pendingSceneInvalidated = m_pendingSceneInvalidated || !m_cacheInitialized || sceneInvalidated;
        m_pendingFullInvalidate = !m_cacheInitialized ||
                                  sceneInvalidated ||
                                  m_pendingRasterSettings != m_cachedRasterSettings;
    }

    void VirtualShadowMapPass::TrackSunSpeed(const vec3 &sunDirection)
    {
        constexpr uint32_t kStoppedFrames = 8u; // scripts may move the sun only every few frames

        if (!m_cacheInitialized)
        {
            m_sunRadiansPerFrame = 0.0f;
            m_sunStillFrames = 0u;
        }
        else if (sunDirection != m_lastSunDirection)
        {
            const float turned = glm::length(sunDirection - m_lastSunDirection);
            m_sunRadiansPerFrame = turned / static_cast<float>(std::min(m_sunStillFrames + 1u, kStoppedFrames));
            m_sunStillFrames = 0u;
        }
        else if (++m_sunStillFrames >= kStoppedFrames)
        {
            m_sunRadiansPerFrame = 0.0f;
        }

        m_lastSunDirection = sunDirection;
    }

    void VirtualShadowMapPass::AimSunView(VsmSunView &view, const vec3 &lightDirection, const Camera &camera) const
    {
        view.lightDirection = lightDirection;
        view.lightRotation = lookAt(vec3(0.0f), lightDirection, UpForDirection(lightDirection));
        view.depthCenterZ = (view.lightRotation * vec4(camera.GetPosition(), 1.0f)).z;
    }

    void VirtualShadowMapPass::UpdateMarkingUniforms(Camera &camera)
    {
        const auto &gs = Settings::Get<SceneSettings>();
        m_ubo.vsmEnabled = 1u;
        m_ubo.vsmScreenWidth = m_depthStencil ? m_depthStencil->GetWidth() : 0u;
        m_ubo.vsmScreenHeight = m_depthStencil ? m_depthStencil->GetHeight() : 0u;
        m_ubo.vsmPointNormalBias = std::abs(gs.shadow_normal_bias);
        m_ubo.vsmPointFilterRadius = std::max(0.0f, gs.shadow_filter_radius);
        const float filterPad = 1.0f + std::max(0.0f, gs.shadow_filter_radius);
        m_ubo.vsmMarkMarginTexels =
            std::clamp(filterPad + std::max(0.0f, gs.shadow_normal_bias) * 2.5f, 1.0f, 64.0f);
        m_ubo.vsmCameraPos = vec4(camera.GetPosition(), gs.shadow_distance);
        m_ubo.vsmInvViewProj = camera.GetInvViewProjection();

        const vec3 forwardDir = camera.GetFront();
        const float forwardLen = glm::length(forwardDir);
        m_ubo.vsmCamForward = vec4(forwardLen > 1e-6f ? (forwardDir / forwardLen) : vec3(0.0f, 0.0f, 1.0f), 0.0f);
    }

    void VirtualShadowMapPass::PlaceSunView(VsmSunView &view, const Camera &camera, float level0Width)
    {
        view.level0Width = level0Width;
        view.cameraLightSpace = vec3(view.lightRotation * vec4(camera.GetPosition(), 1.0f));

        for (uint32_t level = 0u; level < kVsmClipmapCount; ++level)
        {
            const float levelWidth = level0Width * static_cast<float>(1u << level);
            const float halfWidth = levelWidth * 0.5f;
            const float pageWorldSize = levelWidth / static_cast<float>(kVsmPagesPerAxis);
            const float texelSizeWorld = levelWidth / static_cast<float>(kVsmVirtualSize);
            const float splitMaxDist = (level == kVsmClipmapCount - 1u) ? 1e30f : (levelWidth * kClipmapReach);

            const int32_t cameraPageX = static_cast<int32_t>(std::floor(view.cameraLightSpace.x / pageWorldSize));
            const int32_t cameraPageY = static_cast<int32_t>(std::floor(view.cameraLightSpace.y / pageWorldSize));
            const int32_t originPageX = cameraPageX - kClipmapHalfPages;
            const int32_t originPageY = cameraPageY - kClipmapHalfPages;
            if (originPageX != view.originX[level] || originPageY != view.originY[level])
            {
                view.originX[level] = originPageX;
                view.originY[level] = originPageY;
                m_cpuPageTableDirty = true;
            }

            const float centerX = static_cast<float>(cameraPageX) * pageWorldSize;
            const float centerY = static_cast<float>(cameraPageY) * pageWorldSize;

            // Rebuilding the basis from two distant world positions can rotate cached page keys.
            mat4 lightView = view.lightRotation;
            lightView[3] = vec4(-centerX, -centerY, -view.depthCenterZ, 1.0f);

            const float casterDepth = std::max(m_pendingShadowDistance, levelWidth);
            const mat4 lightOrtho = ortho(-halfWidth, halfWidth, -halfWidth, halfWidth, casterDepth, -casterDepth);

            view.viewProj[level] = lightOrtho * lightView;
            m_ubo.vsmLevelParams[level] = vec4(texelSizeWorld, levelWidth, pageWorldSize, splitMaxDist);
        }
    }

    const VsmSunView &VirtualShadowMapPass::SunViewOf(uint32_t level) const
    {
        return IsNextSunLevel(level) ? m_nextSunView : m_sunView;
    }

    const mat4 &VirtualShadowMapPass::LevelViewProj(uint32_t level) const
    {
        if (IsSunLevel(level))
            return SunViewOf(level).viewProj[SunClipmap(level)];

        if (level < kVsmPointLevelBase)
            return m_ubo.vsmSpotViewProj[level - kVsmSpotLevelBase];

        return m_ubo.vsmPointFaceViewProj[level - kVsmPointLevelBase];
    }

    uint32_t VirtualShadowMapPass::LevelPagesPerAxis(uint32_t level) const
    {
        if (IsSunLevel(level))
            return kVsmPagesPerAxis;

        if (level < kVsmPointLevelBase)
            return kVsmSpotPagesPerAxis;

        return kVsmPointPagesPerAxis;
    }

    uint32_t VirtualShadowMapPass::LevelVirtualSize(uint32_t level) const
    {
        if (IsSunLevel(level))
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
        return IsSunLevel(level) ? SunViewOf(level).originX[SunClipmap(level)] : 0;
    }

    int32_t VirtualShadowMapPass::LevelOriginY(uint32_t level) const
    {
        return IsSunLevel(level) ? SunViewOf(level).originY[SunClipmap(level)] : 0;
    }

    float VirtualShadowMapPass::LevelTexelSizeWorld(uint32_t level) const
    {
        if (IsSunLevel(level))
            return m_ubo.vsmLevelParams[SunClipmap(level)].x;

        if (level < kVsmPointLevelBase)
            return m_spotCache[level - kVsmSpotLevelBase].texelSizeWorld;

        const uint32_t pointSlot = (level - kVsmPointLevelBase) / kVsmPointFacesPerLight;
        return m_pointCache[pointSlot].texelSizeWorld;
    }

    bool VirtualShadowMapPass::LocalPageOf(const PhysicalPageSlot &slot, DirtyPage &page) const
    {
        const int32_t localX = slot.worldPageX - LevelOriginX(slot.level);
        const int32_t localY = slot.worldPageY - LevelOriginY(slot.level);
        const int32_t pagesPerAxis = static_cast<int32_t>(LevelPagesPerAxis(slot.level));
        const bool inLevel = localX >= 0 && localX < pagesPerAxis && localY >= 0 && localY < pagesPerAxis;
        if (!inLevel)
            return false;

        const uint32_t physSlot = static_cast<uint32_t>(&slot - m_physicalSlots.data());
        page.localX = static_cast<uint32_t>(localX);
        page.localY = static_cast<uint32_t>(localY);
        page.physX = physSlot % kVsmAtlasPagesPerAxis;
        page.physY = physSlot / kVsmAtlasPagesPerAxis;
        return true;
    }

    mat4 VirtualShadowMapPass::PageViewProj(uint32_t level, const DirtyPage &page) const
    {
        return PageCrop(page.localX, page.localY, page.localX, page.localY, LevelPagesPerAxis(level)) *
               LevelViewProj(level);
    }

    std::array<vec4, 6> VirtualShadowMapPass::PageAreaPlanes(uint32_t level, const std::vector<DirtyPage> &pages) const
    {
        if (!Settings::Get<SceneSettings>().frustum_culling)
        {
            std::array<vec4, 6> keepAll{};
            keepAll.fill(vec4(0.0f, 0.0f, 0.0f, 1.0f));
            return keepAll;
        }

        const uint32_t pagesPerAxis = LevelPagesPerAxis(level);
        uint32_t minX = pagesPerAxis;
        uint32_t minY = pagesPerAxis;
        uint32_t maxX = 0u;
        uint32_t maxY = 0u;
        for (const DirtyPage &page : pages)
        {
            minX = std::min(minX, page.localX);
            minY = std::min(minY, page.localY);
            maxX = std::max(maxX, page.localX);
            maxY = std::max(maxY, page.localY);
        }

        return ExtractFrustumPlanes(PageCrop(minX, minY, maxX, maxY, pagesPerAxis) * LevelViewProj(level));
    }

    static float LocalShadowNearPlane(float range)
    {
        return std::min(std::clamp(range * 0.005f, 0.02f, 0.25f), range * 0.5f);
    }

    static mat4 LocalShadowProjection(float fovy, float range)
    {
        // Both atlases use reverse Z. GLM maps its first plane to zero.
        return glm::perspectiveLH_ZO(fovy, 1.0f, range, LocalShadowNearPlane(range));
    }

    static void WriteSpotView(VsmUniforms &out, uint32_t slot, uint32_t gpuIndex,
                              float range, float resolution, const mat4 &viewProj)
    {
        const float biasScale = std::max(range / resolution, 0.002f);
        out.vsmSpotParams[slot] = vec4(static_cast<float>(gpuIndex), range, biasScale, 1.0f);
        out.vsmSpotViewProj[slot] = viewProj;
    }

    uint32_t VirtualShadowMapPass::SelectSpotViews(Scene *scene,
                                                   std::array<SpotLightCacheState, kVsmMaxSpotLights> &nextStates,
                                                   float resolution)
    {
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
                const mat4 spotView = lookAt(pos, pos + dir, UpForDirection(dir));
                const mat4 spotProj = LocalShadowProjection(fovy, range);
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
                dst.texelSizeWorld = midRangeWidth / resolution;
                ++spotCount;
            }
        }

        return spotCount;
    }

    // A cached light may drift by a quarter of the texel its near plane covers before its pages are redrawn.
    static bool LightMoved(float distance, float nearWidth, uint32_t virtualSize)
    {
        const float nearTexelWorld = nearWidth / static_cast<float>(virtualSize);
        return distance > std::clamp(nearTexelWorld * 0.25f, 1e-6f, 1e-4f);
    }

    static bool RangeChanged(float range, float previousRange)
    {
        return std::abs(range - previousRange) > std::max(previousRange * 1e-5f, 1e-4f);
    }

    static bool LightJumped(float distance, float range, float previousRange)
    {
        return distance > std::max(range * 0.1f, 0.5f) ||
               std::abs(range - previousRange) > std::max(previousRange * 0.2f, 0.5f);
    }

    VirtualShadowMapPass::LocalLightChange VirtualShadowMapPass::CompareSpot(const SpotLightCacheState &next,
                                                                             const SpotLightCacheState &prev)
    {
        LocalLightChange change{};
        const bool differentNode = next.nodeId != prev.nodeId || next.nodeRevision != prev.nodeRevision;
        const bool differentAnonymousLight = !next.nodeId && next.gpuSpotIndex != prev.gpuSpotIndex;
        change.owner = next.active != prev.active || (next.active && (differentNode || differentAnonymousLight));
        if (!next.active || !prev.active)
            return change;

        const float moveDist = glm::length(next.position - prev.position);
        const float angleDelta = std::abs(next.outerHalfAngleDeg - prev.outerHalfAngleDeg);
        const float nearWidth =
            2.0f * LocalShadowNearPlane(prev.range) * std::tan(glm::radians(prev.outerHalfAngleDeg));
        const bool upBasisFlipped = (std::abs(prev.direction.y) > kUpPoleThreshold) !=
                                    (std::abs(next.direction.y) > kUpPoleThreshold);

        change.projection = LightMoved(moveDist, nearWidth, kVsmSpotVirtualSize) ||
                            glm::length(next.direction - prev.direction) > 1e-4f ||
                            upBasisFlipped ||
                            angleDelta > 1e-3f ||
                            RangeChanged(next.range, prev.range);

        constexpr float kCos15Degrees = 0.9659f;
        change.discontinuous = LightJumped(moveDist, next.range, prev.range) ||
                               glm::dot(next.direction, prev.direction) < kCos15Degrees ||
                               upBasisFlipped ||
                               angleDelta > 5.0f;
        return change;
    }

    VirtualShadowMapPass::LocalLightChange VirtualShadowMapPass::ComparePoint(const PointLightCacheState &next,
                                                                              const PointLightCacheState &prev)
    {
        LocalLightChange change{};
        const bool differentNode = next.nodeId != prev.nodeId || next.nodeRevision != prev.nodeRevision;
        const bool differentAnonymousLight = !next.nodeId && next.gpuPointIndex != prev.gpuPointIndex;
        change.owner = next.active != prev.active || (next.active && (differentNode || differentAnonymousLight));
        if (!next.active || !prev.active)
            return change;

        const float moveDist = glm::length(next.position - prev.position);
        const float nearWidth = 2.0f * LocalShadowNearPlane(prev.range);
        change.projection = LightMoved(moveDist, nearWidth, kVsmPointVirtualSize) ||
                            RangeChanged(next.range, prev.range);
        change.discontinuous = LightJumped(moveDist, next.range, prev.range);
        return change;
    }

    void VirtualShadowMapPass::CalculateSpotLights(Scene *scene)
    {
        std::array<SpotLightCacheState, kVsmMaxSpotLights> nextStates{};
        m_ubo.vsmSpotCount = SelectSpotViews(scene, nextStates, kVsmSpotVirtualSize);

        for (uint32_t s = 0u; s < kVsmMaxSpotLights; ++s)
        {
            SpotLightCacheState &next = nextStates[s];
            SpotLightCacheState &cached = m_spotCache[s];
            next.nodeRevision = next.nodeId ? next.nodeId->revision : 0u;

            const LocalLightChange change = CompareSpot(next, cached);
            if (change.owner || change.projection)
            {
                next.ownerGeneration = cached.ownerGeneration + (change.owner || change.discontinuous);
                next.projectionGeneration = cached.projectionGeneration + 1ull;
                m_pendingSpotInvalidate[s] = true;
                cached = next;
            }
            else if (next.active)
            {
                cached.gpuSpotIndex = next.gpuSpotIndex;
            }

            if (cached.active)
            {
                WriteSpotView(m_ubo, s, cached.gpuSpotIndex, cached.range, kVsmSpotVirtualSize, cached.viewProj);
            }
            else
            {
                m_ubo.vsmSpotParams[s] = vec4(0.0f);
                m_ubo.vsmSpotViewProj[s] = mat4(1.0f);
            }
        }
    }

    static void BuildPointFaces(const vec3 &position, float range, mat4 *faces)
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

        const mat4 faceProj = LocalShadowProjection(glm::radians(90.0f), range);
        for (uint32_t f = 0u; f < kVsmPointFacesPerLight; ++f)
        {
            const mat4 faceView = lookAt(position, position + kCubeDirs[f], kCubeUps[f]);
            faces[f] = faceProj * faceView;
        }
    }

    struct PointCandidate
    {
        uint32_t gpuIndex = 0u;
        const NodeId *nodeId = nullptr;
        vec3 position = vec3(0.f);
        float range = 0.f;
        float distSq = 0.f;
    };

    static std::vector<PointCandidate> SelectPointLights(Scene *scene, Camera *camera)
    {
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

        return candidates;
    }

    static void WritePointParams(VsmUniforms &out, uint32_t slot, uint32_t gpuIndex,
                                 const vec3 &position, float range, float texelSizeWorld)
    {
        const float biasScale = std::max(texelSizeWorld, 0.002f);
        out.vsmPointPosRange[slot] = vec4(position, range);
        out.vsmPointParams[slot] = vec4(static_cast<float>(gpuIndex), biasScale, 1.0f, 0.0f);
    }

    void BuildLocalShadowViews(Scene &scene, Camera *camera, VsmUniforms &out)
    {
        out.vsmEnabled = 0u;
        out.vsmSpotCount = 0u;
        out.vsmPointLightCount = 0u;

        const auto &gs = Settings::Get<SceneSettings>();
        if (SceneUsesWebProfile())
            return;

        constexpr float tileSize = 512.0f;
        std::array<VirtualShadowMapPass::SpotLightCacheState, kVsmMaxSpotLights> spots{};
        out.vsmSpotCount = VirtualShadowMapPass::SelectSpotViews(&scene, spots, tileSize);
        for (uint32_t s = 0u; s < out.vsmSpotCount; ++s)
        {
            const auto &spot = spots[s];
            WriteSpotView(out, s, spot.gpuSpotIndex, spot.range, tileSize, spot.viewProj);
        }

        for (const PointCandidate &point : SelectPointLights(&scene, camera))
        {
            const uint32_t p = out.vsmPointLightCount++;
            WritePointParams(out, p, point.gpuIndex, point.position, point.range, point.range / tileSize);
            BuildPointFaces(point.position, point.range, &out.vsmPointFaceViewProj[p * kVsmPointFacesPerLight]);
        }

        if (out.vsmSpotCount || out.vsmPointLightCount)
        {
            out.vsmPointNormalBias = std::abs(gs.shadow_normal_bias);
            out.vsmPointFilterRadius = std::max(0.0f, gs.shadow_filter_radius);
            out.vsmEnabled = 2u;
        }
    }

    std::array<VirtualShadowMapPass::PointLightCacheState, kVsmMaxPointLights>
    VirtualShadowMapPass::AssignPointSlots(Scene *scene, Camera *camera) const
    {
        std::array<PointLightCacheState, kVsmMaxPointLights> slots{};
        const auto assign = [&slots](uint32_t slot, const PointCandidate &candidate)
        {
            slots[slot].active = true;
            slots[slot].gpuPointIndex = candidate.gpuIndex;
            slots[slot].nodeId = candidate.nodeId;
            slots[slot].position = candidate.position;
            slots[slot].range = candidate.range;
        };

        // Keep existing point lights pinned to their previous slots to prevent cache churn when distances cross.
        std::vector<PointCandidate> newcomers;
        for (const PointCandidate &candidate : SelectPointLights(scene, camera))
        {
            bool pinned = false;
            for (uint32_t p = 0u; p < kVsmMaxPointLights && !pinned; ++p)
            {
                const PointLightCacheState &cached = m_pointCache[p];
                const bool sameNode = cached.nodeId == candidate.nodeId;
                const bool sameAnonymousLight = candidate.nodeId || cached.gpuPointIndex == candidate.gpuIndex;
                pinned = !slots[p].active && cached.active && sameNode && sameAnonymousLight;
                if (pinned)
                    assign(p, candidate);
            }

            if (!pinned)
                newcomers.push_back(candidate);
        }

        for (const PointCandidate &candidate : newcomers)
        {
            const auto freeSlot = std::find_if(slots.begin(),
                                               slots.end(),
                                               [](const PointLightCacheState &slot)
                                               { return !slot.active; });
            if (freeSlot != slots.end())
                assign(static_cast<uint32_t>(freeSlot - slots.begin()), candidate);
        }

        return slots;
    }

    void VirtualShadowMapPass::CalculatePointLights(Scene *scene, Camera *camera)
    {
        std::array<PointLightCacheState, kVsmMaxPointLights> nextStates = AssignPointSlots(scene, camera);
        m_ubo.vsmPointLightCount = 0u;

        for (uint32_t p = 0u; p < kVsmMaxPointLights; ++p)
        {
            PointLightCacheState &next = nextStates[p];
            PointLightCacheState &cached = m_pointCache[p];
            next.nodeRevision = next.nodeId ? next.nodeId->revision : 0u;
            if (next.active)
            {
                BuildPointFaces(next.position, next.range, next.faceViewProj.data());
                next.texelSizeWorld = next.range / static_cast<float>(kVsmPointVirtualSize);
                m_ubo.vsmPointLightCount = p + 1u;
            }

            const LocalLightChange change = ComparePoint(next, cached);
            if (change.owner || change.projection)
            {
                next.ownerGeneration = cached.ownerGeneration + (change.owner || change.discontinuous);
                next.projectionGeneration = cached.projectionGeneration + 1ull;
                m_pendingPointInvalidate[p] = true;
                cached = next;
            }
            else if (next.active)
            {
                cached.gpuPointIndex = next.gpuPointIndex;
            }

            mat4 *faces = &m_ubo.vsmPointFaceViewProj[p * kVsmPointFacesPerLight];
            if (cached.active)
            {
                WritePointParams(m_ubo, p, cached.gpuPointIndex, cached.position, cached.range, cached.texelSizeWorld);
                std::copy(cached.faceViewProj.begin(), cached.faceViewProj.end(), faces);
            }
            else
            {
                m_ubo.vsmPointPosRange[p] = vec4(0.0f);
                m_ubo.vsmPointParams[p] = vec4(0.0f);
                std::fill_n(faces, kVsmPointFacesPerLight, mat4(1.0f));
            }
        }
    }

    void VirtualShadowMapPass::InvalidateLevels(uint32_t firstLevel, uint32_t levelCount)
    {
        bool erasedAny = false;

        for (PhysicalPageSlot &slot : m_physicalSlots)
        {
            const bool inRange = slot.level >= firstLevel && slot.level < firstLevel + levelCount;
            if (!slot.occupied || !inRange)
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

        UploadUniforms();
        UpdateFrameDescriptors(RHII.GetFrameIndex(), scene);
    }

    void VirtualShadowMapPass::UploadUniforms()
    {
        std::copy(m_sunView.viewProj.begin(), m_sunView.viewProj.end(), m_ubo.vsmViewProj);

        BufferRange range{};
        range.data = &m_ubo;
        range.size = sizeof(VsmUniforms);
        range.offset = 0;
        m_uniforms[RHII.GetFrameIndex()]->Copy(1, &range, false);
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

    void VirtualShadowMapPass::InvalidateCache(uint64_t fullInvVersion, uint64_t transformVersion)
    {
        for (PhysicalPageSlot &slot : m_physicalSlots)
            slot = {};

        m_worldKeyToSlot.clear();
        m_lastShadowDistance = m_pendingShadowDistance;
        m_cachedRasterSettings = m_pendingRasterSettings;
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
            m_nodePrevVisible[ni] = rt.gpuData.renderVisible != 0u ? 1u : 0u;
            m_nodeLastAabb[ni] = IsValidAabb(rt.worldAABB) ? InflateAabb(rt.worldAABB, wpoPad) : rt.worldAABB;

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

        CasterChanges changes;
        for (uint32_t nodeIndex = 0u; nodeIndex < nodeCount; ++nodeIndex)
            TrackCasterNode(nodeIndex, changes);

        for (const AABB &dirty : dirtyBounds)
        {
            if (ContainsAabb(changes.matchedBounds, dirty))
                continue;

            // A new pose inside unchanged bounds only moves a caster the static pages never held.
            if (ContainsAabb(changes.posedInPlaceBounds, dirty))
                changes.dynamicBounds.push_back(dirty);
            else
                changes.staticBounds.push_back(dirty);
        }

        InvalidatePagesInBounds(changes.staticBounds, true);
        InvalidatePagesInBounds(changes.dynamicBounds, false);

        if (changes.dynamicSetChanged)
            RebuildDynamicSlots();
    }

    // Compares one node with what the pages were drawn from. A node that moves once stays dynamic.
    void VirtualShadowMapPass::TrackCasterNode(uint32_t nodeIndex, CasterChanges &changes)
    {
        uint8_t &wasVisible = m_nodePrevVisible[nodeIndex];
        AABB &lastAabb = m_nodeLastAabb[nodeIndex];
        const bool lastAabbValid = IsValidAabb(lastAabb);

        const NodeId *node = m_scene->GetNodeId(nodeIndex);
        if (!node || !m_scene->IsNodeHierarchyEnabled(node) || m_scene->GetNodeRuntime(node).gpuPending)
        {
            if (wasVisible != 0u && lastAabbValid)
                changes.staticBounds.push_back(lastAabb);

            wasVisible = 0u;
            return;
        }

        const NodeRuntime &rt = m_scene->GetNodeRuntime(node);
        const float wpoPad = NodeWpoPad(*m_scene, node);
        const bool aabbValid = IsValidAabb(rt.worldAABB);
        const AABB aabb = aabbValid ? InflateAabb(rt.worldAABB, wpoPad) : rt.worldAABB;

        const uint8_t visible = rt.gpuData.renderVisible != 0u ? 1u : 0u;
        const bool moved = rt.gpuData.worldMatrix != rt.gpuData.previousWorldMatrix || visible != wasVisible;
        const bool aabbChanged = aabbValid && (!lastAabbValid || !AabbApproxEqual(aabb, lastAabb));

        const bool wasDynamic = m_nodeIsDynamic[nodeIndex] != 0u;
        const bool becomesDynamic = !wasDynamic && (moved || wpoPad > 0.0f);
        const bool dynamicChanged = wasDynamic && (moved || aabbChanged);
        if (!becomesDynamic && !dynamicChanged)
        {
            if (wasDynamic && aabbValid && rt.gpuData.skinBoundsOffset != 0u)
                changes.posedInPlaceBounds.push_back(rt.worldAABB);

            return;
        }

        if (becomesDynamic)
        {
            m_nodeIsDynamic[nodeIndex] = 1u;
            changes.dynamicSetChanged = true;
        }

        // The static pages still hold a caster that only now becomes dynamic.
        std::vector<AABB> &invalidBounds = becomesDynamic ? changes.staticBounds : changes.dynamicBounds;
        if (lastAabbValid)
        {
            invalidBounds.push_back(lastAabb);
            changes.matchedBounds.push_back(InflateAabb(lastAabb, -wpoPad));
        }

        if (aabbValid)
        {
            invalidBounds.push_back(aabb);
            changes.matchedBounds.push_back(rt.worldAABB);
        }

        wasVisible = visible;
        lastAabb = aabb;
    }

    template <class Predicate>
    VirtualShadowMapPass::LevelSlots VirtualShadowMapPass::CollectLevelSlots(Predicate &&wanted) const
    {
        LevelSlots slots;
        for (uint32_t i = 0u; i < kVsmPhysicalPageCount; ++i)
        {
            const PhysicalPageSlot &slot = m_physicalSlots[i];
            if (slot.occupied && slot.level < kVsmTotalLevels && wanted(slot))
                slots[slot.level].push_back(i);
        }

        return slots;
    }

    // Visits the pages a caster can touch. A visit that returns true drops the page from the list.
    template <class Visit>
    void VirtualShadowMapPass::VisitCasterPages(const AABB &bounds,
                                                uint32_t level,
                                                std::vector<uint32_t> &levelSlots,
                                                Visit &&visit)
    {
        VsmPageRange range;
        if (levelSlots.empty() || !ComputeCasterLevelPageRange(bounds,
                                                               LevelViewProj(level),
                                                               LevelPagesPerAxis(level),
                                                               LevelVirtualSize(level),
                                                               !IsSunLevel(level),
                                                               range,
                                                               true))
        {
            return;
        }

        const int64_t originX = LevelOriginX(level);
        const int64_t originY = LevelOriginY(level);
        for (size_t i = levelSlots.size(); i > 0; --i)
        {
            PhysicalPageSlot &slot = m_physicalSlots[levelSlots[i - 1u]];
            const int64_t pageX = static_cast<int64_t>(slot.worldPageX) - originX;
            const int64_t pageY = static_cast<int64_t>(slot.worldPageY) - originY;
            if (!range.Contains(pageX, pageY) || !visit(slot))
                continue;

            levelSlots[i - 1u] = levelSlots.back();
            levelSlots.pop_back();
        }
    }

    void VirtualShadowMapPass::InvalidateWpoDynamicPages()
    {
        if (!m_scene || m_dynamicNodeIndices.empty())
            return;

        const std::vector<WpoCaster> casters = GatherWpoCasters();
        if (casters.empty())
            return;

        LevelSlots cleanSlots = CollectLevelSlots([](const PhysicalPageSlot &slot)
                                                  { return slot.staticValid && !slot.dynamicDirty; });
        const auto markDirty = [](PhysicalPageSlot &slot)
        {
            slot.dynamicDirty = true;
            return true;
        };

        for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
        {
            // Keep near clipmaps (L0/L1) animating every frame; stagger coarser clipmaps where world texels
            // are large so animated foliage/curtains stay smooth without redundant full-atlas re-composites.
            const bool local = !IsSunLevel(level);
            const uint32_t clipmap = SunClipmap(level);
            const uint32_t frameStride = local || clipmap < 2u ? 1u : 1u << (clipmap - 1u);
            if ((m_frameCounter & (frameStride - 1u)) != 0u)
                continue;

            const float minVisiblePad = local ? 0.0f : LevelTexelSizeWorld(level) * 0.5f;
            for (const WpoCaster &caster : casters)
            {
                if (caster.pad >= minVisiblePad)
                    VisitCasterPages(caster.bounds, level, cleanSlots[level], markDirty);
            }
        }
    }

    std::vector<VirtualShadowMapPass::WpoCaster> VirtualShadowMapPass::GatherWpoCasters() const
    {
        std::vector<WpoCaster> casters;
        for (uint32_t nodeIndex : m_dynamicNodeIndices)
        {
            const NodeId *node = m_scene->GetNodeId(nodeIndex);
            if (!node || !m_scene->IsNodeHierarchyEnabled(node))
                continue;

            const NodeRuntime &rt = m_scene->GetNodeRuntime(node);
            if (rt.gpuPending || rt.gpuData.renderVisible == 0u)
                continue;

            const float wpoPad = NodeWpoPad(*m_scene, node);
            if (wpoPad > 0.0f && IsValidAabb(rt.worldAABB))
                casters.push_back({InflateAabb(rt.worldAABB, wpoPad), wpoPad});
        }

        return casters;
    }

    void VirtualShadowMapPass::InvalidatePagesInBounds(const std::vector<AABB> &bounds, bool staticInvalidate)
    {
        if (bounds.empty())
            return;

        LevelSlots slots = CollectLevelSlots([](const PhysicalPageSlot &)
                                             { return true; });
        bool freedAny = false;
        bool markedAny = false;

        const auto freePage = [&](PhysicalPageSlot &slot)
        {
            m_worldKeyToSlot.erase(WorldPageKey{slot.level, slot.worldPageX, slot.worldPageY});
            slot = {};
            freedAny = true;
            return true;
        };
        const auto markDynamicDirty = [&](PhysicalPageSlot &slot)
        {
            if (slot.staticValid && !slot.dynamicDirty)
            {
                slot.dynamicDirty = true;
                markedAny = true;
            }

            return false;
        };

        for (const AABB &aabb : bounds)
        {
            for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
            {
                if (staticInvalidate)
                    VisitCasterPages(aabb, level, slots[level], freePage);
                else
                    VisitCasterPages(aabb, level, slots[level], markDynamicDirty);
            }
        }

        if (freedAny || markedAny)
            ++m_stats.invalidations;

        if (freedAny)
        {
            ++m_pageRemovalVersion;
            m_cpuPageTableDirty = true;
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
        const uint64_t graceFrames = static_cast<uint64_t>(RHII.GetFrameSlotCount()) + 2ull;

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

            // A newly assigned fallback still has a draw queued for this tile.
            const bool cachedFallback = slot.fallbackOnly && slot.staticValid;
            if (allowEvictFallback && cachedFallback && slot.lastUsedFrame < oldestFallbackFrame)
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

    VirtualShadowMapPass::RequestState VirtualShadowMapPass::CurrentRequestState() const
    {
        RequestState state{};
        state.gridGeneration = m_gridGeneration;
        state.pageRemovalVersion = m_pageRemovalVersion;
        state.originX = m_sunView.originX;
        state.originY = m_sunView.originY;

        for (uint32_t s = 0u; s < kVsmMaxSpotLights; ++s)
        {
            state.spotOwners[s] = m_spotCache[s].ownerGeneration;
            state.spotProjections[s] = m_spotCache[s].projectionGeneration;
        }

        for (uint32_t p = 0u; p < kVsmMaxPointLights; ++p)
        {
            state.pointOwners[p] = m_pointCache[p].ownerGeneration;
            state.pointProjections[p] = m_pointCache[p].projectionGeneration;
        }

        return state;
    }

    // Keeps a cached page alive, or queues it to be drawn. Returns whether it was cached.
    bool VirtualShadowMapPass::RequestPage(uint32_t level,
                                           uint32_t localX,
                                           uint32_t localY,
                                           bool fallbackOnly,
                                           bool visible)
    {
        const WorldPageKey key{
            level,
            LevelOriginX(level) + static_cast<int32_t>(localX),
            LevelOriginY(level) + static_cast<int32_t>(localY),
        };

        const auto cached = m_worldKeyToSlot.find(key);
        if (cached != m_worldKeyToSlot.end())
        {
            PhysicalPageSlot &slot = m_physicalSlots[cached->second];
            if (slot.lastUsedFrame != m_frameCounter)
            {
                slot.lastUsedFrame = m_frameCounter;
                slot.fallbackOnly = fallbackOnly;
            }
            else if (!fallbackOnly)
            {
                slot.fallbackOnly = false;
            }

            if (visible && !IsNextSunLevel(level))
                m_lastActiveSlots.push_back(cached->second);

            return true;
        }

        const auto [queued, inserted] = m_queuedMissKeys.emplace(key, m_pendingMisses.size());
        if (inserted)
            m_pendingMisses.push_back({level, localX, localY, key.worldX, key.worldY, fallbackOnly});

        RequestedMiss &miss = m_pendingMisses[queued->second];
        miss.fallbackOnly = miss.fallbackOnly && fallbackOnly;
        miss.visible = miss.visible || visible;
        return false;
    }

    // Keep the center 4x4 pages of the two coarsest clipmaps (+-32 m and +-16 m) around the camera, so fast turns
    // and pans always have cached fallback coverage during readback latency.
    uint32_t VirtualShadowMapPass::PinCoarseClipmapPages()
    {
        uint32_t hits = 0u;
        for (uint32_t level : {kVsmClipmapCount - 1u, kVsmClipmapCount - 2u})
        {
            for (uint32_t y = kFirstPinnedPage; y <= kLastPinnedPage; ++y)
            {
                for (uint32_t x = kFirstPinnedPage; x <= kLastPinnedPage; ++x)
                    hits += RequestPage(level, x, y, true, false) ? 1u : 0u;
            }
        }

        return hits;
    }

    // The page request words the GPU wrote when this frame slot was last recorded, or null.
    const uint32_t *VirtualShadowMapPass::RecordedRequestWords(uint32_t frame) const
    {
        const bool recorded = frame < m_recordedRequests.size() && m_recordedRequests[frame].valid;
        const bool readbackMapped = frame < m_pageRequestsReadback.size() &&
                                    m_pageRequestsReadback[frame] &&
                                    m_pageRequestsReadback[frame]->Data();
        if (!recorded || !readbackMapped)
            return nullptr;

        return static_cast<const uint32_t *>(m_pageRequestsReadback[frame]->Data());
    }

    void VirtualShadowMapPass::GatherSunRequests(const uint32_t *requests, const VsmSunView &recorded)
    {
        constexpr uint32_t kWordsPerChunk = 8u;
        constexpr uint32_t kEmptyChunk[kWordsPerChunk]{};
        constexpr uint32_t kReceiverRequest = 1u; // VsmMarkPagesCS VSM_REQUEST_RECEIVER
        static_assert(kVsmPagesPerAxis % kWordsPerChunk == 0u, "Clipmap rows are scanned in whole chunks");

        m_sunRequests.clear();
        for (uint32_t firstWord = 0u; firstWord < kVsmTotalVirtualPages; firstWord += kWordsPerChunk)
        {
            // Copied out first: readback memory is slow to read twice.
            uint32_t chunk[kWordsPerChunk];
            std::memcpy(chunk, requests + firstWord, sizeof(chunk));
            if (std::memcmp(chunk, kEmptyChunk, sizeof(chunk)) == 0)
                continue;

            const uint32_t level = firstWord / kVsmPagesPerLevel;
            const uint32_t localY = firstWord % kVsmPagesPerLevel / kVsmPagesPerAxis;
            const uint32_t firstX = firstWord % kVsmPagesPerAxis;
            for (uint32_t i = 0u; i < kWordsPerChunk; ++i)
            {
                if (chunk[i] == 0u)
                    continue;

                m_sunRequests.push_back({
                    .level = level,
                    .worldX = recorded.originX[level] + static_cast<int32_t>(firstX + i),
                    .worldY = recorded.originY[level] + static_cast<int32_t>(localY),
                    .fallbackOnly = (chunk[i] & kReceiverRequest) == 0u,
                });
            }
        }
    }

    // Requests the gathered pages from the view on screen. Returns how many were cached.
    uint32_t VirtualShadowMapPass::RequestSunPages(const VsmSunView &recorded)
    {
        const bool sameGrid = recorded.lightRotation == m_sunView.lightRotation &&
                              recorded.level0Width == m_sunView.level0Width;
        const float texelPixels = kSunTexelPixels[m_sunDetail];

        uint32_t hits = 0u;
        const auto request = [&](const VsmSunPage &page)
        {
            const uint32_t localX = static_cast<uint32_t>(page.worldX - m_sunView.originX[page.level]);
            const uint32_t localY = static_cast<uint32_t>(page.worldY - m_sunView.originY[page.level]);
            if (localX < kVsmPagesPerAxis && localY < kVsmPagesPerAxis)
                hits += RequestPage(page.level, localX, localY, page.fallbackOnly, true) ? 1u : 0u;
        };
        const auto keepsRequestedLevel = [&](const VsmSunPage &page)
        {
            const WorldPageKey key{page.level, page.worldX, page.worldY};
            return sameGrid && (texelPixels == 0.0f || m_worldKeyToSlot.contains(key));
        };

        const auto toPlan = std::stable_partition(m_sunRequests.begin(), m_sunRequests.end(), keepsRequestedLevel);
        std::for_each(m_sunRequests.begin(), toPlan, request);
        m_sunRequests.erase(m_sunRequests.begin(), toPlan);
        if (m_sunRequests.empty())
            return hits;

        m_sunPlan.clear();
        PlanSunPages(m_sunRequests, recorded, m_sunView, m_pixelSize, texelPixels, m_sunPlan);
        std::for_each(m_sunPlan.begin(), m_sunPlan.end(), request);
        return hits;
    }

    // One spot map or one point face.
    uint32_t VirtualShadowMapPass::ScanLocalRequests(const uint32_t *requests, uint32_t level)
    {
        const uint32_t pagesPerAxis = LevelPagesPerAxis(level);
        const uint32_t *levelRequests = requests + LevelPageTableOffset(level);

        uint32_t hits = 0u;
        for (uint32_t page = 0u; page < pagesPerAxis * pagesPerAxis; ++page)
        {
            if (levelRequests[page] != 0u)
                hits += RequestPage(level, page % pagesPerAxis, page / pagesPerAxis, false, true) ? 1u : 0u;
        }

        return hits;
    }

    // Replays the pages the GPU asked for when this frame slot was last recorded. Returns the cached ones.
    uint32_t VirtualShadowMapPass::ApplyRecordedRequests(uint32_t frame, bool invalidate)
    {
        const uint32_t *requests = RecordedRequestWords(frame);
        if (!requests)
            return 0u;

        const uint32_t summary = requests[kVsmRequestSummarySlot];
        const bool anyRequest = (summary & 1u) != 0u;
        const bool anyMiss = (summary & 2u) != 0u;
        if (!anyRequest)
        {
            m_lastReqScanHits = 0u;
            m_lastActiveSlots.clear();
            return 0u;
        }

        // Nothing changed and the GPU found every page: refresh the last scan's slots without scanning again.
        const RequestState &state = m_recordedRequests[frame].state;
        if (!anyMiss && !invalidate && state == CurrentRequestState())
        {
            for (uint32_t physSlot : m_lastActiveSlots)
            {
                if (m_physicalSlots[physSlot].occupied)
                    m_physicalSlots[physSlot].lastUsedFrame = m_frameCounter;
            }

            return m_lastReqScanHits;
        }

        m_lastActiveSlots.clear();
        GatherSunRequests(requests, m_recordedRequests[frame].sunView);
        uint32_t hits = RequestSunPages(m_recordedRequests[frame].sunView);

        for (uint32_t s = 0u; s < kVsmMaxSpotLights; ++s)
        {
            if (m_spotCache[s].active && state.spotOwners[s] == m_spotCache[s].ownerGeneration)
                hits += ScanLocalRequests(requests, kVsmSpotLevelBase + s);
        }

        for (uint32_t p = 0u; p < kVsmMaxPointLights; ++p)
        {
            if (!m_pointCache[p].active || state.pointOwners[p] != m_pointCache[p].ownerGeneration)
                continue;

            for (uint32_t face = 0u; face < kVsmPointFacesPerLight; ++face)
                hits += ScanLocalRequests(requests, kVsmPointLevelBase + p * kVsmPointFacesPerLight + face);
        }

        m_lastReqScanHits = hits;
        return hits;
    }

    // Pages a low budget must draw first: coarse sun coverage on screen, then spot and point receivers, then the coarse
    // pages kept ready for camera turns, then the finer clipmaps.
    static uint32_t MissPriority(uint32_t level, bool visible)
    {
        const bool local = !IsSunLevel(level);
        const bool coarse = !local && SunClipmap(level) >= kVsmClipmapCount - 2u;
        if (coarse)
            return visible ? 3u : 1u;

        return local ? 2u : 0u;
    }

    // Clipmaps are centered on the camera, so this orders their pages nearest first.
    static int32_t SquaredPagesFromCamera(uint32_t level, uint32_t localX, uint32_t localY)
    {
        if (!IsSunLevel(level))
            return 0;

        const int32_t x = static_cast<int32_t>(2u * localX + 1u) - 2 * kClipmapHalfPages;
        const int32_t y = static_cast<int32_t>(2u * localY + 1u) - 2 * kClipmapHalfPages;
        return x * x + y * y;
    }

    void VirtualShadowMapPass::AssignPage(uint32_t physSlot, const RequestedMiss &miss)
    {
        PhysicalPageSlot &slot = m_physicalSlots[physSlot];
        if (slot.occupied)
        {
            m_worldKeyToSlot.erase(WorldPageKey{slot.level, slot.worldPageX, slot.worldPageY});
            ++m_pageRemovalVersion;
        }

        slot = {};
        slot.occupied = true;
        slot.fallbackOnly = miss.fallbackOnly;
        slot.level = miss.level;
        slot.worldPageX = miss.worldX;
        slot.worldPageY = miss.worldY;
        slot.lastUsedFrame = m_frameCounter;

        m_worldKeyToSlot[WorldPageKey{miss.level, miss.worldX, miss.worldY}] = physSlot;
        if (!IsNextSunLevel(miss.level))
            m_lastActiveSlots.push_back(physSlot);

        m_dirtyPagesByLevel[miss.level].push_back({
            .localX = miss.localX,
            .localY = miss.localY,
            .physX = physSlot % kVsmAtlasPagesPerAxis,
            .physY = physSlot / kVsmAtlasPagesPerAxis,
        });
    }

    // Gives missing pages a physical slot, up to the redraw budget. Returns how many will be drawn this frame.
    uint32_t VirtualShadowMapPass::AllocateMissingPages(uint32_t pageLimit)
    {
        if (m_pendingMisses.empty())
            return 0u;

        std::stable_sort(m_pendingMisses.begin(),
                         m_pendingMisses.end(),
                         [](const RequestedMiss &a, const RequestedMiss &b)
                         {
                             const uint32_t priorityA = MissPriority(a.level, a.visible);
                             const uint32_t priorityB = MissPriority(b.level, b.visible);
                             if (priorityA != priorityB)
                                 return priorityA > priorityB;

                             if (a.level != b.level)
                                 return a.level > b.level;

                             return SquaredPagesFromCamera(a.level, a.localX, a.localY) <
                                    SquaredPagesFromCamera(b.level, b.localX, b.localY);
                         });

        constexpr uint32_t kMaxFallbackOnlyPages = 128u;
        uint32_t fallbackOnlyCount = 0u;
        for (const PhysicalPageSlot &slot : m_physicalSlots)
        {
            if (slot.occupied && slot.fallbackOnly)
                ++fallbackOnlyCount;
        }

        uint32_t allocated = 0u;
        for (const RequestedMiss &miss : m_pendingMisses)
        {
            if (allocated >= pageLimit)
                break;

            const bool reuseFallback = miss.fallbackOnly && fallbackOnlyCount >= kMaxFallbackOnlyPages;
            const uint32_t physSlot = reuseFallback ? AllocateOldestFallbackSlot() : AllocateOrEvictSlot(!miss.fallbackOnly);
            if (physSlot == UINT32_MAX)
            {
                if (reuseFallback)
                    continue;

                break;
            }

            const PhysicalPageSlot &evicted = m_physicalSlots[physSlot];
            if (evicted.occupied && evicted.fallbackOnly && fallbackOnlyCount > 0u)
                --fallbackOnlyCount;

            if (miss.fallbackOnly)
                ++fallbackOnlyCount;

            AssignPage(physSlot, miss);
            ++allocated;
        }

        if (allocated > 0u)
            m_cpuPageTableDirty = true;

        return allocated;
    }

    // Queues cached pages whose moving casters changed. A level over its cap resumes at its cursor next frame.
    void VirtualShadowMapPass::ScheduleDynamicComposites()
    {
        const auto startCursor = m_dynamicScanCursor;
        uint32_t scheduled = 0u;
        uint32_t wrapEnd = 0u;

        // Visit each level's suffix first, then its prefix, without rescanning the atlas per level.
        for (const bool wrapped : {false, true})
        {
            const uint32_t scanEnd = wrapped ? wrapEnd : kVsmPhysicalPageCount;
            for (uint32_t physSlot = 0u; physSlot < scanEnd; ++physSlot)
            {
                const PhysicalPageSlot &slot = m_physicalSlots[physSlot];
                if (!slot.occupied || !slot.staticValid)
                    continue;

                // A page of the next sun view catches up with its moving casters once it is on screen.
                if (!slot.dynamicDirty || slot.level >= kVsmNextSunLevelBase)
                    continue;

                const bool beforeCursor = physSlot < startCursor[slot.level];
                if (beforeCursor != wrapped)
                {
                    if (beforeCursor)
                        wrapEnd = physSlot + 1u;

                    continue;
                }

                std::vector<DirtyPage> &levelPages = m_dynamicDirtyPagesByLevel[slot.level];
                const size_t levelTotal = levelPages.size() + m_dirtyPagesByLevel[slot.level].size();
                DirtyPage page{};
                if (!LocalPageOf(slot, page) || levelTotal >= kVsmMaxDirtyPagesPerLevel)
                    continue;

                levelPages.push_back(page);
                ++scheduled;
                m_dynamicScanCursor[slot.level] = (physSlot + 1u) % kVsmPhysicalPageCount;
            }
        }

        m_stats.dynamicPagesComposited = scheduled;
        m_stats.totalDynamicComposites += scheduled;
    }

    // Picks the finest pages of the next sun view that fit the atlas next to the current ones and arrive before the
    // shadows would visibly step: a caster as far as the receiver then moves its shadow by at most one texel per view.
    void VirtualShadowMapPass::PlanNextSunView(const VsmSunView &recorded, uint32_t pageLimit)
    {
        constexpr uint32_t kMostPages = 480u; // two whole views and the local lights share the atlas
        constexpr uint32_t kLastDetail = static_cast<uint32_t>(kSunTexelPixels.size()) - 1u;

        const auto plan = [&](uint32_t detail)
        {
            m_sunPlan.clear();
            PlanPinnedPages(m_nextSunView, m_sunPlan);
            PlanSunPages(m_sunRequests, recorded, m_nextSunView, m_pixelSize, kSunTexelPixels[detail], m_sunPlan);
        };
        if (m_nextSunViewPlanned)
        {
            plan(m_nextSunDetail);
            return;
        }

        const uint32_t pagesInUse = static_cast<uint32_t>(
            std::count_if(m_physicalSlots.begin(),
                          m_physicalSlots.end(),
                          [this](const PhysicalPageSlot &slot)
                          { return slot.occupied && slot.lastUsedFrame + 1u >= m_frameCounter; }));
        const uint32_t freePages = kVsmPhysicalPageCount - pagesInUse;
        const uint32_t capacity = std::clamp(freePages, pageLimit, kMostPages);

        const uint32_t currentDetail = m_sunDetail;
        for (m_nextSunDetail = currentDetail > 0u ? currentDetail - 1u : 0u;; ++m_nextSunDetail)
        {
            plan(m_nextSunDetail);

            // A finer view than the last one needs a margin, or the detail would flip between two steps.
            uint32_t pages = static_cast<uint32_t>(m_sunPlan.size());
            if (m_nextSunDetail < currentDetail)
                pages += pages / 4u;

            const uint32_t frames = (pages + pageLimit - 1u) / pageLimit;
            const float shadowStep = m_sunRadiansPerFrame * static_cast<float>(frames);
            const float hiddenStep = std::max(kSunTexelPixels[m_nextSunDetail], kStillTexelPixels) * m_pixelSize.radians;
            const bool stepsUnseen = frames <= 1u || shadowStep <= hiddenStep;
            if ((pages <= capacity && stepsUnseen) || m_nextSunDetail == kLastDetail)
                break;
        }

        m_nextSunViewPlanned = true;
    }

    // Draws pages of the next sun view while the current one stays on screen, and shows it once it is complete.
    uint32_t VirtualShadowMapPass::DrawNextSunView(uint32_t frame, uint32_t pageLimit)
    {
        const uint32_t *requests = RecordedRequestWords(frame);
        if (!requests)
            return 0u;

        // Pages the current view or a local light still misses get up to half of the budget.
        const uint32_t nextViewLimit = pageLimit - std::min(pageLimit / 2u, m_waitingPages);
        const VsmSunView &recorded = m_recordedRequests[frame].sunView;
        GatherSunRequests(requests, recorded);
        PlanNextSunView(recorded, pageLimit);

        for (const VsmSunPage &page : m_sunPlan)
        {
            RequestPage(kVsmNextSunLevelBase + page.level,
                        static_cast<uint32_t>(page.worldX - m_nextSunView.originX[page.level]),
                        static_cast<uint32_t>(page.worldY - m_nextSunView.originY[page.level]),
                        page.fallbackOnly,
                        true);
        }

        const uint32_t drawn = AllocateMissingPages(nextViewLimit);
        const bool complete = drawn < nextViewLimit || drawn == m_pendingMisses.size();
        m_pendingMisses.clear();
        m_queuedMissKeys.clear();
        if (complete)
            AdoptNextSunView();

        return drawn;
    }

    void VirtualShadowMapPass::AdoptNextSunView()
    {
        InvalidateLevels(0u, kVsmClipmapCount);

        for (uint32_t physSlot = 0u; physSlot < kVsmPhysicalPageCount; ++physSlot)
        {
            PhysicalPageSlot &slot = m_physicalSlots[physSlot];
            if (!slot.occupied || !IsNextSunLevel(slot.level))
                continue;

            m_worldKeyToSlot.erase(WorldPageKey{slot.level, slot.worldPageX, slot.worldPageY});
            slot.level = SunClipmap(slot.level);
            m_worldKeyToSlot[WorldPageKey{slot.level, slot.worldPageX, slot.worldPageY}] = physSlot;
        }

        for (uint32_t clipmap = 0u; clipmap < kVsmClipmapCount; ++clipmap)
            m_dirtyPagesByLevel[clipmap].swap(m_dirtyPagesByLevel[kVsmNextSunLevelBase + clipmap]);

        m_sunView = m_nextSunView;
        m_sunDetail = m_nextSunDetail;
        m_drawsNextSunView = false;
        m_lastActiveSlots.clear();
        m_cpuPageTableDirty = true;
        ++m_gridGeneration;
        ++m_pageRemovalVersion;

        // The lighting of this frame already reads the new pages.
        UploadUniforms();
    }

    void VirtualShadowMapPass::ProcessPageRequests(uint32_t frame, bool invalidate)
    {
        m_pendingMisses.clear();
        m_queuedMissKeys.clear();
        for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
        {
            m_dirtyPagesByLevel[level].clear();
            m_dynamicDirtyPagesByLevel[level].clear();
        }

        if (invalidate)
        {
            m_lastReqScanHits = 0u;
            m_lastActiveSlots.clear();
        }

        const uint32_t budget = EffectiveVsmPageBudget(Settings::Get<SceneSettings>());
        const uint32_t pageLimit = std::clamp(budget, 1u, kMaxDirtyPagesPerFrame);
        const uint32_t nextViewPages = m_drawsNextSunView ? DrawNextSunView(frame, pageLimit) : 0u;
        if (!m_drawsNextSunView && m_sunRadiansPerFrame == 0.0f)
            m_sunDetail = 0u;

        const uint32_t pinnedHits = PinCoarseClipmapPages();
        m_stats.cachedHitsLastFrame = pinnedHits + ApplyRecordedRequests(frame, invalidate);
        const uint32_t currentViewPages = AllocateMissingPages(pageLimit - nextViewPages);
        m_waitingPages = static_cast<uint32_t>(
            std::count_if(m_pendingMisses.begin() + currentViewPages,
                          m_pendingMisses.end(),
                          [](const RequestedMiss &miss)
                          { return miss.visible; }));

        m_stats.dirtyPagesLastFrame = nextViewPages + currentViewPages;
        m_stats.totalPageRenders += m_stats.dirtyPagesLastFrame;
        ScheduleDynamicComposites();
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
            DirtyPage page{};
            if (IsNextSunLevel(slot.level) || !LocalPageOf(slot, page))
                continue;

            const uint32_t entry = LevelPageTableOffset(slot.level) +
                                   page.localY * LevelPagesPerAxis(slot.level) +
                                   page.localX;
            m_cpuPageTable[entry] = kVsmPageValidBit | page.physX | (page.physY << 8u);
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

    void VirtualShadowMapPass::UploadBinPages(uint32_t frame, const std::vector<DirtyPage> &pages, uint32_t dirtyPageOffset)
    {
        const size_t pageCount = std::min<size_t>(pages.size(), kVsmMaxDirtyPagesPerLevel);

        BufferRange range{};
        range.data = const_cast<DirtyPage *>(pages.data());
        range.size = pageCount * sizeof(DirtyPage);
        range.offset = static_cast<size_t>(dirtyPageOffset) * sizeof(DirtyPage);
        m_binDirtyPages[frame]->Copy(1, &range, true);
        m_binDirtyPages[frame]->Flush(range.size, range.offset);
    }

    // Sorts one culled list into a bin per page, so each page draws only the casters that touch it.
    bool VirtualShadowMapPass::BinCasterList(CommandBuffer *cmd,
                                             PassInfo &binPass,
                                             uint32_t level,
                                             const std::vector<DirtyPage> &pages,
                                             uint32_t frame,
                                             const CasterList &list,
                                             Buffer *meshConstants,
                                             uint32_t dirtyPageOffset,
                                             bool uploadDirtyPages)
    {
        const uint32_t maxInputDraws = m_scene->GetIndirectCapacity();
        const bool buffersReady = list.indirect && list.counters && list.binIndirect && list.binCounters;
        if (!binPass.pCompShader || maxInputDraws == 0u || !buffersReady)
            return false;

        const auto &sets = binPass.GetDescriptors(frame);
        if (sets.empty() || !sets[0])
            return false;

        EnsureBinBuffers();
        if (frame >= m_binDirtyPages.size() || !m_binDirtyPages[frame])
            return false;

        if (uploadDirtyPages)
            UploadBinPages(frame, pages, dirtyPageOffset);

        cmd->FillBuffer(list.binCounters, 0, kBinCounterBytes, 0);

        const PeBarrierAccess read = PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_STORAGE_READ;
        const PeBarrierAccess readWrite = PE_ACCESS_SHADER_READ | PE_ACCESS_SHADER_WRITE;
        cmd->BufferBarriers({
            WholeBuffer(list.indirect, PE_STAGE_COMPUTE_SHADER, read),
            WholeBuffer(list.counters, PE_STAGE_COMPUTE_SHADER, read),
            WholeBuffer(list.binCounters, PE_STAGE_COMPUTE_SHADER, readWrite),
            WholeBuffer(list.binIndirect, PE_STAGE_COMPUTE_SHADER, readWrite),
        });

        cmd->BindPipeline(binPass, false);

        Descriptor *set = sets[0];
        set->SetBuffer(0, list.indirect);
        set->SetBuffer(1, list.counters);
        set->SetBuffer(2, meshConstants ? meshConstants : m_scene->GetMeshConstants());
        set->SetBuffer(3, m_scene->GetUniforms(frame));
        set->SetBuffer(4, m_binDirtyPages[frame]);
        set->SetBuffer(5, list.binCounters);
        set->SetBuffer(6, list.binIndirect);
        set->Update();
        cmd->BindDescriptors(1, &set);

        constexpr uint32_t kGroupSize = 64u; // VsmBinDrawsCS numthreads
        const uint32_t groupCount = std::clamp((maxInputDraws + kGroupSize - 1u) / kGroupSize, 1u, 512u);

        PushConstants_VsmBinDraws binPc{};
        binPc.levelViewProj = LevelViewProj(level);
        binPc.dirtyPageOffset = dirtyPageOffset;
        binPc.dirtyPageCount = std::min<uint32_t>(static_cast<uint32_t>(pages.size()), kVsmMaxDirtyPagesPerLevel);
        binPc.maxInputDraws = maxInputDraws;
        binPc.maxDrawsPerPage = list.maxDrawsPerPage;
        binPc.dispatchStride = groupCount * kGroupSize;
        binPc.counterIndex = list.counterIndex;

        cmd->SetConstants(binPc);
        cmd->PushConstants();
        cmd->Dispatch(groupCount, 1u, 1u);

        for (Buffer *written : {list.binCounters, list.binIndirect})
        {
            written->GetTrackInfo().stageMask = PE_STAGE_COMPUTE_SHADER;
            written->GetTrackInfo().accessMask = PE_ACCESS_SHADER_STORAGE_WRITE;
        }

        cmd->BufferBarriers({
            WholeBuffer(list.indirect, PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ),
            WholeBuffer(list.binIndirect, PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ),
            WholeBuffer(list.binCounters, PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ),
            WholeBuffer(list.counters, PE_STAGE_DRAW_INDIRECT, PE_ACCESS_INDIRECT_COMMAND_READ),
        });
        return true;
    }

    VirtualShadowMapPass::LevelCasterLists VirtualShadowMapPass::BinLevelCasters(CommandBuffer *cmd,
                                                                                 uint32_t level,
                                                                                 const std::vector<DirtyPage> &pages,
                                                                                 uint32_t frame,
                                                                                 const CasterPipelines &pipelines,
                                                                                 bool binOpaque,
                                                                                 bool binAlphaCut,
                                                                                 Buffer *meshConstants,
                                                                                 uint32_t dirtyPageOffset)
    {
        LevelCasterLists lists{};
        lists.opaque.indirect = m_scene->GetShadowIndirectRegular(frame);
        lists.opaque.counters = m_scene->GetShadowCullCounters(frame);
        lists.opaque.counterIndex = kShadowRegularCounter;
        lists.alphaCut.indirect = m_scene->GetShadowIndirectMask(frame);
        lists.alphaCut.counters = m_scene->GetShadowCullCounters(frame);
        lists.alphaCut.counterIndex = kShadowAlphaCutCounter;

        // A single page already culls to its own frustum. VsmBinDrawsCS projects clipmap pages only.
        if (!IsSunLevel(level) || pages.size() < 2u)
            return lists;

        if (binOpaque && pipelines.binOpaque)
        {
            EnsureBinBuffers();
            lists.opaque.binIndirect = m_binIndirect[frame];
            lists.opaque.binCounters = m_binCounters[frame];
            lists.opaque.maxDrawsPerPage = kVsmMaxDrawsPerPage;
            lists.opaque.binned = BinCasterList(cmd,
                                                *pipelines.binOpaque,
                                                level,
                                                pages,
                                                frame,
                                                lists.opaque,
                                                meshConstants,
                                                dirtyPageOffset,
                                                true);
        }

        if (binAlphaCut && pipelines.binAlphaCut)
        {
            EnsureAlphaCutBinBuffers();
            lists.alphaCut.binIndirect = m_binAlphaCutIndirect[frame];
            lists.alphaCut.binCounters = m_binAlphaCutCounters[frame];
            lists.alphaCut.maxDrawsPerPage = kVsmMaxAlphaCutDrawsPerPage;
            lists.alphaCut.binned = BinCasterList(cmd,
                                                  *pipelines.binAlphaCut,
                                                  level,
                                                  pages,
                                                  frame,
                                                  lists.alphaCut,
                                                  meshConstants,
                                                  dirtyPageOffset,
                                                  !lists.opaque.binned);
        }

        return lists;
    }

    void VirtualShadowMapPass::CullLevelCasters(CommandBuffer *cmd,
                                                uint32_t level,
                                                const std::vector<DirtyPage> &pages,
                                                const CasterPipelines &pipelines,
                                                bool runClusterTraversal,
                                                float texelSizeWorld,
                                                Buffer *meshConstants)
    {
        const std::array<vec4, 6> planes = PageAreaPlanes(level, pages);
        const ClusterCullPipelines clusterPipelines = runClusterTraversal
                                                          ? ClusterCullPipelines{pipelines.traverse, pipelines.emit}
                                                          : ClusterCullPipelines{};
        m_scene->DispatchShadowCull(cmd,
                                    pipelines.cull,
                                    planes.data(),
                                    m_maskEnabled,
                                    texelSizeWorld,
                                    clusterPipelines,
                                    true,
                                    meshConstants);
    }

    void VirtualShadowMapPass::BindCasterGeometry(CommandBuffer *cmd, bool clusterPull) const
    {
        cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
        if (!clusterPull)
            cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());

        m_scene->BindDrawIdBuffer(cmd);
    }

    void VirtualShadowMapPass::PushPageConstants(CommandBuffer *cmd, const mat4 &pageViewProj) const
    {
        PushConstants_Shadows pc{};
        pc.vp = pageViewProj;
        pc.jointsCount = static_cast<uint32_t>(m_scene->GetMaxJointCount());
        cmd->SetConstants(pc);
        cmd->PushConstants();
    }

    void VirtualShadowMapPass::RenderDirtyLevelPages(CommandBuffer *cmd,
                                                     uint32_t level,
                                                     const std::vector<DirtyPage> &dirtyPages,
                                                     const CasterPipelines &pipelines,
                                                     uint32_t frame,
                                                     uint32_t regularCount,
                                                     uint32_t voxelCount,
                                                     Buffer *staticMc)
    {
        const bool anyAlphaCut = m_scene->MayHaveAlphaCutCasters() && m_scene->GetShadowIndirectMask(frame);
        const float texelSizeWorld = LevelTexelSizeWorld(level);
        const ClusterPullDecision cluster = EvaluateClusterPull(texelSizeWorld, pipelines, anyAlphaCut);
        CullLevelCasters(cmd, level, dirtyPages, pipelines, cluster.runClusterTraversal, texelSizeWorld, staticMc);

        PassInfo *opaque = cluster.useClusterPull ? pipelines.opaquePull : pipelines.opaque;
        PassInfo *alphaCut = cluster.useClusterPull ? pipelines.alphaCutPull : pipelines.alphaCut;
        const bool drawOpaque = HasVertexShader(opaque);
        const bool drawAlphaCut = anyAlphaCut && HasRasterShaders(alphaCut);

        const bool canBin = RHII.GetCaps().indirectCount && regularCount > 0u;
        const LevelCasterLists lists = BinLevelCasters(cmd,
                                                       level,
                                                       dirtyPages,
                                                       frame,
                                                       pipelines,
                                                       canBin,
                                                       canBin && drawAlphaCut,
                                                       staticMc,
                                                       BinPageOffset(level, false));

        Attachment atlas = LoadedDepth(m_staticPhysicalAtlas);
        cmd->BeginPass(1, &atlas, "VSM_Static_Level_" + std::to_string(level));

        for (uint32_t p = 0u; p < dirtyPages.size(); ++p)
        {
            const DirtyPage &page = dirtyPages[p];
            const mat4 pageViewProj = PageViewProj(level, page);

            SetTileRect(cmd, page.physX, page.physY);
            cmd->BindPipeline(*m_clearTilePassInfo);
            cmd->Draw(3, 1, 0, 0);

            if (drawOpaque)
            {
                cmd->BindPipeline(*opaque);
                SetShadowDepthBias(cmd);
                PushPageConstants(cmd, pageViewProj);
                BindCasterGeometry(cmd, cluster.useClusterPull);
                if (regularCount > 0u)
                    DrawCasterList(cmd, lists.opaque, p);
            }

            if (drawAlphaCut)
            {
                cmd->BindPipeline(*alphaCut);
                SetShadowDepthBias(cmd);
                if (!drawOpaque)
                    BindCasterGeometry(cmd, cluster.useClusterPull);

                PushPageConstants(cmd, pageViewProj);
                DrawCasterList(cmd, lists.alphaCut, p);
                DrawMaskCasters(cmd, m_masks, pageViewProj, lists.alphaCut, p);
            }

            if (voxelCount > 0u)
            {
                cmd->BindPipeline(*m_voxelPassInfo);
                SetShadowDepthBias(cmd);
                PushPageConstants(cmd, pageViewProj);
                cmd->BindIndexBuffer(m_scene->GetVoxelIndexBuffer(), 0, PE_INDEX_TYPE_UINT16);
                cmd->BindVertexBuffer(m_scene->GetVoxelVertexBuffer(), 0);
                cmd->DrawIndexedIndirectCount(m_scene->GetShadowIndirectVoxels(frame),
                                              0,
                                              m_scene->GetShadowCullCounters(frame),
                                              kShadowVoxelCounter * sizeof(uint32_t),
                                              voxelCount);
            }

            m_physicalSlots[PhysicalSlot(page)].staticValid = true;
        }

        cmd->EndPass();
    }

    void VirtualShadowMapPass::RenderStaticPages(CommandBuffer *cmd, uint32_t frame)
    {
        const bool anyDirty = std::any_of(m_dirtyPagesByLevel.begin(),
                                          m_dirtyPagesByLevel.end(),
                                          [](const std::vector<DirtyPage> &pages)
                                          { return !pages.empty(); });
        if (!anyDirty)
            return;

        // Without moving casters the scene's own constants already describe the static pages.
        Buffer *staticMc = SyncMaskedMeshConstants(cmd, m_staticMeshConstants, frame, true);
        if (!staticMc)
            staticMc = m_scene->GetMeshConstants();

        m_masks.Update(*m_scene, staticMc);

        const CasterPipelines pipelines = StaticPipelines();
        const bool hasAlphaCut = m_scene->MayHaveAlphaCutCasters();
        const bool drawsAlphaCut = hasAlphaCut && m_scene->GetShadowIndirectMask(frame);
        CasterPipelineUse use{};
        for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
        {
            if (m_dirtyPagesByLevel[level].empty())
                continue;

            const ClusterPullDecision cluster =
                EvaluateClusterPull(LevelTexelSizeWorld(level), pipelines, drawsAlphaCut);
            use.Add(cluster.useClusterPull, true, hasAlphaCut);
        }
        BindUsedPipelines(pipelines, use, frame, staticMc);

        const bool voxelBuffersReady = m_scene->HasArenaVoxels() &&
                                       m_scene->GetVoxelVertexBuffer() &&
                                       m_scene->GetVoxelIndexBuffer();
        const bool drawVoxels = voxelBuffersReady && HasVertexShader(m_voxelPassInfo.get());
        const uint32_t meshCount = m_scene->GetMeshCount();
        const uint32_t regularCount = drawVoxels ? m_scene->GetArenaSlotBase() : meshCount;

        for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
        {
            if (m_dirtyPagesByLevel[level].empty())
                continue;

            RenderDirtyLevelPages(cmd,
                                  level,
                                  m_dirtyPagesByLevel[level],
                                  pipelines,
                                  frame,
                                  regularCount,
                                  meshCount - regularCount,
                                  staticMc);
        }
    }

    // Makes this frame's copy large enough. A new buffer starts out of date.
    bool VirtualShadowMapPass::EnsureMeshConstantsCopy(MaskedMeshConstants &copies, uint32_t frame, size_t bytes)
    {
        const uint32_t frameCount = RHII.GetFrameSlotCount();
        if (copies.buffers.size() != frameCount)
        {
            DestroyMeshConstants(copies);
            copies.buffers.assign(frameCount, nullptr);
            copies.synced.assign(frameCount, {});
        }

        Buffer *&buffer = copies.buffers[frame];
        if (buffer && buffer->Size() >= bytes)
            return true;

        if (buffer)
        {
            RHII.AddToDeletionQueue([old = buffer]()
                                    {
                                        Buffer *retired = old;
                                        Buffer::Destroy(retired); });
        }

        buffer = Buffer::Create({
            .size = bytes,
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
            .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
            .name = copies.name + std::to_string(frame),
        });
        copies.synced[frame] = {};
        return buffer != nullptr;
    }

    // Copies the scene's mesh constants and hides one side, so static pages never bake a moving caster and dynamic
    // draws never repeat a static one. Returns null when there is no moving caster to separate.
    Buffer *VirtualShadowMapPass::SyncMaskedMeshConstants(CommandBuffer *cmd,
                                                          MaskedMeshConstants &copies,
                                                          uint32_t frame,
                                                          bool hideDynamicCasters)
    {
        Buffer *source = m_scene->GetMeshConstants();
        if (!source || source->Size() == 0u || m_dynamicSlotList.empty())
            return nullptr;

        if (!EnsureMeshConstantsCopy(copies, frame, source->Size()))
            return nullptr;

        Buffer *copy = copies.buffers[frame];
        const uint32_t meshCount = m_scene->GetMeshCount();
        const MeshConstantsVersion version{
            .staticMaskVersion = m_staticMaskVersion,
            .meshConstantsVersion = m_scene->GetMeshConstantsVersion(),
            .sourceBufferId = source->GetUniqueId(),
            .meshCount = meshCount,
            .valid = true,
        };
        if (copies.synced[frame] == version)
            return copy;

        std::vector<BufferBarrierInfo> copyBarriers{WholeBuffer(source, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_READ)};
        if (copy->GetTrackInfo().stageMask != PE_STAGE_NONE)
            copyBarriers.push_back(WholeBuffer(copy, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_WRITE));

        cmd->BufferBarriers(copyBarriers);
        cmd->CopyBuffer(source, copy, source->Size(), 0, 0);
        cmd->BufferBarrier(WholeBuffer(copy, PE_STAGE_TRANSFER, PE_ACCESS_TRANSFER_WRITE));

        std::vector<uint8_t> isDynamic(meshCount, 0u);
        for (uint32_t slot : m_dynamicSlotList)
        {
            if (slot < meshCount)
                isDynamic[slot] = 1u;
        }

        uint32_t noShadow = kNoShadowEditorFlag;
        for (uint32_t slot = 0u; slot < meshCount; ++slot)
        {
            if ((isDynamic[slot] != 0u) != hideDynamicCasters)
                continue;

            const size_t offset = static_cast<size_t>(slot) * sizeof(Mesh_Constants) + offsetof(Mesh_Constants, editorFlags);
            if (offset + sizeof(noShadow) <= copy->Size())
                cmd->CopyBufferStaged(copy, &noShadow, sizeof(noShadow), offset);
        }

        const PeBarrierSync shaderStages = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER | PE_STAGE_FRAGMENT_SHADER;
        cmd->BufferBarriers({
            WholeBuffer(copy, shaderStages, PE_ACCESS_SHADER_STORAGE_READ),
            WholeBuffer(source, shaderStages, PE_ACCESS_SHADER_STORAGE_READ),
        });

        copies.synced[frame] = version;
        return copy;
    }

    void VirtualShadowMapPass::GatherDynamicDrawItems()
    {
        m_dynamicDrawItems.clear();
        if (!m_scene || m_dynamicNodeIndices.empty())
            return;

        const uint32_t meshCount = m_scene->GetMeshCount();
        for (uint32_t nodeIndex : m_dynamicNodeIndices)
        {
            const NodeId *node = m_scene->GetNodeId(nodeIndex);
            if (!node || !m_scene->IsNodeHierarchyEnabled(node))
                continue;

            const NodeRuntime &rt = m_scene->GetNodeRuntime(node);
            if (rt.gpuPending || rt.gpuData.renderVisible == 0u)
                continue;

            const auto &refs = m_scene->GetMeshRefs(node);
            for (uint32_t refSlot = 0u; refSlot < static_cast<uint32_t>(refs.size()); ++refSlot)
            {
                const int meshIndex = refs[refSlot];
                if (!m_scene->IsValidMeshIndex(meshIndex))
                    continue;

                const Mesh &mesh = m_scene->GetMesh(meshIndex);
                if (!CastsVsmShadow(mesh))
                    continue;

                const uint32_t slot = m_scene->GetMeshRefIndirectSlot(node, refSlot);
                if (slot == UINT32_MAX || slot >= meshCount)
                    continue;

                AABB bounds{};
                if (MeshWorldBounds(mesh, rt, bounds))
                    m_dynamicDrawItems.push_back(MakeDynamicDrawItem(mesh, slot, bounds));
            }
        }
    }

    VirtualShadowMapPass::DynamicDrawItem VirtualShadowMapPass::MakeDynamicDrawItem(const Mesh &mesh,
                                                                                    uint32_t slot,
                                                                                    const AABB &bounds)
    {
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
        for (uint32_t lod = 0u; lod < Mesh::kMaxLods; ++lod)
        {
            item.lodIndexOffset[lod] = mesh.lodIndexOffset[lod];
            item.lodIndexCount[lod] = mesh.lodIndexCount[lod];
        }
        item.worldAABB = bounds;
        return item;
    }

    // Every page that needs a fresh composite: the ones just redrawn, then cached ones whose moving casters changed.
    bool VirtualShadowMapPass::GatherCompositePages()
    {
        bool any = false;
        for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
        {
            const std::vector<DirtyPage> &dynamicPages = m_dynamicDirtyPagesByLevel[level];
            std::vector<DirtyPage> &pages = m_compositePagesByLevel[level];
            pages = m_dirtyPagesByLevel[level];
            pages.insert(pages.end(), dynamicPages.begin(), dynamicPages.end());
            any |= !pages.empty();
        }

        return any;
    }

    // Which moving casters touch each composited level, and where.
    bool VirtualShadowMapPass::GatherLevelCasters()
    {
        bool any = false;
        for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
        {
            std::vector<LevelCaster> &casters = m_levelCasters[level];
            casters.clear();
            if (m_compositePagesByLevel[level].empty())
                continue;

            for (uint32_t i = 0u; i < static_cast<uint32_t>(m_dynamicDrawItems.size()); ++i)
            {
                LevelCaster caster{.item = i};
                if (ComputeCasterLevelPageRange(m_dynamicDrawItems[i].worldAABB,
                                                LevelViewProj(level),
                                                LevelPagesPerAxis(level),
                                                LevelVirtualSize(level),
                                                !IsSunLevel(level),
                                                caster.pages))
                {
                    casters.push_back(caster);
                }
            }

            any |= !casters.empty();
        }

        return any;
    }

    void VirtualShadowMapPass::CopyStaticTiles(CommandBuffer *cmd)
    {
        cmd->BindPipeline(*m_copyTilePassInfo);
        for (const std::vector<DirtyPage> &pages : m_compositePagesByLevel)
        {
            for (const DirtyPage &page : pages)
            {
                SetTileRect(cmd, page.physX, page.physY);
                cmd->Draw(3, 1, 0, 0);
                m_physicalSlots[PhysicalSlot(page)].dynamicDirty = false;
            }
        }
    }

    void VirtualShadowMapPass::CompositeAndDrawDynamicPages(CommandBuffer *cmd, uint32_t frame)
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
        const bool drawCasters = GatherLevelCasters() && HasVertexShader(m_dynamicPassInfo.get());
        const bool drawIndirect = RHII.GetCaps().indirectCount &&
                                  m_dynamicCullPassInfo &&
                                  m_dynamicCullPassInfo->pCompShader;

        Attachment atlas = LoadedDepth(m_physicalAtlas);
        cmd->BeginPass(1, &atlas, "VSM_Composite");
        CopyStaticTiles(cmd);
        if (drawCasters && !drawIndirect)
            DrawDynamicCastersDirect(cmd, frame);
        cmd->EndPass();

        if (drawCasters && drawIndirect)
            DrawDynamicCastersIndirect(cmd, frame);
    }

    // Drops composited pages no moving caster touches and notes which caster kinds the others need.
    bool VirtualShadowMapPass::BatchDynamicPages(bool drawAlphaCut)
    {
        bool any = false;
        for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
        {
            DynamicPageBatch &batch = m_dynamicBatches[level];
            batch.pages.clear();
            batch.hasOpaque.clear();
            batch.hasAlphaCut.clear();
            batch.anyOpaque = false;
            batch.anyAlphaCut = false;

            for (const DirtyPage &page : m_compositePagesByLevel[level])
            {
                bool hasOpaque = false;
                bool hasAlphaCut = false;
                for (const LevelCaster &caster : m_levelCasters[level])
                {
                    if (!caster.pages.Contains(page.localX, page.localY))
                        continue;

                    const bool isAlphaCut = m_dynamicDrawItems[caster.item].isAlphaCut;
                    hasOpaque |= !isAlphaCut;
                    hasAlphaCut |= isAlphaCut && drawAlphaCut;
                    if (hasOpaque && (hasAlphaCut || !drawAlphaCut))
                        break;
                }

                if (!hasOpaque && !hasAlphaCut)
                    continue;

                batch.pages.push_back(page);
                batch.hasOpaque.push_back(hasOpaque ? 1u : 0u);
                batch.hasAlphaCut.push_back(hasAlphaCut ? 1u : 0u);
                batch.anyOpaque |= hasOpaque;
                batch.anyAlphaCut |= hasAlphaCut;
                any = true;
            }
        }

        return any;
    }

    // Moving casters are redrawn while they move, so their clusters may be twice as coarse as a cached page's.
    static constexpr float kDynamicTexelScale = 2.0f;

    void VirtualShadowMapPass::DrawDynamicCastersIndirect(CommandBuffer *cmd, uint32_t frame)
    {
        const CasterPipelines pipelines = DynamicPipelines();
        const bool alphaCutReady = m_scene->GetShadowIndirectMask(frame) &&
                                   (HasRasterShaders(pipelines.alphaCut) || HasRasterShaders(pipelines.alphaCutPull));
        if (!BatchDynamicPages(alphaCutReady))
            return;

        Buffer *dynamicMc = SyncMaskedMeshConstants(cmd, m_dynamicMeshConstants, frame, false);
        if (!dynamicMc)
            return;

        m_dynamicMasks.Update(*m_scene, dynamicMc);

        // Descriptor sets are written once for the whole frame, before the first draw that uses them.
        CasterPipelineUse use{};
        for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
        {
            DynamicPageBatch &batch = m_dynamicBatches[level];
            if (batch.pages.empty())
                continue;

            batch.cluster = EvaluateClusterPull(LevelTexelSizeWorld(level) * kDynamicTexelScale,
                                                pipelines,
                                                batch.anyAlphaCut);
            use.Add(batch.cluster.useClusterPull, batch.anyOpaque, batch.anyAlphaCut);
        }
        BindUsedPipelines(pipelines, use, frame, dynamicMc);

        for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
        {
            if (!m_dynamicBatches[level].pages.empty())
                RenderDynamicLevel(cmd, level, pipelines, frame, dynamicMc);
        }
    }

    void VirtualShadowMapPass::RenderDynamicLevel(CommandBuffer *cmd,
                                                  uint32_t level,
                                                  const CasterPipelines &pipelines,
                                                  uint32_t frame,
                                                  Buffer *dynamicMc)
    {
        const DynamicPageBatch &batch = m_dynamicBatches[level];
        const bool clusterPull = batch.cluster.useClusterPull;
        PassInfo *opaque = clusterPull ? pipelines.opaquePull : pipelines.opaque;
        PassInfo *alphaCut = clusterPull ? pipelines.alphaCutPull : pipelines.alphaCut;
        const bool drawAlphaCut = batch.anyAlphaCut && HasRasterShaders(alphaCut);

        CullLevelCasters(cmd,
                         level,
                         batch.pages,
                         pipelines,
                         batch.cluster.runClusterTraversal,
                         LevelTexelSizeWorld(level) * kDynamicTexelScale,
                         dynamicMc);

        const LevelCasterLists lists = BinLevelCasters(cmd,
                                                       level,
                                                       batch.pages,
                                                       frame,
                                                       pipelines,
                                                       batch.anyOpaque,
                                                       drawAlphaCut,
                                                       dynamicMc,
                                                       BinPageOffset(level, true));

        const auto drawPages = [&](PassInfo &pipeline, const std::vector<uint8_t> &hasCasters, const CasterList &list)
        {
            cmd->BindPipeline(pipeline);
            SetShadowDepthBias(cmd);
            BindCasterGeometry(cmd, clusterPull);

            for (uint32_t p = 0u; p < batch.pages.size(); ++p)
            {
                if (hasCasters[p] == 0u)
                    continue;

                SetTileRect(cmd, batch.pages[p].physX, batch.pages[p].physY);
                PushPageConstants(cmd, PageViewProj(level, batch.pages[p]));
                DrawCasterList(cmd, list, p);
            }
        };

        Attachment atlas = LoadedDepth(m_physicalAtlas);
        cmd->BeginPass(1, &atlas, "VSM_Dynamic_Level_" + std::to_string(level));

        if (batch.anyOpaque)
            drawPages(*opaque, batch.hasOpaque, lists.opaque);

        if (drawAlphaCut)
        {
            drawPages(*alphaCut, batch.hasAlphaCut, lists.alphaCut);

            for (uint32_t p = 0u; p < batch.pages.size() && m_dynamicMasks.GetModuleCount() > 0u; ++p)
            {
                if (batch.hasAlphaCut[p] == 0u)
                    continue;

                SetTileRect(cmd, batch.pages[p].physX, batch.pages[p].physY);
                DrawMaskCasters(cmd, m_dynamicMasks, PageViewProj(level, batch.pages[p]), lists.alphaCut, p);
            }
        }

        cmd->EndPass();
    }

    // The level's LOD for every caster on it, matching ShadowCullCS.
    void VirtualShadowMapPass::SelectDirectLods(uint32_t level)
    {
        constexpr float kReferenceScale = 8192.0f * 0.45f;
        const auto &gs = Settings::Get<SceneSettings>();
        const float lodTexelSize = LevelTexelSizeWorld(level) * gs.shadow_lod_bias;

        for (LevelCaster &caster : m_levelCasters[level])
        {
            const DynamicDrawItem &item = m_dynamicDrawItems[caster.item];
            caster.firstIndex = item.firstIndex;
            caster.indexCount = item.indexCount;
            if (!gs.lod_enabled || !item.lodEnabled || item.lodCount <= 1u || gs.shadow_lod_bias <= 0.0f)
                continue;

            const float distance = std::max(lodTexelSize, 0.0f) * kReferenceScale * gs.lod_bias * item.lodBias;
            uint32_t lod = 0u;
            for (uint32_t i = 0u; i < static_cast<uint32_t>(gs.lod_distances.size()); ++i)
            {
                if (distance > gs.lod_distances[i])
                    lod = i + 1u;
            }

            lod = std::min(lod + item.lodShift, item.lodCount - 1u);
            caster.firstIndex = item.lodIndexOffset[lod];
            caster.indexCount = item.lodIndexCount[lod];
        }
    }

    // Moving casters without indirect-count draws or without a cull pipeline, inside the composite render pass.
    // ponytail: this path draws no MaterialX generated-mask casters: the alpha-cut pipelines leave their eligible
    // triangles to m_dynamicMasks, which replays indirect lists only. Ceiling: moving mask casters cast no VSM shadow
    // here. Upgrade: per-item m_dynamicMasks draws (a direct DrawIndexed entry on OpenPBRMask) for items with
    // PeUsesGeneratedMask.
    void VirtualShadowMapPass::DrawDynamicCastersDirect(CommandBuffer *cmd, uint32_t frame)
    {
        PassInfo *opaque = m_dynamicPassInfo.get();
        PassInfo *alphaCut = HasRasterShaders(m_dynamicAlphaCutPassInfo.get()) ? m_dynamicAlphaCutPassInfo.get() : nullptr;
        Buffer *meshConstants = m_scene->GetMeshConstants();
        BindScene(*opaque, *m_scene, frame, meshConstants);
        if (alphaCut)
            BindAlphaCutScene(*alphaCut, *m_scene, frame, meshConstants);

        PassInfo *bound = nullptr;
        const auto drawPage = [&](PassInfo *pipeline, uint32_t level, const DirtyPage &page)
        {
            bool pageReady = false;
            for (const LevelCaster &caster : m_levelCasters[level])
            {
                const DynamicDrawItem &item = m_dynamicDrawItems[caster.item];
                PassInfo *itemPipeline = item.isAlphaCut && alphaCut ? alphaCut : opaque;
                if (itemPipeline != pipeline || !caster.pages.Contains(page.localX, page.localY))
                    continue;

                if (bound != pipeline)
                {
                    cmd->BindPipeline(*pipeline);
                    SetShadowDepthBias(cmd);
                    if (!bound)
                        BindCasterGeometry(cmd, false);

                    bound = pipeline;
                }

                if (!pageReady)
                {
                    SetTileRect(cmd, page.physX, page.physY);
                    PushPageConstants(cmd, PageViewProj(level, page));
                    pageReady = true;
                }

                cmd->DrawIndexed(caster.indexCount, 1u, caster.firstIndex, item.vertexOffset, item.slot);
            }
        };

        for (uint32_t level = 0u; level < kVsmTotalLevels; ++level)
        {
            SelectDirectLods(level);
            for (const DirtyPage &page : m_compositePagesByLevel[level])
            {
                drawPage(opaque, level, page);
                if (alphaCut)
                    drawPage(alphaCut, level, page);
            }
        }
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

        m_recordedRequests[frame] = {true, CurrentRequestState(), m_sunView};
    }

    // Redraws what changed since the last frame while the rest of the cache stays valid.
    void VirtualShadowMapPass::InvalidateChangedPages(uint64_t transformVersion, bool sunGridChanged)
    {
        if (sunGridChanged)
        {
            InvalidateLevels(0u, kVsmClipmapCount);
            InvalidateLevels(kVsmNextSunLevelBase, kVsmClipmapCount);
            m_lastShadowDistance = m_pendingShadowDistance;
        }

        for (uint32_t s = 0u; s < kVsmMaxSpotLights; ++s)
        {
            if (m_pendingSpotInvalidate[s])
                InvalidateLevels(kVsmSpotLevelBase + s, 1u);
        }

        for (uint32_t p = 0u; p < kVsmMaxPointLights; ++p)
        {
            if (m_pendingPointInvalidate[p])
                InvalidateLevels(kVsmPointLevelBase + p * kVsmPointFacesPerLight, kVsmPointFacesPerLight);
        }

        if (transformVersion != m_lastTransformVersion)
        {
            ProcessTransformUpdates();
            m_lastTransformVersion = transformVersion;
        }

        InvalidateWpoDynamicPages();
    }

    // Returns whether the whole cache was dropped.
    bool VirtualShadowMapPass::ApplyPendingInvalidation()
    {
        // Mask modules build asynchronously (SceneRendererCore::SyncModulePipelines): static pages cached before a
        // module arrived lack its casters.
        const bool maskModulesChanged = m_masks.GetModuleCount() != m_maskModuleCount;
        m_maskModuleCount = m_masks.GetModuleCount();

        const uint64_t fullInvVersion = m_scene->GetShadowFullInvalidationVersion();
        const uint64_t transformVersion = m_scene->GetTransformVersion();
        const bool fullInvalidate = m_pendingFullInvalidate ||
                                    m_pendingSceneInvalidated ||
                                    maskModulesChanged ||
                                    !m_cacheInitialized ||
                                    fullInvVersion != m_lastFullInvalidationVersion;
        if (m_pendingGridChanged)
            ++m_gridGeneration;

        if (fullInvalidate)
        {
            (void)m_scene->ConsumeDirtyShadowBounds();
            InvalidateCache(fullInvVersion, transformVersion);
            RebuildDynamicNodeTracking();
        }
        else
        {
            InvalidateChangedPages(transformVersion, m_pendingGridChanged);
        }

        m_pendingGridChanged = false;
        m_pendingFullInvalidate = false;
        m_pendingSceneInvalidated = false;
        m_pendingSpotInvalidate.fill(false);
        m_pendingPointInvalidate.fill(false);
        return fullInvalidate;
    }

    void VirtualShadowMapPass::ClearAtlasesIfNeeded(CommandBuffer *cmd)
    {
        if (!m_atlasNeedsFullClear)
            return;

        cmd->ClearDepthStencils({m_physicalAtlas, m_staticPhysicalAtlas});
        m_atlasNeedsFullClear = false;
    }

    void VirtualShadowMapPass::ClearEmptyScene(CommandBuffer *cmd, uint32_t frame)
    {
        std::fill(m_cpuPageTable.begin(), m_cpuPageTable.end(), 0u);
        m_cpuPageTableDirty = true;
        m_lastReqScanHits = 0u;
        m_recordedRequests[frame].valid = false;

        m_stats.allocatedPages = 0u;
        m_stats.dirtyPagesLastFrame = 0u;
        m_stats.cachedHitsLastFrame = 0u;
        m_stats.staticPagesCached = 0u;
        m_stats.dynamicPagesComposited = 0u;

        UploadPageTableIfDirty(cmd);
        ClearAtlasesIfNeeded(cmd);
    }

    void VirtualShadowMapPass::PublishCounters()
    {
        PE_PROFILE_COUNTER("VSM/PagesAllocated", m_stats.allocatedPages);
        PE_PROFILE_COUNTER("VSM/PagesPhysical", m_stats.physicalPages);
        PE_PROFILE_COUNTER("VSM/PagesDirty", m_stats.dirtyPagesLastFrame);
        PE_PROFILE_COUNTER("VSM/PagesCachedHits", m_stats.cachedHitsLastFrame);
        PE_PROFILE_COUNTER("VSM/StaticPagesCached", m_stats.staticPagesCached);
        PE_PROFILE_COUNTER("VSM/DynamicPagesComposited", m_stats.dynamicPagesComposited);
        PE_PROFILE_COUNTER("VSM/PageRendersTotal", m_stats.totalPageRenders);
        PE_PROFILE_COUNTER("VSM/Invalidations", m_stats.invalidations);
    }

    void VirtualShadowMapPass::ExecutePass(CommandBuffer *cmd)
    {
        PE_ERROR_IF(m_scene == nullptr, "Scene was not set");

        if (!HasLiveResources())
        {
            m_scene = nullptr;
            return;
        }

        // After a frame without this pass the readbacks describe an old camera.
        const uint64_t rhiFrame = RHII.GetFrameCounter();
        if (m_lastExecuteFrameCounter != ~0ull && rhiFrame != m_lastExecuteFrameCounter + 1u)
        {
            for (RecordedRequests &requests : m_recordedRequests)
                requests.valid = false;

            ++m_gridGeneration;
        }
        m_lastExecuteFrameCounter = rhiFrame;

        ++m_frameCounter;
        m_stats.enabled = true;

        const uint32_t frame = RHII.GetFrameIndex();
        const bool cacheDropped = ApplyPendingInvalidation();

        cmd->BeginDebugRegion("VirtualShadowMapPass");

        if (m_scene->GetMeshCount() == 0u)
        {
            ClearEmptyScene(cmd, frame);
        }
        else
        {
            m_masks.Prepare(cmd, *m_scene);
            ProcessPageRequests(frame, cacheDropped);

            const bool tableChanged = m_cpuPageTableDirty || !m_pageTableUploadedOnce;
            if (m_cpuPageTableDirty)
            {
                RebuildCpuPageTable();
                m_cpuPageTableDirty = false;
            }

            if (tableChanged)
                UploadPageTableIfDirty(cmd);

            ClearAtlasesIfNeeded(cmd);
            RenderStaticPages(cmd, frame);
            if (GatherCompositePages())
                CompositeAndDrawDynamicPages(cmd, frame);

            m_stats.staticPagesCached = static_cast<uint32_t>(
                std::count_if(m_physicalSlots.begin(),
                              m_physicalSlots.end(),
                              [](const PhysicalPageSlot &slot)
                              { return slot.occupied && slot.staticValid; }));

            RecordPageMarking(cmd, frame);
            PublishCounters();
        }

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

        for (std::shared_ptr<PassInfo> *info : OwnedPassInfos())
            RetirePassInfo(*info);

        m_masks.Clear();
        m_dynamicMasks.Clear();
        ResetCacheState();
        m_depthStencil = nullptr;
        m_scene = nullptr;
    }

    void VirtualShadowMapPass::ResetCacheState()
    {
        m_physicalSlots.fill({});
        m_worldKeyToSlot.clear();
        m_cpuPageTable.assign(kVsmTotalPageTableEntries, 0u);
        m_prevUploadedPageTable.clear();
        m_pendingMisses.clear();
        m_queuedMissKeys.clear();
        m_lastActiveSlots.clear();
        m_lastReqScanHits = 0u;
        m_dirtyPagesByLevel = {};
        m_dynamicDirtyPagesByLevel = {};
        m_dynamicScanCursor.fill(0u);
        m_drawsNextSunView = false;
        m_nextSunViewPlanned = false;
        m_sunRadiansPerFrame = 0.0f;
        m_sunDetail = 0u;
        m_waitingPages = 0u;

        m_nodeIsDynamic.clear();
        m_nodePrevVisible.clear();
        m_nodeLastAabb.clear();
        m_dynamicNodeIndices.clear();
        m_dynamicSlotList.clear();
        m_dynamicDrawItems.clear();
        m_compositePagesByLevel = {};
        m_levelCasters = {};
        m_dynamicBatches = {};

        m_spotCache = {};
        m_pendingSpotInvalidate.fill(false);
        m_pointCache = {};
        m_pendingPointInvalidate.fill(false);

        m_frameCounter = 0u;
        m_lastExecuteFrameCounter = ~0ull;
        m_gridGeneration = 0u;
        m_pageRemovalVersion = 1ull;
        m_staticMaskVersion = 1ull;
        m_lastFullInvalidationVersion = ~0ull;
        m_lastTransformVersion = ~0ull;
        m_maskModuleCount = 0;
        m_cachedRasterSettings = {};
        m_pendingRasterSettings = {};

        m_cacheInitialized = false;
        m_pendingFullInvalidate = false;
        m_pendingSceneInvalidated = false;
        m_pendingGridChanged = false;
        m_atlasNeedsFullClear = true;
        m_pageTableUploadedOnce = false;
        m_cpuPageTableDirty = true;
        m_stats = {};
    }
} // namespace pe
