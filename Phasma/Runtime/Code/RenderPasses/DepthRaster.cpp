#include "DepthRaster.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/Shader.h"
#include "Render/SceneRenderTargets.h"
#include "RenderPasses/DepthPass.h"
#include "RenderPasses/OpenPBRMask.h"
#include "Scene/Scene.h"

namespace pe
{
    namespace
    {
        constexpr ::PeFormat kVisibilityFormat = PE_FORMAT_R32G32B32A32_UINT;
        constexpr uint32_t kClusterSwLatePhase = 0x01000000u;   // PE_CLUSTER_SW_PHASE_BIT in ClusterCommon.hlsl
        constexpr uint32_t kStreamedClusterDraws = 0x80000000u; // streamingMode in ClusterMeshShaderMS.hlsl

        // PushConstants_DepthPass as ClusterMeshShaderMS.hlsl reads it.
        struct PushConstants_ClusterMesh
        {
            uint32_t viewportSize; // width in the low half, height in the high half
            uint32_t counterIndex;
            uint32_t drawCapacity;
            uint32_t positionsOffset;
            CutawayConstants cutaway;
        };
        static_assert(sizeof(PushConstants_ClusterMesh) == sizeof(PushConstants_DepthPass));

        Shader *CreateShader(const char *path,
                             const char *entryPoint,
                             PeShaderStageFlags stage,
                             const std::vector<Define> &defines = {})
        {
            return Shader::Create({.sourcePath = Path::RuntimeAssets + path,
                                   .entryPoint = entryPoint,
                                   .stage = stage,
                                   .defines = defines});
        }

        void SetDepthTargetState(PassInfo &info, bool writesVisibility)
        {
            info.dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
            info.colorFormats.clear();
            info.colorBlendAttachments.clear();
            if (writesVisibility)
            {
                info.colorFormats = {kVisibilityFormat};
                info.colorBlendAttachments = {VisibilityBlendState(true)};
            }

            info.depthFormat = RHII.GetDepthFormat();
            info.depthTestEnable = true;
            info.depthWriteEnable = true;
        }

        void ConfigureDepthPipeline(PassInfo &info,
                                    const std::string &name,
                                    PeCullMode cullMode,
                                    const DepthPipelineVariant &variant)
        {
            std::vector<Define> defines;
            if (variant.visibility)
                defines.push_back({"VISIBILITY", "1"});
            if (variant.visibility && variant.openpbr)
                defines.push_back({"OPENPBR_ACTIVE", "1"});
            if (variant.subject)
                defines.push_back({"PE_SUBJECT_DEPTH", "1"});

            std::vector<Define> vertexDefines = defines;
            if (variant.visibility && !SceneUsesWebProfile())
                vertexDefines.push_back({"CLUSTER_DISPLACEMENT", "1"});
            if (variant.clusterPull)
                vertexDefines.push_back({"PE_CLUSTER_VERTEX_PULL", "1"});

            const bool writesVisibility = variant.visibility && !variant.subject;
            const char *pixelShader = writesVisibility ? "Shaders/Depth/VisibilityPS.hlsl" : "Shaders/Depth/DepthPS.hlsl";

            info.name = name;
            info.pVertShader = CreateShader("Shaders/Depth/DepthVS.hlsl", "mainVS", PE_SHADER_STAGE_VERTEX, vertexDefines);
            info.pFragShader = CreateShader(pixelShader, "mainPS", PE_SHADER_STAGE_FRAGMENT, defines);
            info.cullMode = cullMode;
            SetDepthTargetState(info, writesVisibility);
            info.Update();
        }

        // Set 1 of every depth pipeline changes only with the geometry buffers.
        void UpdateMaterialSets(Scene &scene, const std::vector<PassInfo *> &passInfos)
        {
            for (uint32_t slot = 0; slot < RHII.GetFrameSlotCount(); ++slot)
            {
                for (PassInfo *info : passInfos)
                {
                    const auto &sets = info->GetDescriptors(slot);
                    if (sets.size() < 2 || !sets[1])
                        continue;

                    Descriptor &materialSet = *sets[1];
                    materialSet.SetBuffer(0, scene.GetMeshConstants());
                    materialSet.SetSampler(1, scene.GetDefaultSampler());
                    materialSet.Update();
                }
            }
        }

        // Set 0 of the DepthVS.hlsl pipelines.
        void UpdateMeshFrameSet(Descriptor &set, Scene &scene)
        {
            const uint32_t frame = RHII.GetFrameIndex();
            Buffer *geometry = scene.GetBuffer();
            const auto orGeometry = [geometry](Buffer *buffer)
            { return buffer ? buffer : geometry; };

            set.SetBuffer(0, scene.GetUniforms(frame));
            set.SetBuffer(1, scene.GetMeshConstants());
            SetBufferIfBound(set, 2, scene.GetIndirectAll()); // DX12 has no base vertex in SV_VertexID
            SetBufferIfBound(set, 3, scene.GetOpenPBRSkinningBinding(frame));
            SetBufferIfBound(set, 4, geometry);
            SetBufferIfBound(set, 5, orGeometry(scene.GetMaterialTable()));
            SetBufferIfBound(set, 6, orGeometry(scene.GetMaterialByteBuffer()));
            SetBufferIfBound(set, 7, orGeometry(scene.GetClusterPositionBuffer()));
            SetBufferIfBound(set, 8, orGeometry(scene.GetClusterAttributeBuffer()));
            BindSubjectDepth(set);
            set.Update();
        }

        // Set 0 of the ClusterMeshShaderMS.hlsl pipelines.
        void UpdateClusterFrameSet(Descriptor &set, Scene &scene, Buffer *clusterDraws, Buffer *counters)
        {
            const uint32_t frame = RHII.GetFrameIndex();
            Buffer *geometry = scene.GetBuffer();
            const auto orGeometry = [geometry](Buffer *buffer)
            { return buffer ? buffer : geometry; };

            set.SetBuffer(0, scene.GetUniforms(frame));
            set.SetBuffer(1, scene.GetMeshConstants());
            set.SetBuffer(2, geometry);
            set.SetBuffer(3, orGeometry(scene.GetClusterPositionBuffer()));
            set.SetBuffer(4, orGeometry(scene.GetClusterAttributeBuffer()));
            set.SetBuffer(5, clusterDraws);
            set.SetBuffer(6, counters);
            SetBufferIfBound(set, 7, scene.GetOpenPBRSkinningBinding(frame));
            SetBufferIfBound(set, 8, orGeometry(scene.GetMaterialTable()));
            SetBufferIfBound(set, 9, orGeometry(scene.GetMaterialByteBuffer()));
            SetBufferIfBound(set, 10, orGeometry(scene.GetClusterMeshletBuffer()));
            SetBufferIfBound(set, 11, orGeometry(scene.GetClusterMeshletVerticesBuffer()));
            SetBufferIfBound(set, 12, orGeometry(scene.GetClusterMeshletTrianglesBuffer()));
            BindSubjectDepth(set);
            set.Update();
        }

    } // namespace

    void ConfigureDepthPipelines(SidedPassInfos &infos, const std::string &name, const DepthPipelineVariant &variant)
    {
        infos.EnsureCreated();
        ConfigureDepthPipeline(*infos.singleSided, name + "_pipeline", PE_CULL_MODE_FRONT, variant);
        ConfigureDepthPipeline(*infos.doubleSided, name + "_DS_pipeline", PE_CULL_MODE_NONE, variant);
    }

    BlendState VisibilityBlendState(bool write)
    {
        return BlendState(false,
                          PE_BLEND_FACTOR_ONE,
                          PE_BLEND_FACTOR_ZERO,
                          PE_BLEND_OP_ADD,
                          PE_BLEND_FACTOR_ONE,
                          PE_BLEND_FACTOR_ZERO,
                          PE_BLEND_OP_ADD,
                          write ? PE_COLOR_COMPONENT_RGBA : static_cast<PeColorComponentFlags>(0));
    }

    void BindDepthGeometry(CommandBuffer *cmd, PassInfo &pipeline, Scene &scene, const PushConstants_DepthPass &constants)
    {
        // Vertex buffers follow the pipeline: DX12 takes their stride from the bound one.
        cmd->BindPipeline(pipeline);
        cmd->BindIndexBuffer(scene.GetBuffer(), 0);
        cmd->BindVertexBuffer(scene.GetBuffer(), scene.GetPositionsOffset());
        scene.BindDrawIdBuffer(cmd);
        cmd->SetConstants(constants);
        cmd->PushConstants();
    }

    void DepthRaster::Rebuild(const std::string &name, bool visibility, bool openpbr)
    {
        m_visibility = visibility;
        m_openpbr = openpbr;
        ConfigureDepthPipelines(m_meshes, name, {.visibility = visibility, .openpbr = openpbr});

        const bool web = SceneUsesWebProfile();
        if (web)
            m_clusterPull.Retire();
        else
            ConfigureDepthPipelines(m_clusterPull,
                                    name + "_ClusterPull",
                                    {.visibility = visibility, .openpbr = openpbr, .clusterPull = true});

        if (visibility && !web && RHII.GetCaps().atomicInt64)
        {
            RebuildSoftwareRaster(name);
        }
        else
        {
            RetirePassInfo(m_swRaster);
            RetirePassInfo(m_swResolve);
        }

        if (visibility && !web && RHII.GetCaps().meshShaders)
            RebuildClusterMeshShaders(name);
        else
            m_clusterMeshShader.Retire();
    }

    void DepthRaster::RebuildClusterMeshShaders(const std::string &name)
    {
        std::vector<Define> defines{{"VISIBILITY", "1"}};
        if (m_openpbr)
            defines.push_back({"OPENPBR_ACTIVE", "1"});

        const auto configure = [&](PassInfo &info, const std::string &pipelineName, PeCullMode cullMode)
        {
            info.name = pipelineName;
            info.pMeshShader = CreateShader("Shaders/Depth/ClusterMeshShaderMS.hlsl",
                                            "mainMS",
                                            PE_SHADER_STAGE_MESH_EXT,
                                            defines);
            info.pFragShader = CreateShader("Shaders/Depth/VisibilityPS.hlsl", "mainPS", PE_SHADER_STAGE_FRAGMENT, defines);
            info.cullMode = cullMode;
            SetDepthTargetState(info, true);
            info.Update();
        };

        m_clusterMeshShader.EnsureCreated();
        configure(*m_clusterMeshShader.singleSided, name + "_ClusterMesh_pipeline", PE_CULL_MODE_FRONT);
        configure(*m_clusterMeshShader.doubleSided, name + "_ClusterMesh_DS_pipeline", PE_CULL_MODE_NONE);
    }

    void DepthRaster::RebuildSoftwareRaster(const std::string &name)
    {
        EnsurePassInfo(m_swRaster);
        RebuildComputePass(*m_swRaster, name + "_ClusterSwRaster_pipeline", "Shaders/Compute/ClusterSwRasterCS.hlsl", {});

        EnsurePassInfo(m_swResolve);
        PassInfo &resolve = *m_swResolve;
        resolve.name = name + "_ClusterSwResolve_pipeline";
        resolve.pVertShader = CreateShader("Shaders/Depth/ClusterSwResolve.hlsl", "mainVS", PE_SHADER_STAGE_VERTEX);
        resolve.pFragShader = CreateShader("Shaders/Depth/ClusterSwResolve.hlsl", "mainPS", PE_SHADER_STAGE_FRAGMENT);
        resolve.cullMode = PE_CULL_MODE_NONE;
        SetDepthTargetState(resolve, true);
        resolve.depthCompareOp = PE_COMPARE_OP_GREATER;
        resolve.Update();
    }

    bool DepthRaster::IsBuiltFor(bool visibility, bool openpbr) const
    {
        return m_visibility == visibility && m_openpbr == openpbr;
    }

    void DepthRaster::Destroy()
    {
        m_meshes.Retire();
        m_clusterPull.Retire();
        m_clusterMeshShader.Retire();
        RetirePassInfo(m_swRaster);
        RetirePassInfo(m_swResolve);
        InvalidateDescriptors();
    }

    void DepthRaster::AppendTo(std::vector<PassInfo *> &passInfos) const
    {
        m_meshes.AppendTo(passInfos);
        m_clusterPull.AppendTo(passInfos);
        m_clusterMeshShader.AppendTo(passInfos);
        for (PassInfo *info : {m_swRaster.get(), m_swResolve.get()})
        {
            if (info)
                passInfos.push_back(info);
        }
    }

    void DepthRaster::UpdateDescriptors(Scene &scene, const MeshDrawLists &lists, const SidedPassInfos &extra)
    {
        std::vector<PassInfo *> meshPipelines;
        m_meshes.AppendTo(meshPipelines);
        m_clusterPull.AppendTo(meshPipelines);
        extra.AppendTo(meshPipelines);

        if (scene.GetGeometryVersion() != m_lastGeometryVersion)
        {
            m_lastGeometryVersion = scene.GetGeometryVersion();

            std::vector<PassInfo *> pipelines = meshPipelines;
            m_clusterMeshShader.AppendTo(pipelines);
            UpdateMaterialSets(scene, pipelines);
        }

        if (scene.GetMeshCount() == 0)
            return;

        for (PassInfo *info : meshPipelines)
        {
            if (Descriptor *set = GetFrameSet(*info))
                UpdateMeshFrameSet(*set, scene);
        }

        UpdateClusterMeshShaderDescriptors(scene, lists);
    }

    void DepthRaster::UpdateClusterMeshShaderDescriptors(Scene &scene, const MeshDrawLists &lists) const
    {
        if (!m_clusterMeshShader.singleSided || !scene.HasClusterGeometry() || !scene.GetBuffer() || !lists.counters)
            return;

        for (const SidedDrawLists &side : lists.sides)
        {
            Descriptor *set = GetFrameSet(m_clusterMeshShader.For(side.doubleSided));
            if (set && side.clusters)
                UpdateClusterFrameSet(*set, scene, side.clusters, lists.counters);
        }
    }

    DepthRaster::ClusterPath DepthRaster::SelectClusterPath(const Scene &scene, bool meshShaders) const
    {
        if (!SceneUsesClusterVisBuffer() || !scene.HasClusterGeometry())
            return ClusterPath::None;

        if (meshShaders && m_clusterMeshShader.singleSided)
            return ClusterPath::MeshShader;

        if (scene.HasClusterStreamedVertices() && m_clusterPull.singleSided)
            return ClusterPath::VertexPull;

        return ClusterPath::Indexed;
    }

    void DepthRaster::Draw(CommandBuffer *cmd,
                           Scene &scene,
                           const Image &depth,
                           const PushConstants_DepthPass &constants,
                           const MeshDrawLists &lists,
                           const OpenPBRMask &masks,
                           bool clusterMeshShaders) const
    {
        const ClusterPath clusterPath = SelectClusterPath(scene, clusterMeshShaders);
        const bool indexedClusters = clusterPath == ClusterPath::Indexed || clusterPath == ClusterPath::VertexPull;

        cmd->SetViewport(0.f, 0.f, depth.GetWidth_f(), depth.GetHeight_f());
        cmd->SetScissor(0, 0, depth.GetWidth(), depth.GetHeight());

        for (const SidedDrawLists &side : lists.sides)
        {
            BindDepthGeometry(cmd, m_meshes.For(side.doubleSided), scene, constants);
            DrawMeshLists(cmd, scene, lists, side);

            if (!indexedClusters)
                continue;

            if (clusterPath == ClusterPath::VertexPull)
                BindDepthGeometry(cmd, m_clusterPull.For(side.doubleSided), scene, constants);

            scene.DrawBucket(cmd, side.clusters, lists.counters, side.clusterBucket, scene.GetIndirectCapacity());
        }

        for (const SidedDrawLists &side : lists.sides)
        {
            masks.Draw(cmd,
                       scene,
                       side.alphaCut,
                       lists.counters,
                       side.alphaCutBucket,
                       scene.GetMeshIndirectCapacity(),
                       side.doubleSided,
                       nullptr,
                       0,
                       &constants.cutaway);
        }

        if (clusterPath == ClusterPath::MeshShader)
            DrawClusterMeshTasks(cmd, scene, depth, constants, lists);
    }

    void DepthRaster::DrawClusterMeshTasks(CommandBuffer *cmd,
                                           const Scene &scene,
                                           const Image &depth,
                                           const PushConstants_DepthPass &constants,
                                           const MeshDrawLists &lists) const
    {
        PushConstants_ClusterMesh clusterConstants{};
        clusterConstants.viewportSize = (depth.GetWidth() & 0xFFFFu) | ((depth.GetHeight() & 0xFFFFu) << 16u);
        clusterConstants.drawCapacity = scene.GetIndirectCapacity();
        if (scene.IsClusterStreamingActive())
            clusterConstants.drawCapacity |= kStreamedClusterDraws;
        clusterConstants.positionsOffset = static_cast<uint32_t>(scene.GetPositionsOffset());
        clusterConstants.cutaway = constants.cutaway;

        for (const SidedDrawLists &side : lists.sides)
        {
            clusterConstants.counterIndex = side.clusterBucket;
            cmd->BindPipeline(m_clusterMeshShader.For(side.doubleSided));
            cmd->SetConstants(clusterConstants);
            cmd->PushConstants();
            cmd->DrawMeshTasksIndirect(lists.counters, side.clusterMeshTaskArgs * sizeof(uint32_t), 1u);
        }
    }

    void DepthRaster::RasterSmallClusters(CommandBuffer *cmd,
                                          Scene &scene,
                                          Image *depth,
                                          Image *visibility,
                                          const MeshDrawLists &lists,
                                          bool latePhase) const
    {
        if (!visibility || !scene.IsClusterSwRasterActive())
            return;

        scene.DispatchClusterSwRaster(cmd,
                                      m_swRaster.get(),
                                      m_swResolve.get(),
                                      depth,
                                      visibility,
                                      lists.clusterSwQueue,
                                      !latePhase,
                                      latePhase ? kClusterSwLatePhase : 0u);
    }
} // namespace pe
