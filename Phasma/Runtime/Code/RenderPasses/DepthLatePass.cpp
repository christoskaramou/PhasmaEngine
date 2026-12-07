#include "DepthLatePass.h"
#include "DepthPass.h" // PushConstants_DepthPass
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Render/SceneRendererHost.h"
#include "Render/SceneRenderTargets.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    void DepthLatePass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();
        m_depthStencil = rs->GetDepthStencilTarget("depthStencil");
        m_visibility = SceneUsesVisibilityBuffer() ? rs->GetRenderTarget("visibility") : nullptr;

        // Preserve set A's depth and payload; set B adds the nearest of A and B.
        m_attachments.clear();
        if (m_visibility)
        {
            Attachment visibility{};
            visibility.image = m_visibility;
            visibility.loadOp = PE_LOAD_OP_LOAD;
            visibility.storeOp = PE_STORE_OP_STORE;
            m_attachments.push_back(visibility);
        }

        Attachment depth{};
        depth.image = m_depthStencil;
        depth.loadOp = PE_LOAD_OP_LOAD;
        depth.storeOp = PE_STORE_OP_STORE;
        m_attachments.push_back(depth);

        if (!m_passInfoDS)
            m_passInfoDS = std::make_shared<PassInfo>();
    }

    void DepthLatePass::UpdatePassInfo()
    {
        const bool visibility = m_visibility != nullptr;
        m_openpbrActive = SceneUsesOpenPBR();
        const bool openpbrActive = m_openpbrActive;
        auto configureDepthPass = [visibility, openpbrActive](PassInfo &passInfo,
                                                              const std::string &name,
                                                              PeCullMode cullMode,
                                                              bool clusterPull)
        {
            std::vector<Define> defines;
            if (visibility)
                defines.push_back(Define{"VISIBILITY", "1"});
            if (visibility && openpbrActive)
                defines.push_back(Define{"OPENPBR_ACTIVE", "1"});
            const std::string fragmentSource = visibility ? "Shaders/Depth/VisibilityPS.hlsl" : "Shaders/Depth/DepthPS.hlsl";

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

            passInfo.colorFormats = visibility ? std::vector<::PeFormat>{PE_FORMAT_R32G32B32A32_UINT}
                                               : std::vector<::PeFormat>{};
            passInfo.colorBlendAttachments = visibility ? std::vector<BlendState>{VisibilityBlendState(true)}
                                                        : std::vector<BlendState>{};

            passInfo.depthFormat = RHII.GetDepthFormat();
            passInfo.depthTestEnable = true;
            passInfo.depthWriteEnable = true;
            passInfo.Update();
        };

        configureDepthPass(*m_passInfo, "DepthLatePass_pipeline", PE_CULL_MODE_FRONT, false);

        if (!m_passInfoDS)
            m_passInfoDS = std::make_shared<PassInfo>();
        configureDepthPass(*m_passInfoDS, "DepthLatePass_DS_pipeline", PE_CULL_MODE_NONE, false);

        if (!SceneUsesWebProfile())
        {
            if (!m_clusterPullPassInfo)
                m_clusterPullPassInfo = std::make_shared<PassInfo>();
            configureDepthPass(*m_clusterPullPassInfo, "DepthLatePass_ClusterPull_pipeline", PE_CULL_MODE_FRONT, true);

            if (!m_clusterPullPassInfoDS)
                m_clusterPullPassInfoDS = std::make_shared<PassInfo>();
            configureDepthPass(*m_clusterPullPassInfoDS, "DepthLatePass_ClusterPull_DS_pipeline", PE_CULL_MODE_NONE, true);
        }
        else
        {
            DestroyClusterMeshPassInfos(m_clusterPullPassInfo, m_clusterPullPassInfoDS);
        }

        const bool enableSwRaster = m_visibility && RHII.GetCaps().atomicInt64 && !SceneUsesWebProfile();
        UpdateClusterSwPassInfos(enableSwRaster, m_swRasterPassInfo, m_swResolvePassInfo, "DepthLatePass");

        const bool enableMeshShaders = m_visibility && RHII.GetCaps().meshShaders && !SceneUsesWebProfile();
        UpdateClusterMeshPassInfos(enableMeshShaders, visibility, openpbrActive, m_clusterMeshPassInfo, m_clusterMeshPassInfoDS, "DepthLatePass");

        m_masks.Rebuild();
    }

    void DepthLatePass::Update()
    {
        Scene &scene = *GetActiveScene();
        m_masks.Update(scene);
        uint32_t frame = RHII.GetFrameIndex();

        uint64_t geoVersion = scene.GetGeometryVersion();
        if (geoVersion != m_lastGeometryVersion)
        {
            m_lastGeometryVersion = geoVersion;

            for (uint32_t i = 0; i < RHII.GetSwapchainImageCount(); i++)
            {
                for (PassInfo *passInfo : {m_passInfo.get(), m_passInfoDS.get(), m_clusterPullPassInfo.get(), m_clusterPullPassInfoDS.get()})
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

            UpdateClusterMeshSet1(scene, RHII.GetSwapchainImageCount(), m_clusterMeshPassInfo, m_clusterMeshPassInfoDS);
        }

        if (scene.GetMeshCount() > 0)
        {
            for (PassInfo *passInfo : {m_passInfo.get(), m_passInfoDS.get(), m_clusterPullPassInfo.get(), m_clusterPullPassInfoDS.get()})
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

                setUniforms->Update();
            }

            UpdateClusterMeshSet0(scene, frame, true, true, m_clusterMeshPassInfo, m_clusterMeshPassInfoDS);
        }
    }

    void DepthLatePass::UpdateDescriptorSets()
    {
        m_lastGeometryVersion = ~0ull;
    }

    void DepthLatePass::DeclareInputs(RGBuilder &builder)
    {
        if (Scene *scene = GetActiveScene())
        {
            builder.ReadBuffer(scene->GetOccCountersB(RHII.GetFrameIndex()));
            builder.ReadBuffer(scene->GetOpenPBRSkinningBuffer(RHII.GetFrameIndex()));
        }
    }

    void DepthLatePass::ExecutePass(CommandBuffer *cmd)
    {
        PE_ERROR_IF(m_scene == nullptr, "Scene was not set");

        if (m_scene->GetMeshCount() == 0)
        {
            m_scene = nullptr;
            return; // set A already cleared the depth in DepthPass@200; nothing to add
        }

        const PushConstants_DepthPass pushConstants = MakeDepthPassConstants(*m_scene, *m_depthStencil);

        uint32_t frame = RHII.GetFrameIndex();
        const bool clusterVis = SceneUsesClusterVisBuffer();
        const bool streamingActive = m_scene->IsClusterStreamingActive();
        const bool drawClusterHw = clusterVis && m_scene->HasClusterGeometry();
        const bool useClusterMeshShaders = drawClusterHw &&
                                           (m_scene->HasClusterMeshlets() || streamingActive) &&
                                           m_visibility &&
                                           RHII.GetCaps().meshShaders &&
                                           Settings::Get<SceneSettings>().cluster_mesh_shaders &&
                                           m_clusterMeshPassInfo &&
                                           m_clusterMeshPassInfo->pMeshShader &&
                                           m_clusterMeshPassInfoDS &&
                                           m_clusterMeshPassInfoDS->pMeshShader;
        const uint32_t clusterCap = m_scene->GetIndirectCapacity();
        const uint32_t meshMaxDraws = m_scene->GetMeshIndirectCapacity();
        const uint32_t opaqueMaxDraws = clusterVis ? meshMaxDraws : clusterCap;
        Buffer *countersB = m_scene->GetOccCountersB(frame);

        m_masks.Prepare(cmd, *m_scene);
        cmd->BeginPass(static_cast<uint32_t>(m_attachments.size()), m_attachments.data(), "DepthLatePass");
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

        // set B (newly-disoccluded), single-sided
        cmd->DrawIndexedIndirectCount(m_scene->GetOccOpaqueSSB(frame), 0, countersB, 0 * sizeof(uint32_t), opaqueMaxDraws);
        cmd->DrawIndexedIndirectCount(m_scene->GetOccAlphaCutSSB(frame), 0, countersB, 1 * sizeof(uint32_t), meshMaxDraws);
        if (drawClusterHw && !useClusterMeshShaders)
        {
            if (useClusterPull)
            {
                cmd->BindPipeline(*m_clusterPullPassInfo);
                m_scene->BindDrawIdBuffer(cmd);
                cmd->SetConstants(pushConstants);
                cmd->PushConstants();
            }
            cmd->DrawIndexedIndirectCount(m_scene->GetOccClusterHwSSB(frame), 0, countersB, 10 * sizeof(uint32_t), clusterCap);
        }

        cmd->BindPipeline(*m_passInfoDS);
        if (useClusterPull)
        {
            cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetPositionsOffset());
            m_scene->BindDrawIdBuffer(cmd);
            cmd->SetConstants(pushConstants);
            cmd->PushConstants();
        }
        // set B, double-sided
        cmd->DrawIndexedIndirectCount(m_scene->GetOccOpaqueDSB(frame), 0, countersB, 5 * sizeof(uint32_t), opaqueMaxDraws);
        cmd->DrawIndexedIndirectCount(m_scene->GetOccAlphaCutDSB(frame), 0, countersB, 6 * sizeof(uint32_t), meshMaxDraws);
        if (drawClusterHw && !useClusterMeshShaders)
        {
            if (useClusterPull)
            {
                cmd->BindPipeline(*m_clusterPullPassInfoDS);
                m_scene->BindDrawIdBuffer(cmd);
                cmd->SetConstants(pushConstants);
                cmd->PushConstants();
            }
            cmd->DrawIndexedIndirectCount(m_scene->GetOccClusterHwDSB(frame), 0, countersB, 11 * sizeof(uint32_t), clusterCap);
        }

        m_masks.Draw(cmd, *m_scene, m_scene->GetOccAlphaCutSSB(frame), countersB, 1, meshMaxDraws, false);
        m_masks.Draw(cmd, *m_scene, m_scene->GetOccAlphaCutDSB(frame), countersB, 6, meshMaxDraws, true);
        if (useClusterMeshShaders)
        {
            const uint32_t meshClusterCap = clusterCap | (streamingActive ? 0x80000000u : 0u);
            DrawClusterMeshBucket(cmd, *m_clusterMeshPassInfo, pushConstants, *m_depthStencil, countersB, 10u, 12u, meshClusterCap, m_scene->GetPositionsOffset());
            DrawClusterMeshBucket(cmd, *m_clusterMeshPassInfoDS, pushConstants, *m_depthStencil, countersB, 11u, 15u, meshClusterCap, m_scene->GetPositionsOffset());
        }
        cmd->EndPass();

        if (m_visibility && m_scene->IsClusterSwRasterActive())
        {
            m_scene->DispatchClusterSwRaster(cmd,
                                             m_swRasterPassInfo.get(),
                                             m_swResolvePassInfo.get(),
                                             m_depthStencil,
                                             m_visibility,
                                             m_scene->GetClusterSwQueueB(frame),
                                             false,
                                             0x01000000u);
        }

        m_scene = nullptr;
    }

    void DepthLatePass::Resize(uint32_t width, uint32_t height)
    {
        Init();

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

    void DepthLatePass::Destroy()
    {
        m_masks.Clear();
        m_lastGeometryVersion = ~0ull; // a re-initialized pass starts with empty descriptors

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
