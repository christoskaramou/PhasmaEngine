#include "DepthPass.h"
#include "API/Command.h"
#include "Camera/Camera.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Scene/Scene.h"
#include "Scene/ModelAsset.h"
#include "Scene/SceneAccess.h"
#include "Render/SceneRendererHost.h"
#include "Render/SceneRenderTargets.h"

namespace pe
{
    namespace
    {
        Cutaway s_cutaway;

        // Clip the centerline and its taper together, never project a hidden end to pixel (0, 0).
        bool ClipCutawayToNearPlane(const Camera &camera, Cutaway &cut)
        {
            const float nearPlane = camera.GetNearPlane();
            const vec3 forward = camera.GetFront();
            float za = dot(cut.a - camera.GetPosition(), forward);
            float zb = dot(cut.b - camera.GetPosition(), forward);
            if (std::max(za, zb) <= nearPlane)
                return false;

            if (zb < nearPlane)
            {
                std::swap(za, zb);
                std::swap(cut.a, cut.b);
                std::swap(cut.radiusA, cut.radiusB);
            }

            if (za < nearPlane)
            {
                const float t = (nearPlane - za) / (zb - za);
                cut.a += (cut.b - cut.a) * t;
                cut.radiusA += (cut.radiusB - cut.radiusA) * t;
            }

            return true;
        }

        // One end of the capsule: its pixel, the depth a little in front of it and its radius in pixels.
        vec4 ProjectCutawayEnd(const Camera &camera, const vec3 &point, float radius, float width, float height)
        {
            const mat4 viewProjection = camera.GetViewProjection();
            const vec4 clip = viewProjection * vec4(point, 1.0f);
            if (clip.w <= 0.0f)
                return vec4(0.0f, 0.0f, 0.0f, -1.0f);

            // ponytail: the front is a fixed 0.15 units toward the camera, so a mesh level with the capsule stays
            // whole; make it a Cutaway field when a caller needs another margin.
            const vec3 toCamera = camera.IsOrthographic() ? -camera.GetFront() : normalize(camera.GetPosition() - point);
            const vec4 front = viewProjection * vec4(point + toCamera * 0.15f, 1.0f);
            const vec4 side = viewProjection * vec4(point + camera.GetRight() * radius, 1.0f);
            const vec2 size(width, height);
            const vec2 pixel = (vec2(clip) / clip.w * 0.5f + 0.5f) * size;
            const vec2 sidePixel = (vec2(side) / side.w * 0.5f + 0.5f) * size;
            // Infinite reverse-Z: nothing can occlude a front at or before the near plane.
            const float depth = !camera.IsOrthographic() && front.w <= front.z ? 1.0f : front.z / front.w;
            return vec4(pixel, depth, length(sidePixel - pixel));
        }
    } // namespace

    void SetCutaway(const Cutaway &cutaway)
    {
        s_cutaway = cutaway;
    }

    CutawayConstants GetCutawayConstants(float width, float height)
    {
        CutawayConstants constants;
        Scene *scene = GetActiveScene();
        const bool on = s_cutaway.radiusA > 0.0f || s_cutaway.radiusB > 0.0f;
        if (!on || !scene || scene->GetCameras().empty())
            return constants;

        const Camera &camera = *scene->GetActiveCamera();
        Cutaway cut = s_cutaway;
        if (!camera.IsOrthographic() && !ClipCutawayToNearPlane(camera, cut))
            return constants;

        vec4 a = ProjectCutawayEnd(camera, cut.a, cut.radiusA, width, height);
        vec4 b = ProjectCutawayEnd(camera, cut.b, cut.radiusB, width, height);
        if (a.w < 0.0f || b.w < 0.0f)
            return constants;

        // Coverage uses A as the enabled flag and samples A for a collapsed axis.
        const vec2 axis = vec2(b) - vec2(a);
        if (dot(axis, axis) < 1e-6f)
        {
            if (!camera.IsOrthographic() && (a.z >= 1.0f || b.z >= 1.0f))
                a = a.z < b.z ? a : b;
            else if (b.w > a.w || (b.w == a.w && b.z < a.z))
                a = b;

            b = a;
        }
        else if (a.w == 0.0f)
            std::swap(a, b);

        if (a.w <= 0.0f)
            return constants;

        // The feather keeps its world width at the capsule's depth; the dither cell grows with the target so the
        // pattern reads the same at 1080p and 4K.
        const float pixelsPerUnit = std::max(a.w, b.w) / std::max(cut.radiusA, cut.radiusB);
        const float cell = std::max(1.0f, std::round(height / 1080.0f));
        constants.a = a;
        constants.b = b;
        constants.params = vec4(s_cutaway.feather * pixelsPerUnit,
                                1.0f / cell,
                                Settings::Get<SceneSettings>().reverse_depth ? 1.0f : -1.0f,
                                0.0f);
        return constants;
    }

    PushConstants_DepthPass MakeDepthPassConstants(const Scene &scene, const Image &depth)
    {
        PushConstants_DepthPass constants;
        constants.jointsCount = static_cast<uint32_t>(scene.GetMaxJointCount());
        constants.cutaway = GetCutawayConstants(depth.GetWidth_f(), depth.GetHeight_f());
        if (GetGlobalComponent<DepthPass>()->GetSubjectDepth())
            constants.cutaway.params.z = Settings::Get<SceneSettings>().reverse_depth ? 2.0f : -2.0f;

        const uint32_t verticesOffset = static_cast<uint32_t>(scene.GetVerticesOffset());
        std::memcpy(&constants.cutaway.params.w, &verticesOffset, sizeof(uint32_t));
        const uint32_t positionsOffset = static_cast<uint32_t>(scene.GetPositionsOffset());
        std::memcpy(&constants.padding[0], &positionsOffset, sizeof(uint32_t));
        return constants;
    }

    BlendState VisibilityBlendState(bool write)
    {
        return BlendState(false, PE_BLEND_FACTOR_ONE, PE_BLEND_FACTOR_ZERO, PE_BLEND_OP_ADD, PE_BLEND_FACTOR_ONE,
                          PE_BLEND_FACTOR_ZERO, PE_BLEND_OP_ADD,
                          write ? PE_COLOR_COMPONENT_RGBA : static_cast<PeColorComponentFlags>(0));
    }

    void UpdateClusterSwPassInfos(bool enableSwRaster,
                                  std::shared_ptr<PassInfo> &swRasterPassInfo,
                                  std::shared_ptr<PassInfo> &swResolvePassInfo,
                                  const std::string &namePrefix)
    {
        if (!enableSwRaster)
        {
            if (swRasterPassInfo)
            {
                CommandBuffer::RetirePipelines(*swRasterPassInfo);
                swRasterPassInfo->DestroyShaders();
                swRasterPassInfo.reset();
            }

            if (swResolvePassInfo)
            {
                CommandBuffer::RetirePipelines(*swResolvePassInfo);
                swResolvePassInfo->DestroyShaders();
                swResolvePassInfo.reset();
            }

            return;
        }

        if (!swRasterPassInfo)
            swRasterPassInfo = std::make_shared<PassInfo>();

        const std::string swRasterPath = Path::RuntimeAssets + "Shaders/Compute/ClusterSwRasterCS.hlsl";
        swRasterPassInfo->name = namePrefix + "_ClusterSwRaster_pipeline";
        swRasterPassInfo->pCompShader = Shader::Create({.sourcePath = swRasterPath,
                                                        .entryPoint = "mainCS",
                                                        .stage = PE_SHADER_STAGE_COMPUTE,
                                                        .defines = std::vector<Define>{}});
        swRasterPassInfo->Update();

        if (!swResolvePassInfo)
            swResolvePassInfo = std::make_shared<PassInfo>();

        const std::string swResolvePath = Path::RuntimeAssets + "Shaders/Depth/ClusterSwResolve.hlsl";
        swResolvePassInfo->name = namePrefix + "_ClusterSwResolve_pipeline";
        swResolvePassInfo->pVertShader = Shader::Create({.sourcePath = swResolvePath,
                                                         .entryPoint = "mainVS",
                                                         .stage = PE_SHADER_STAGE_VERTEX,
                                                         .defines = std::vector<Define>{}});
        swResolvePassInfo->pFragShader = Shader::Create({.sourcePath = swResolvePath,
                                                         .entryPoint = "mainPS",
                                                         .stage = PE_SHADER_STAGE_FRAGMENT,
                                                         .defines = std::vector<Define>{}});
        swResolvePassInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        swResolvePassInfo->cullMode = PE_CULL_MODE_NONE;
        swResolvePassInfo->colorFormats = {PE_FORMAT_R32G32B32A32_UINT};
        swResolvePassInfo->colorBlendAttachments = {VisibilityBlendState(true)};
        swResolvePassInfo->depthFormat = RHII.GetDepthFormat();
        swResolvePassInfo->depthTestEnable = true;
        swResolvePassInfo->depthWriteEnable = true;
        swResolvePassInfo->depthCompareOp = PE_COMPARE_OP_GREATER;
        swResolvePassInfo->Update();
    }

    void DestroyClusterSwPassInfos(std::shared_ptr<PassInfo> &swRasterPassInfo,
                                   std::shared_ptr<PassInfo> &swResolvePassInfo)
    {
        if (swRasterPassInfo)
        {
            Shader::Destroy(swRasterPassInfo->pCompShader);
            swRasterPassInfo.reset();
        }

        if (swResolvePassInfo)
        {
            Shader::Destroy(swResolvePassInfo->pVertShader);
            Shader::Destroy(swResolvePassInfo->pFragShader);
            swResolvePassInfo.reset();
        }
    }

    void DestroyClusterMeshPassInfos(std::shared_ptr<PassInfo> &meshPassInfo,
                                     std::shared_ptr<PassInfo> &meshPassInfoDS)
    {
        for (std::shared_ptr<PassInfo> *slot : {&meshPassInfo, &meshPassInfoDS})
        {
            if (*slot)
            {
                CommandBuffer::RetirePipelines(**slot);
                (*slot)->DestroyShaders();
                slot->reset();
            }
        }
    }

    void UpdateClusterMeshPassInfos(bool enableMeshShaders,
                                    bool visibility,
                                    bool openpbrActive,
                                    std::shared_ptr<PassInfo> &meshPassInfo,
                                    std::shared_ptr<PassInfo> &meshPassInfoDS,
                                    const std::string &namePrefix)
    {
        if (!enableMeshShaders || !visibility)
        {
            DestroyClusterMeshPassInfos(meshPassInfo, meshPassInfoDS);
            return;
        }

        std::vector<Define> defines;
        defines.push_back(Define{"VISIBILITY", "1"});
        if (openpbrActive)
            defines.push_back(Define{"OPENPBR_ACTIVE", "1"});

        auto configure = [&](std::shared_ptr<PassInfo> &slot, const std::string &name, PeCullMode cullMode)
        {
            if (!slot)
                slot = std::make_shared<PassInfo>();

            slot->name = name;
            slot->pMeshShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Depth/ClusterMeshShaderMS.hlsl",
                                                .entryPoint = "mainMS",
                                                .stage = PE_SHADER_STAGE_MESH_EXT,
                                                .defines = defines});
            slot->pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Depth/VisibilityPS.hlsl",
                                                .entryPoint = "mainPS",
                                                .stage = PE_SHADER_STAGE_FRAGMENT,
                                                .defines = defines});
            slot->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
            slot->cullMode = cullMode;
            slot->colorFormats = {PE_FORMAT_R32G32B32A32_UINT};
            slot->colorBlendAttachments = {VisibilityBlendState(true)};
            slot->depthFormat = RHII.GetDepthFormat();
            slot->depthTestEnable = true;
            slot->depthWriteEnable = true;
            slot->Update();
        };

        configure(meshPassInfo, namePrefix + "_ClusterMesh_pipeline", PE_CULL_MODE_FRONT);
        configure(meshPassInfoDS, namePrefix + "_ClusterMesh_DS_pipeline", PE_CULL_MODE_NONE);
    }

    void UpdateClusterMeshSet1(Scene &scene,
                               uint32_t frameCount,
                               std::shared_ptr<PassInfo> &meshPassInfo,
                               std::shared_ptr<PassInfo> &meshPassInfoDS)
    {
        for (uint32_t i = 0; i < frameCount; ++i)
        {
            for (PassInfo *passInfo : {meshPassInfo.get(), meshPassInfoDS.get()})
            {
                if (!passInfo)
                    continue;

                const auto &sets = passInfo->GetDescriptors(i);
                if (sets.size() < 2 || !sets[1])
                    continue;

                Descriptor *setTextures = sets[1];
                setTextures->SetBuffer(0, scene.GetMeshConstants());
                setTextures->SetSampler(1, scene.GetDefaultSampler());
                setTextures->Update();
            }
        }
    }

    void UpdateClusterMeshSet0(Scene &scene,
                               uint32_t frame,
                               bool occlusion,
                               bool isLatePass,
                               std::shared_ptr<PassInfo> &meshPassInfo,
                               std::shared_ptr<PassInfo> &meshPassInfoDS)
    {
        if (scene.GetMeshCount() == 0 || !scene.HasClusterGeometry())
            return;

        Buffer *geometryBuffer = scene.GetBuffer();
        if (!geometryBuffer)
            return;

        Buffer *clusterPositions = scene.GetClusterPositionBuffer() ? scene.GetClusterPositionBuffer() : geometryBuffer;
        Buffer *clusterAttributes = scene.GetClusterAttributeBuffer() ? scene.GetClusterAttributeBuffer() : geometryBuffer;
        Buffer *clusterMeshlets = scene.GetClusterMeshletBuffer() ? scene.GetClusterMeshletBuffer() : geometryBuffer;
        Buffer *clusterMeshletVerts = scene.GetClusterMeshletVerticesBuffer()
                                          ? scene.GetClusterMeshletVerticesBuffer()
                                          : geometryBuffer;
        Buffer *clusterMeshletTris = scene.GetClusterMeshletTrianglesBuffer()
                                         ? scene.GetClusterMeshletTrianglesBuffer()
                                         : geometryBuffer;

        Buffer *counters = isLatePass
                               ? scene.GetOccCountersB(frame)
                               : (occlusion ? scene.GetOccCountersA(frame) : scene.GetCullingCountersBuffer(frame));
        Buffer *hwSS = isLatePass
                           ? scene.GetOccClusterHwSSB(frame)
                           : (occlusion ? scene.GetOccClusterHwSSA(frame) : scene.GetIndirectClusterHwSS(frame));
        Buffer *hwDS = isLatePass
                           ? scene.GetOccClusterHwDSB(frame)
                           : (occlusion ? scene.GetOccClusterHwDSA(frame) : scene.GetIndirectClusterHwDS(frame));

        if (!counters)
            return;

        auto updateSet = [&](PassInfo *passInfo, Buffer *clusterDraws)
        {
            if (!passInfo || !clusterDraws)
                return;

            const auto &sets = passInfo->GetDescriptors(frame);
            if (sets.empty() || !sets[0])
                return;

            Descriptor *set0 = sets[0];
            set0->SetBuffer(0, scene.GetUniforms(frame));
            set0->SetBuffer(1, scene.GetMeshConstants());
            set0->SetBuffer(2, geometryBuffer);
            set0->SetBuffer(3, clusterPositions);
            set0->SetBuffer(4, clusterAttributes);
            set0->SetBuffer(5, clusterDraws);
            set0->SetBuffer(6, counters);
            if (set0->HasBinding(7))
                set0->SetBuffer(7, scene.GetOpenPBRSkinningBinding(frame));
            if (set0->HasBinding(8))
                set0->SetBuffer(8, scene.GetMaterialTable() ? scene.GetMaterialTable() : geometryBuffer);
            if (set0->HasBinding(9))
                set0->SetBuffer(9, scene.GetMaterialByteBuffer() ? scene.GetMaterialByteBuffer() : geometryBuffer);
            if (set0->HasBinding(10))
                set0->SetBuffer(10, clusterMeshlets);
            if (set0->HasBinding(11))
                set0->SetBuffer(11, clusterMeshletVerts);
            if (set0->HasBinding(12))
                set0->SetBuffer(12, clusterMeshletTris);
            BindSubjectDepth(*set0);
            set0->Update();
        };

        updateSet(meshPassInfo.get(), hwSS);
        updateSet(meshPassInfoDS.get(), hwDS);
    }

    void DrawClusterMeshBucket(CommandBuffer *cmd,
                               PassInfo &passInfo,
                               const PushConstants_DepthPass &baseConstants,
                               const Image &depthTarget,
                               Buffer *counters,
                               uint32_t counterIdx,
                               uint32_t indirectArgSlot,
                               uint32_t clusterCap,
                               uint32_t positionsOffset)
    {
        PushConstants_DepthPass meshPc = baseConstants;
        meshPc.jointsCount = (depthTarget.GetWidth() & 0xFFFFu) | ((depthTarget.GetHeight() & 0xFFFFu) << 16u);
        std::memcpy(&meshPc.padding[0], &counterIdx, sizeof(uint32_t));
        std::memcpy(&meshPc.padding[1], &clusterCap, sizeof(uint32_t));
        std::memcpy(&meshPc.padding[2], &positionsOffset, sizeof(uint32_t));

        cmd->BindPipeline(passInfo);
        cmd->SetConstants(meshPc);
        cmd->PushConstants();
        cmd->DrawMeshTasksIndirect(counters, static_cast<size_t>(indirectArgSlot) * sizeof(uint32_t), 1u);
    }

    void DepthPass::SyncSubjectDepth(const Scene &scene)
    {
        if (!scene.HasCutawaySubjects())
        {
            m_subjectDepth = nullptr;
            return;
        }

        if (m_subjectDepth)
            return;

        if (!m_subjectSS)
        {
            ConfigurePasses(true);
            UpdateDescriptorSets();
        }

        m_subjectDepth = RequireActiveSceneRendererHost().CreateDepthStencilTarget(
            "cutawaySubjects", RHII.GetDepthFormat(), PE_IMAGE_USAGE_NONE, true, m_depthStencil->GetClearColor().x);
    }

    void BindSubjectDepth(Descriptor &set)
    {
        if (!set.HasBinding(13))
            return;

        Image *image = GetGlobalComponent<DepthPass>()->GetSubjectDepth();
        if (!image)
            image = ModelAsset::GetDefaultResources().black;

        set.SetImageView(13, image->GetSRV());
    }

    void DepthPass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();
        m_subjectDepth = nullptr;
        m_depthStencil = rs->GetDepthStencilTarget("depthStencil");
        m_visibility = SceneUsesVisibilityBuffer() ? rs->GetRenderTarget("visibility") : nullptr;

        m_attachments.clear();
        if (m_visibility)
        {
            Attachment visibility{};
            visibility.image = m_visibility;
            visibility.loadOp = PE_LOAD_OP_CLEAR;
            visibility.storeOp = PE_STORE_OP_STORE;
            m_attachments.push_back(visibility);
        }

        Attachment depth{};
        depth.image = m_depthStencil;
        depth.loadOp = PE_LOAD_OP_CLEAR;
        depth.storeOp = PE_STORE_OP_STORE;
        m_attachments.push_back(depth);

        if (!m_passInfoDS)
            m_passInfoDS = std::make_shared<PassInfo>();
    }

    void DepthPass::UpdatePassInfo()
    {
        m_openpbrActive = SceneUsesOpenPBR();
        ConfigurePasses(false);
    }

    void DepthPass::ConfigurePasses(bool subjectsOnly)
    {
        const bool visibility = m_visibility != nullptr;
        const bool openpbrActive = m_openpbrActive;
        auto configureDepthPass = [visibility, openpbrActive](PassInfo &passInfo,
                                                              const std::string &name,
                                                              PeCullMode cullMode,
                                                              bool clusterPull,
                                                              bool subject = false)
        {
            std::vector<Define> defines;
            if (visibility)
                defines.push_back(Define{"VISIBILITY", "1"});
            if (visibility && openpbrActive)
                defines.push_back(Define{"OPENPBR_ACTIVE", "1"});
            if (subject)
                defines.push_back(Define{"PE_SUBJECT_DEPTH", "1"});

            const bool writeVisibility = visibility && !subject;
            const std::string fragmentSource = writeVisibility ? "Shaders/Depth/VisibilityPS.hlsl"
                                                               : "Shaders/Depth/DepthPS.hlsl";

            std::vector<Define> vertDefines = defines;
            if (visibility && !SceneUsesWebProfile())
                vertDefines.push_back(Define{"CLUSTER_DISPLACEMENT", "1"});
            if (clusterPull)
                vertDefines.push_back(Define{"PE_CLUSTER_VERTEX_PULL", "1"});

            passInfo.name = name;
            passInfo.pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Depth/DepthVS.hlsl",
                                                   .entryPoint = "mainVS",
                                                   .stage = PE_SHADER_STAGE_VERTEX,
                                                   .defines = vertDefines});
            passInfo.pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + fragmentSource,
                                                   .entryPoint = "mainPS",
                                                   .stage = PE_SHADER_STAGE_FRAGMENT,
                                                   .defines = defines});
            passInfo.dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
            passInfo.cullMode = cullMode;

            passInfo.colorFormats = writeVisibility ? std::vector<::PeFormat>{PE_FORMAT_R32G32B32A32_UINT}
                                                    : std::vector<::PeFormat>{};
            passInfo.colorBlendAttachments = writeVisibility ? std::vector<BlendState>{VisibilityBlendState(true)}
                                                             : std::vector<BlendState>{};

            passInfo.depthFormat = RHII.GetDepthFormat();
            passInfo.depthTestEnable = true;
            passInfo.depthWriteEnable = true;
            passInfo.Update();
        };

        // A normal rebuild also refreshes existing subject variants, but never creates unused ones.
        if (subjectsOnly || m_subjectSS)
        {
            if (!m_subjectSS)
                m_subjectSS = std::make_shared<PassInfo>();
            if (!m_subjectDS)
                m_subjectDS = std::make_shared<PassInfo>();

            configureDepthPass(*m_subjectSS, "SubjectDepth_pipeline", PE_CULL_MODE_FRONT, false, true);
            configureDepthPass(*m_subjectDS, "SubjectDepth_DS_pipeline", PE_CULL_MODE_NONE, false, true);
        }

        if (subjectsOnly)
            return;

        configureDepthPass(*m_passInfo, "DepthPrePass_pipeline", PE_CULL_MODE_FRONT, false);

        if (!m_passInfoDS)
            m_passInfoDS = std::make_shared<PassInfo>();
        configureDepthPass(*m_passInfoDS, "DepthPrePass_DS_pipeline", PE_CULL_MODE_NONE, false);

        if (!SceneUsesWebProfile())
        {
            if (!m_clusterPullPassInfo)
                m_clusterPullPassInfo = std::make_shared<PassInfo>();
            configureDepthPass(*m_clusterPullPassInfo, "DepthPrePass_ClusterPull_pipeline", PE_CULL_MODE_FRONT, true);

            if (!m_clusterPullPassInfoDS)
                m_clusterPullPassInfoDS = std::make_shared<PassInfo>();
            configureDepthPass(*m_clusterPullPassInfoDS, "DepthPrePass_ClusterPull_DS_pipeline", PE_CULL_MODE_NONE, true);
        }
        else
        {
            DestroyClusterMeshPassInfos(m_clusterPullPassInfo, m_clusterPullPassInfoDS);
        }

        const bool enableSwRaster = m_visibility && RHII.GetCaps().atomicInt64 && !SceneUsesWebProfile();
        UpdateClusterSwPassInfos(enableSwRaster, m_swRasterPassInfo, m_swResolvePassInfo, "DepthPass");

        const bool enableMeshShaders = m_visibility && RHII.GetCaps().meshShaders && !SceneUsesWebProfile();
        UpdateClusterMeshPassInfos(enableMeshShaders, visibility, openpbrActive, m_clusterMeshPassInfo, m_clusterMeshPassInfoDS, "DepthPass");

        m_masks.Rebuild();
    }

    void DepthPass::Update()
    {
        Scene &scene = *GetActiveScene();
        m_masks.Update(scene);
        uint32_t frame = RHII.GetFrameIndex();

        const std::array passes{m_passInfo.get(), m_passInfoDS.get(), m_subjectSS.get(), m_subjectDS.get(),
                                m_clusterPullPassInfo.get(), m_clusterPullPassInfoDS.get()};
        uint64_t geoVersion = scene.GetGeometryVersion();
        if (geoVersion != m_lastGeometryVersion)
        {
            m_lastGeometryVersion = geoVersion;

            for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
            {
                for (PassInfo *passInfo : passes)
                {
                    if (!passInfo)
                        continue;

                    const auto &dpSets = passInfo->GetDescriptors(i);
                    if (dpSets.size() < 2 || !dpSets[1])
                        continue;

                    Descriptor *dpSetTextures = dpSets[1];
                    dpSetTextures->SetBuffer(0, scene.GetMeshConstants());
                    dpSetTextures->SetSampler(1, scene.GetDefaultSampler());
                    dpSetTextures->Update();
                }
            }

            UpdateClusterMeshSet1(scene, RHII.GetFrameSlotCount(), m_clusterMeshPassInfo, m_clusterMeshPassInfoDS);
        }

        if (scene.GetMeshCount() > 0)
        {
            for (PassInfo *passInfo : passes)
            {
                if (!passInfo)
                    continue;

                const auto &sets = passInfo->GetDescriptors(frame);
                if (sets.empty() || !sets[0])
                    continue;

                Descriptor *setUniforms = sets[0];
                setUniforms->SetBuffer(0, scene.GetUniforms(frame));
                setUniforms->SetBuffer(1, scene.GetMeshConstants());

                if (setUniforms->HasBinding(2)) // DX12 VISIBILITY variant: DepthVS's IndirectAll
                    setUniforms->SetBuffer(2, scene.GetIndirectAll());

                if (setUniforms->HasBinding(3))
                    setUniforms->SetBuffer(3, scene.GetOpenPBRSkinningBinding(frame));

                Buffer *fallback = scene.GetBuffer();
                if (setUniforms->HasBinding(4))
                    setUniforms->SetBuffer(4, fallback);
                if (setUniforms->HasBinding(5))
                    setUniforms->SetBuffer(5, scene.GetMaterialTable() ? scene.GetMaterialTable() : fallback);
                if (setUniforms->HasBinding(6))
                    setUniforms->SetBuffer(6, scene.GetMaterialByteBuffer() ? scene.GetMaterialByteBuffer() : fallback);
                if (setUniforms->HasBinding(7))
                    setUniforms->SetBuffer(7, scene.GetClusterPositionBuffer() ? scene.GetClusterPositionBuffer() : fallback);
                if (setUniforms->HasBinding(8))
                    setUniforms->SetBuffer(8, scene.GetClusterAttributeBuffer() ? scene.GetClusterAttributeBuffer() : fallback);

                BindSubjectDepth(*setUniforms);
                setUniforms->Update();
            }

            const bool occlusion = Settings::Get<SceneSettings>().occlusion_culling;
            UpdateClusterMeshSet0(scene, frame, occlusion, false, m_clusterMeshPassInfo, m_clusterMeshPassInfoDS);
        }
    }

    void DepthPass::CreateUniforms(CommandBuffer *cmd)
    {
        // depth uniforms are created with the geometry
    }

    void DepthPass::UpdateDescriptorSets()
    {
        // Force geometry-dependent descriptor rebind on next Update()
        m_lastGeometryVersion = ~0ull;
    }

    void DepthPass::DeclareInputs(RGBuilder &builder)
    {
        Scene *scene = GetActiveScene();
        if (!scene)
            return;
        const uint32_t frame = RHII.GetFrameIndex();
        builder.ReadBuffer(scene->GetOpenPBRSkinningBuffer(frame));
        builder.ReadBuffer(Settings::Get<SceneSettings>().occlusion_culling ? scene->GetOccCountersA(frame)
                                                                            : scene->GetCullingCountersBuffer(frame));
    }

    void DepthPass::ExecutePass(CommandBuffer *cmd)
    {
        PE_ERROR_IF(m_scene == nullptr, "Scene was not set");

        if (m_scene->GetMeshCount() == 0)
        {
            ClearDepthStencil(cmd);

            if (m_visibility) // the resolve must never read last frame's IDs
                cmd->ClearColors({m_visibility});
        }
        else
        {
            const PushConstants_DepthPass pushConstants = MakeDepthPassConstants(*m_scene, *m_depthStencil);

            uint32_t frame = RHII.GetFrameIndex();
            const bool clusterVis = SceneUsesClusterVisBuffer();
            const bool streamingActive = m_scene->IsClusterStreamingActive();
            const bool drawClusterHw = clusterVis && m_scene->HasClusterGeometry();
            const bool useClusterMeshShaders = drawClusterHw &&
                                               m_scene->m_useClusterMeshShaders &&
                                               m_visibility &&
                                               m_clusterMeshPassInfo &&
                                               m_clusterMeshPassInfo->pMeshShader &&
                                               m_clusterMeshPassInfoDS &&
                                               m_clusterMeshPassInfoDS->pMeshShader;
            const uint32_t clusterCap = m_scene->GetIndirectCapacity();
            const uint32_t meshMaxDraws = m_scene->GetMeshIndirectCapacity();
            const uint32_t opaqueMaxDraws = clusterVis ? meshMaxDraws : clusterCap;

            // Two-phase Hi-Z: when occlusion culling is on, the depth prepass draws only set A
            // (objects visible last frame, produced by CullPhase1@180); set B (newly disoccluded)
            // is added later by DepthLatePass@270. Otherwise it draws the frustum-culled set from
            // CullingPass@50. Both layouts share the 7-slot counter convention (0/1 = opaque/alpha-cut
            // single-sided, 5/6 = double-sided).
            const bool occlusion = Settings::Get<SceneSettings>().occlusion_culling;
            Buffer *counters = occlusion ? m_scene->GetOccCountersA(frame) : m_scene->GetCullingCountersBuffer(frame);
            Buffer *opaqueSS = occlusion ? m_scene->GetOccOpaqueSSA(frame) : m_scene->GetIndirectOpaqueSS(frame);
            Buffer *alphaCutSS = occlusion ? m_scene->GetOccAlphaCutSSA(frame) : m_scene->GetIndirectAlphaCutSS(frame);
            Buffer *opaqueDS = occlusion ? m_scene->GetOccOpaqueDSA(frame) : m_scene->GetIndirectOpaqueDS(frame);
            Buffer *alphaCutDS = occlusion ? m_scene->GetOccAlphaCutDSA(frame) : m_scene->GetIndirectAlphaCutDS(frame);
            Buffer *hwClusterSS = occlusion ? m_scene->GetOccClusterHwSSA(frame) : m_scene->GetIndirectClusterHwSS(frame);
            Buffer *hwClusterDS = occlusion ? m_scene->GetOccClusterHwDSA(frame) : m_scene->GetIndirectClusterHwDS(frame);

            m_masks.Prepare(cmd, *m_scene);

            if (m_subjectDepth)
            {
                // Replay the same visible LODs, instance IDs, pose and alpha coverage. Only the subject
                // vertex variant clips non-subjects. Clear every frame, including empty draw buckets.
                Attachment depth{};
                depth.image = m_subjectDepth;
                depth.loadOp = PE_LOAD_OP_CLEAR;
                depth.storeOp = PE_STORE_OP_STORE;
                cmd->BeginPass(1, &depth, "SubjectDepth");
                cmd->SetViewport(0.f, 0.f, m_subjectDepth->GetWidth_f(), m_subjectDepth->GetHeight_f());
                cmd->SetScissor(0, 0, m_subjectDepth->GetWidth(), m_subjectDepth->GetHeight());
                cmd->BindPipeline(*m_subjectSS);
                cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
                cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
                m_scene->BindDrawIdBuffer(cmd);
                cmd->SetConstants(pushConstants);
                cmd->PushConstants();
                m_scene->DrawBucket(cmd, opaqueSS, counters, 0, opaqueMaxDraws);
                m_scene->DrawBucket(cmd, alphaCutSS, counters, 1, meshMaxDraws);
                cmd->BindPipeline(*m_subjectDS);
                m_scene->DrawBucket(cmd, opaqueDS, counters, 5, opaqueMaxDraws);
                m_scene->DrawBucket(cmd, alphaCutDS, counters, 6, meshMaxDraws);

                for (bool ds : {false, true})
                {
                    GetMasks().Draw(cmd, *m_scene, ds ? alphaCutDS : alphaCutSS, counters,
                                    ds ? 6 : 1, meshMaxDraws, ds, nullptr, 0, nullptr, true);
                }

                cmd->EndPass();

                cmd->ImageBarrier({.image = m_subjectDepth,
                                   .layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                   .stageFlags = PE_STAGE_FRAGMENT_SHADER,
                                   .accessMask = PE_ACCESS_SHADER_READ});
            }

            cmd->BeginPass(static_cast<uint32_t>(m_attachments.size()), m_attachments.data(), "DepthPass");
            cmd->SetViewport(0.f, 0.f, m_depthStencil->GetWidth_f(), m_depthStencil->GetHeight_f());
            cmd->SetScissor(0, 0, m_depthStencil->GetWidth(), m_depthStencil->GetHeight());
            cmd->BindPipeline(*m_passInfo);
            cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
            cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
            m_scene->BindDrawIdBuffer(cmd);
            cmd->SetConstants(pushConstants);
            cmd->PushConstants();
            const bool useClusterPull = drawClusterHw &&
                                        !useClusterMeshShaders &&
                                        m_scene->HasClusterStreamedVertices() &&
                                        m_clusterPullPassInfo &&
                                        m_clusterPullPassInfo->pVertShader &&
                                        m_clusterPullPassInfoDS &&
                                        m_clusterPullPassInfoDS->pVertShader;

            m_scene->DrawBucket(cmd, opaqueSS, counters, 0, opaqueMaxDraws);
            m_scene->DrawBucket(cmd, alphaCutSS, counters, 1, meshMaxDraws);
            if (drawClusterHw && !useClusterMeshShaders)
            {
                if (useClusterPull)
                {
                    cmd->BindPipeline(*m_clusterPullPassInfo);
                    m_scene->BindDrawIdBuffer(cmd);
                    cmd->SetConstants(pushConstants);
                    cmd->PushConstants();
                }
                m_scene->DrawBucket(cmd, hwClusterSS, counters, 10, clusterCap);
            }

            cmd->BindPipeline(*m_passInfoDS);
            if (useClusterPull)
            {
                cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
                m_scene->BindDrawIdBuffer(cmd);
                cmd->SetConstants(pushConstants);
                cmd->PushConstants();
            }
            m_scene->DrawBucket(cmd, opaqueDS, counters, 5, opaqueMaxDraws);
            m_scene->DrawBucket(cmd, alphaCutDS, counters, 6, meshMaxDraws);
            if (drawClusterHw && !useClusterMeshShaders)
            {
                if (useClusterPull)
                {
                    cmd->BindPipeline(*m_clusterPullPassInfoDS);
                    m_scene->BindDrawIdBuffer(cmd);
                    cmd->SetConstants(pushConstants);
                    cmd->PushConstants();
                }
                m_scene->DrawBucket(cmd, hwClusterDS, counters, 11, clusterCap);
            }

            m_masks.Draw(cmd, *m_scene, alphaCutSS, counters, 1, meshMaxDraws, false, nullptr, 0, &pushConstants.cutaway);
            m_masks.Draw(cmd, *m_scene, alphaCutDS, counters, 6, meshMaxDraws, true, nullptr, 0, &pushConstants.cutaway);

            if (useClusterMeshShaders)
            {
                const uint32_t meshClusterCap = clusterCap | (streamingActive ? 0x80000000u : 0u);
                DrawClusterMeshBucket(cmd, *m_clusterMeshPassInfo, pushConstants, *m_depthStencil, counters, 10u, 12u, meshClusterCap, m_scene->GetPositionsOffset());
                DrawClusterMeshBucket(cmd, *m_clusterMeshPassInfoDS, pushConstants, *m_depthStencil, counters, 11u, 15u, meshClusterCap, m_scene->GetPositionsOffset());
            }
            cmd->EndPass();

            if (m_visibility && m_scene->IsClusterSwRasterActive())
            {
                Buffer *swQueue = occlusion ? m_scene->GetClusterSwQueueA(frame) : m_scene->GetClusterSwQueue(frame);
                m_scene->DispatchClusterSwRaster(cmd,
                                                 m_swRasterPassInfo.get(),
                                                 m_swResolvePassInfo.get(),
                                                 m_depthStencil,
                                                 m_visibility,
                                                 swQueue,
                                                 true,
                                                 0u);
            }
        }

        m_scene = nullptr;
    }

    void DepthPass::Resize(uint32_t width, uint32_t height)
    {
        Init();

        // Depth-only passes need an explicit rebuild when visibility changes the shaders and color formats.
        const std::vector<::PeFormat> wanted = m_visibility ? std::vector<::PeFormat>{PE_FORMAT_R32G32B32A32_UINT}
                                                            : std::vector<::PeFormat>{};
        if (m_passInfo && (m_passInfo->colorFormats != wanted || m_openpbrActive != SceneUsesOpenPBR()))
        {
            for (PassInfo *pi : GetPassInfos())
            {
                if (pi)
                    pi->DestroyShaders();
            }

            UpdatePassInfo();
        }

        UpdateDescriptorSets();
    }

    void DepthPass::ClearDepthStencil(CommandBuffer *cmd)
    {
        cmd->ClearDepthStencils({m_depthStencil});
    }

    void DepthPass::Destroy()
    {
        m_masks.Clear();
        m_lastGeometryVersion = ~0ull; // a re-initialized pass starts with empty descriptors

        DestroyClusterMeshPassInfos(m_subjectSS, m_subjectDS);
        DestroyClusterSwPassInfos(m_swRasterPassInfo, m_swResolvePassInfo);
        DestroyClusterMeshPassInfos(m_clusterMeshPassInfo, m_clusterMeshPassInfoDS);
        DestroyClusterMeshPassInfos(m_clusterPullPassInfo, m_clusterPullPassInfoDS);

        if (!m_passInfoDS)
            return;

        Shader::Destroy(m_passInfoDS->pVertShader);
        Shader::Destroy(m_passInfoDS->pFragShader);
        m_passInfoDS.reset();
    }
} // namespace pe
