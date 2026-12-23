#include "AabbsPass.h"
#include "Render/SceneRenderTargets.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/Shader.h"
#include "API/Vertex.h"
#include "Render/SceneRendererHost.h"
#include "RenderPasses/ShadowPass.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    static size_t CornerAlignment()
    {
        return std::max<size_t>(16, RHII.GetGpuLimits().minStorageBufferOffsetAlignment);
    }

    void AabbsPass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_viewportRT = rs->GetRenderTarget("viewport");
        m_depthRT = rs->GetDepthStencilTarget("depthStencil");
        m_scene = nullptr;

        m_attachments.resize(2);
        m_attachments[0] = {};
        m_attachments[0].image = m_viewportRT;
        m_attachments[0].loadOp = PE_LOAD_OP_LOAD;
        m_attachments[0].storeOp = PE_STORE_OP_STORE;
        m_attachments[1] = {};
        m_attachments[1].image = m_depthRT;
        m_attachments[1].loadOp = PE_LOAD_OP_LOAD;
        m_attachments[1].storeOp = PE_STORE_OP_STORE;
    }

    void AabbsPass::UpdatePassInfo()
    {
        m_passInfo->name = "AABBs_pipeline";
        m_passInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Utilities/AABBsVS.hlsl",
                                                  .entryPoint = "mainVS",
                                                  .stage = PE_SHADER_STAGE_VERTEX});
        m_passInfo->pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Utilities/AABBsPS.hlsl",
                                                  .entryPoint = "mainPS",
                                                  .stage = PE_SHADER_STAGE_FRAGMENT});
        m_passInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT,
                                     PE_DYNAMIC_STATE_SCISSOR,
                                     PE_DYNAMIC_STATE_LINE_WIDTH,
                                     PE_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
                                     PE_DYNAMIC_STATE_DEPTH_WRITE_ENABLE};
        const bool expandEdges = RHII.GetApi() == PE_GRAPHICS_API_DX12;
        m_passInfo->topology = expandEdges ? PE_TOPOLOGY_TRIANGLE_STRIP : PE_TOPOLOGY_LINE_LIST;
        if (expandEdges)
            m_passInfo->cullMode = PE_CULL_MODE_NONE;
        m_passInfo->colorBlendAttachments = {BlendState::Default};
        m_passInfo->colorFormats = {m_viewportRT->GetFormat()};
        m_passInfo->depthFormat = m_depthRT->GetFormat();
        m_passInfo->depthTestEnable = Settings::Get<SceneSettings>().aabbs_depth_aware;
        m_passInfo->depthWriteEnable = false;
        m_passInfo->Update();
    }

    void AabbsPass::Update()
    {
        Scene &scene = *GetActiveScene();
        if (scene.GetMeshCount() == 0)
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        Buffer *storage = scene.GetUniforms(frame);
        if (!storage)
            return;

        Descriptor *setUniforms = m_passInfo->GetDescriptors(frame)[0];
        setUniforms->SetBuffer(0, storage);
        Buffer *geometry = scene.GetBuffer();
        const size_t offset = scene.GetAabbVerticesOffset();
        if (!geometry || offset >= geometry->Size())
            return;

        const size_t base = offset - offset % CornerAlignment();
        setUniforms->SetBuffer(1, geometry, base, geometry->Size() - base);
        setUniforms->Update();
    }

    void AabbsPass::ExecutePass(CommandBuffer *cmd)
    {
        PE_ERROR_IF(m_scene == nullptr, "Scene was not set");
        if (m_scene->GetMeshCount() == 0)
            return;

        Buffer *geometry = m_scene->GetBuffer();
        Buffer *storage = m_scene->GetUniforms(RHII.GetFrameIndex());
        const size_t verticesOffset = m_scene->GetAabbVerticesOffset();
        if (!geometry || !storage || geometry->Size() <= verticesOffset)
            return;

        const size_t capacity = (geometry->Size() - verticesOffset) / sizeof(AabbVertex);
        const size_t vertexCount = std::min(capacity, m_scene->GetAabbVertexStore().size());
        if (vertexCount < 8 || storage->Size() < sizeof(mat4))
            return;

        const size_t lastMatrix = storage->Size() - sizeof(mat4);
        auto &gSettings = Settings::Get<SceneSettings>();
        const bool expandEdges = RHII.GetApi() == PE_GRAPHICS_API_DX12;
        const float width = 1.f + gSettings.render_scale * gSettings.render_scale;

        struct PushConstants_AABB
        {
            vec2 extent;
            float width;
            uint32_t padding;
            uvec4 boxes[7];
        } constants{};
        static_assert(sizeof(constants) == 128);

        constants.extent = vec2(m_viewportRT->GetWidth_f(), m_viewportRT->GetHeight_f());
        constants.width = width;

        // Backends without dynamic depth testing bake this toggle into the pipeline.
        const bool depthAware = gSettings.aabbs_depth_aware;
        if (m_passInfo->depthTestEnable != depthAware && !RHII.GetCaps().extendedDynamicState)
        {
            CommandBuffer::RetirePipelines(*m_passInfo);
            m_passInfo->depthTestEnable = depthAware;
            static_cast<Hashable &>(*m_passInfo).UpdateHash();
        }

        cmd->BeginDebugRegion("Aabbs");

        cmd->BufferBarrier({.buffer = geometry,
                            .stageMask = PE_STAGE_VERTEX_SHADER,
                            .accessMask = PE_ACCESS_SHADER_STORAGE_READ,
                            .offset = verticesOffset,
                            .size = vertexCount * sizeof(AabbVertex)});

        cmd->BeginPass(2, m_attachments.data(), "AabbsPass");
        cmd->SetViewport(0.f, 0.f, m_viewportRT->GetWidth_f(), m_viewportRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_viewportRT->GetWidth(), m_viewportRT->GetHeight());
        if (!expandEdges)
            cmd->SetLineWidth(width);
        cmd->SetDepthTestEnable(depthAware);
        cmd->SetDepthWriteEnable(false);
        cmd->BindPipeline(*m_passInfo);
        if (!expandEdges)
            cmd->BindIndexBuffer(geometry, m_scene->GetAabbIndicesOffset());

        const size_t firstCorner = verticesOffset % CornerAlignment();
        uint32_t count = 0;
        auto flush = [&]()
        {
            cmd->SetConstants(constants);
            cmd->PushConstants();

            if (expandEdges)
                cmd->Draw(4, 12 * count, 0, 0);
            else
                cmd->DrawIndexed(24, count, 0, 0, 0);

            count = 0;
        };

        for (uint32_t i = 0; i < m_scene->GetNodeCount(); i++)
        {
            NodeId *node = m_scene->GetNodeId(i);
            const NodeRuntime &rt = m_scene->GetNodeRuntime(node);
            if (rt.gpuPending || !rt.hasUniformData || !rt.gpuData.renderVisible)
                continue;

            if (rt.dataOffset > lastMatrix || rt.dataOffset > UINT32_MAX - (sizeof(mat4) - 1))
                continue;

            if (!m_scene->IsNodeHierarchyEnabled(node))
                continue;

            for (int meshIdx : m_scene->GetMeshRefs(node))
            {
                if (!m_scene->IsValidMeshIndex(meshIdx))
                    continue;

                const Mesh &mesh = m_scene->GetMesh(meshIdx);
                if (!mesh.indexCount || mesh.aabbVertexOffset > vertexCount - 8 || mesh.aabbVertexOffset > INT32_MAX)
                    continue;

                const size_t offset = firstCorner + mesh.aabbVertexOffset * sizeof(AabbVertex);
                if (offset > UINT32_MAX - (8 * sizeof(AabbVertex) - 1))
                    continue;

                constants.boxes[count++] = uvec4(static_cast<uint32_t>(rt.dataOffset),
                                                 SceneColorPacked(mesh.aabbColor),
                                                 static_cast<uint32_t>(offset),
                                                 0);

                if (count == std::size(constants.boxes))
                    flush();
            }
        }

        if (count)
            flush();

        cmd->EndPass();

        cmd->EndDebugRegion();

        m_scene = nullptr;
    }

    void AabbsPass::Resize(uint32_t width, uint32_t height)
    {
        Init();
        UpdateDescriptorSets();
    }

    void AabbsPass::Destroy()
    {
    }
} // namespace pe
