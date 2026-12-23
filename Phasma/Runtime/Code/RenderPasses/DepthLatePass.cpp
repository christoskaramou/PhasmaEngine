#include "DepthLatePass.h"
#include "DepthPass.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "Render/SceneRendererHost.h"
#include "Render/SceneRenderTargets.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    void DepthLatePass::Init()
    {
        SceneRendererHost &host = RequireActiveSceneRendererHost();
        m_depthStencil = host.GetDepthStencilTarget("depthStencil");
        m_visibility = SceneUsesVisibilityBuffer() ? host.GetRenderTarget("visibility") : nullptr;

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

        m_raster.Init(m_passInfo);
    }

    void DepthLatePass::UpdatePassInfo()
    {
        m_raster.Rebuild("DepthLatePass", m_visibility != nullptr, SceneUsesOpenPBR());
        m_masks.Rebuild();
    }

    void DepthLatePass::Update()
    {
        Scene &scene = *GetActiveScene();
        m_masks.Update(scene);
        m_raster.UpdateDescriptors(scene, GetMeshDrawLists(scene, MeshDrawSet::NewlyVisible));
    }

    void DepthLatePass::UpdateDescriptorSets()
    {
        m_raster.InvalidateDescriptors();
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
            return; // DepthPass already cleared the depth; nothing to add
        }

        const PushConstants_DepthPass constants = MakeDepthPassConstants(*m_scene, *m_depthStencil);
        const MeshDrawLists lists = GetMeshDrawLists(*m_scene, MeshDrawSet::NewlyVisible);

        m_masks.Prepare(cmd, *m_scene);

        cmd->BeginPass(static_cast<uint32_t>(m_attachments.size()), m_attachments.data(), "DepthLatePass");
        m_raster.Draw(cmd, *m_scene, *m_depthStencil, constants, lists, m_masks, m_scene->m_useClusterMeshShaders);
        cmd->EndPass();

        m_raster.RasterSmallClusters(cmd, *m_scene, m_depthStencil, m_visibility, lists, true);
        m_scene = nullptr;
    }

    void DepthLatePass::Resize(uint32_t width, uint32_t height)
    {
        Init();

        if (!m_raster.IsBuiltFor(m_visibility != nullptr, SceneUsesOpenPBR()))
        {
            for (PassInfo *info : GetPassInfos())
                info->DestroyShaders();

            UpdatePassInfo();
        }

        UpdateDescriptorSets();
    }

    void DepthLatePass::Destroy()
    {
        m_masks.Clear();
        m_raster.Destroy();
    }

    std::vector<PassInfo *> DepthLatePass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> passInfos;
        m_raster.AppendTo(passInfos);
        m_masks.AppendPassInfos(passInfos);
        return passInfos;
    }
} // namespace pe
