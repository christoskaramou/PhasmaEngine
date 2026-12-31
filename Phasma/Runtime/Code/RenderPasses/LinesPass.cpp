#include "LinesPass.h"
#include "Render/SceneRenderTargets.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/Shader.h"
#include "Base/Settings.h"
#include "Render/SceneRendererHost.h"
#include "Scene/Material.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    namespace
    {
        // An instance overrides its material; a mesh with neither uses the fallback.
        vec4 BaseColorOf(const Mesh &mesh)
        {
            if (mesh.materialInstance)
                return mesh.materialInstance->GetBaseColorFactor();

            return mesh.material ? mesh.material->baseColorFactor : vec4(1.f);
        }

        vec3 EmissiveOf(const Mesh &mesh, const vec3 &fallback)
        {
            if (mesh.materialInstance)
                return mesh.materialInstance->GetEmissiveFactor();

            return mesh.material ? mesh.material->emissiveFactor : fallback;
        }

        uint32_t TextureMaskOf(const Mesh &mesh)
        {
            if (mesh.materialInstance)
                return mesh.materialInstance->GetTextureMask();

            return mesh.material ? mesh.material->textureMask : 0u;
        }

        void BindUniforms(PassInfo &info, uint32_t frame, Buffer *storage)
        {
            Descriptor *uniforms = info.GetDescriptors(frame)[0];
            uniforms->SetBuffer(0, storage);
            uniforms->Update();
        }
    } // namespace

    void LinesPass::Init()
    {
        if (!m_spriteOutlinePassInfo)
            m_spriteOutlinePassInfo = std::make_unique<PassInfo>();
        if (!m_unlitAlphaPassInfo)
            m_unlitAlphaPassInfo = std::make_unique<PassInfo>();
        if (!m_additivePassInfo)
            m_additivePassInfo = std::make_unique<PassInfo>();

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

    void LinesPass::UpdatePassInfo()
    {
        const bool reverseDepth = Settings::Get<SceneSettings>().reverse_depth;
        const std::string shaders = Path::RuntimeAssets + "Shaders/Utilities/";

        // Every pipeline here tests the scene depth without writing it.
        const auto configure = [&](PassInfo &info, const char *name, const char *vertex, const char *fragment, PeTopology topology)
        {
            info.name = name;
            info.pVertShader = Shader::Create({.sourcePath = shaders + vertex,
                                               .entryPoint = "mainVS",
                                               .stage = PE_SHADER_STAGE_VERTEX});
            info.pFragShader = Shader::Create({.sourcePath = shaders + fragment,
                                               .entryPoint = "mainPS",
                                               .stage = PE_SHADER_STAGE_FRAGMENT});
            info.dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
            info.topology = topology;
            info.cullMode = PE_CULL_MODE_NONE;
            info.colorBlendAttachments = {BlendState::Default};
            info.colorFormats = {m_viewportRT->GetFormat()};
            info.depthFormat = m_depthRT->GetFormat();
            info.depthTestEnable = true;
            info.depthWriteEnable = false;
        };

        configure(*m_passInfo, "Lines_pipeline", "LinesVS.hlsl", "LinesPS.hlsl", PE_TOPOLOGY_LINE_STRIP);
        m_passInfo->Update();

        PassInfo &outline = *m_spriteOutlinePassInfo;
        configure(outline, "SpriteOutline_pipeline", "SpriteOutlineVS.hlsl", "LinesPS.hlsl", PE_TOPOLOGY_TRIANGLE_LIST);
        outline.blendEnable = true;
        outline.depthBiasEnable = true;
        outline.depthBiasConstantFactor = reverseDepth ? 1.0f : -1.0f;
        outline.Update();

        const auto configureUnlit = [&](PassInfo &info, const char *name, const BlendState &blend)
        {
            configure(info, name, "AdditiveVS.hlsl", "AdditivePS.hlsl", PE_TOPOLOGY_TRIANGLE_LIST);
            info.blendEnable = true;
            info.colorBlendAttachments = {blend};
            info.depthCompareOp = reverseDepth ? PE_COMPARE_OP_GREATER_OR_EQUAL : PE_COMPARE_OP_LESS_OR_EQUAL;
            info.Update();
        };
        configureUnlit(*m_unlitAlphaPassInfo, "UnlitAlpha_pipeline", BlendState::Default);
        configureUnlit(*m_additivePassInfo, "Additive_pipeline", BlendState::AdditiveAlpha);
        m_lastGeometryVersion = ~0ull;
    }

    void LinesPass::UpdateDescriptorSets()
    {
        m_lastGeometryVersion = ~0ull;
    }

    void LinesPass::Update()
    {
        Scene &scene = *GetActiveScene();
        if (!scene.HasLinesMeshes() && !scene.HasAdditiveMeshes() && !scene.HasUnlitAlphaMeshes())
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        Buffer *storage = scene.GetUniforms(frame);
        if (!storage || storage->Size() < sizeof(mat4))
            return;

        if (scene.HasLinesMeshes())
        {
            BindUniforms(*m_passInfo, frame, storage);
            BindUniforms(*m_spriteOutlinePassInfo, frame, storage);
        }

        if (!scene.HasAdditiveMeshes() && !scene.HasUnlitAlphaMeshes())
            return;

        if (m_lastGeometryVersion != scene.GetGeometryVersion())
        {
            m_lastGeometryVersion = scene.GetGeometryVersion();
            for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
            {
                for (PassInfo *info : {m_unlitAlphaPassInfo.get(), m_additivePassInfo.get()})
                {
                    Descriptor *uniforms = info->GetDescriptors(i)[0];
                    uniforms->SetSampler(1, scene.GetDefaultSampler());
                    uniforms->Update();
                }
            }
        }

        if (scene.HasUnlitAlphaMeshes())
            BindUniforms(*m_unlitAlphaPassInfo, frame, storage);
        if (scene.HasAdditiveMeshes())
            BindUniforms(*m_additivePassInfo, frame, storage);
    }

    void LinesPass::GatherDraws(const Scene &scene, size_t lastMatrix)
    {
        m_draws.clear();
        for (uint32_t i = 0; i < scene.GetNodeCount(); i++)
        {
            const NodeId *node = scene.GetNodeId(i);
            const NodeRuntime &rt = scene.GetNodeRuntime(node);
            if (rt.gpuPending || !rt.hasUniformData || !rt.gpuData.renderVisible)
                continue;

            if (rt.dataOffset > lastMatrix || rt.dataOffset > UINT32_MAX - (sizeof(mat4) - 1))
                continue;

            for (int meshIdx : scene.GetMeshRefs(node))
            {
                if (!scene.IsValidMeshIndex(meshIdx))
                    continue;

                const Mesh &mesh = scene.GetMesh(meshIdx);
                if (!IsDrawnByLinesPass(mesh.renderType) || mesh.indexCount == 0)
                    continue;

                // Most nodes have no such mesh: only those that do pay for the walk up their parents.
                if (!scene.IsNodeHierarchyEnabled(node))
                    break;

                m_draws.push_back({mesh.renderType, meshIdx, static_cast<uint32_t>(rt.dataOffset)});
            }
        }
    }

    void LinesPass::ExecutePass(CommandBuffer *cmd)
    {
        PE_ERROR_IF(m_scene == nullptr, "Scene was not set");
        Scene *scene = m_scene;
        m_scene = nullptr;
        if (!scene->HasLinesMeshes() && !scene->HasAdditiveMeshes() && !scene->HasUnlitAlphaMeshes())
            return;

        Buffer *geometry = scene->GetBuffer();
        Buffer *storage = scene->GetUniforms(RHII.GetFrameIndex());
        if (!geometry || !storage || storage->Size() < sizeof(mat4))
            return;

        GatherDraws(*scene, storage->Size() - sizeof(mat4));
        const auto forEachMesh = [&](RenderType targetType, const auto &draw)
        {
            for (const MeshDraw &entry : m_draws)
            {
                if (entry.type == targetType)
                    draw(scene->GetMesh(entry.meshIndex), entry.meshIndex, entry.dataOffset);
            }
        };

        struct PushConstants_Lines
        {
            vec4 color;
            uint32_t meshDataOffset;
        } constants{};

        struct PushConstants_Additive
        {
            vec4 baseColorFactor;
            vec4 emissiveFactor;
            uint32_t meshDataOffset;
            uint32_t baseColorTexIdx;
            uint32_t linearColor;
            uint32_t pad0;
        } additiveConstants{};

        cmd->BeginDebugRegion("Lines");

        cmd->BeginPass(2, m_attachments.data(), "LinesPass");
        cmd->SetViewport(0.f, 0.f, m_viewportRT->GetWidth_f(), m_viewportRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_viewportRT->GetWidth(), m_viewportRT->GetHeight());
        cmd->BindIndexBuffer(geometry, 0);

        if (scene->HasLinesMeshes())
        {
            cmd->BindPipeline(*m_passInfo);
            cmd->BindVertexBuffer(geometry, scene->GetPositionsOffset());
            scene->BindDrawIdBuffer(cmd);

            const auto drawLine = [&](const Mesh &mesh, int, uint32_t offset)
            {
                const vec3 emissive = EmissiveOf(mesh, vec3(1.f));
                const vec4 baseColor = BaseColorOf(mesh);
                // Emissive is the line color when set (lit shading is meaningless for
                // guide lines); base_color is the fallback.
                constants.color = dot(emissive, emissive) > 0.f ? vec4(SceneColor(emissive), baseColor.a)
                                                                : vec4(SceneColor(vec3(baseColor)), baseColor.a);
                constants.meshDataOffset = offset;

                cmd->SetConstants(constants);
                cmd->PushConstants();
                cmd->DrawIndexed(mesh.indexCount, 1, mesh.indexOffset, mesh.positionsOffset, 0);
            };
            forEachMesh(RenderType::Lines, drawLine);

            cmd->BindPipeline(*m_spriteOutlinePassInfo);
            cmd->BindVertexBuffer(geometry, scene->GetPositionsOffset());
            scene->BindDrawIdBuffer(cmd);

            const auto drawOutline = [&](const Mesh &mesh, int, uint32_t offset)
            {
                const vec3 emissive = EmissiveOf(mesh, vec3(1.f));
                const vec4 baseColor = BaseColorOf(mesh);
                constants.color = vec4(SceneColor(emissive), baseColor.a);
                constants.meshDataOffset = offset;

                cmd->SetConstants(constants);
                cmd->PushConstants();
                cmd->DrawIndexed(mesh.indexCount, 1, mesh.indexOffset, mesh.positionsOffset, 0);
            };
            forEachMesh(RenderType::SpriteOutline, drawOutline);
        }

        const auto drawUnlitBatch = [&](PassInfo &passInfo, RenderType targetType)
        {
            const uint32_t linearColor = SceneUsesLinearColor() ? 1u : 0u;
            const size_t imageViewCount = scene->GetImageViews().size();

            cmd->BindPipeline(passInfo);
            cmd->BindVertexBuffer(geometry, scene->GetVerticesOffset());

            const auto drawUnlit = [&](const Mesh &mesh, int meshIdx, uint32_t offset)
            {
                const vec4 baseColor = BaseColorOf(mesh);
                const vec3 emissive = EmissiveOf(mesh, vec3(0.f));
                const uint32_t texMask = TextureMaskOf(mesh);
                const uint32_t baseIdx = scene->GetMeshRuntime(meshIdx).imageViewIndices[0];
                const bool hasBaseColorTex = (texMask & TextureBit(TextureType::BaseColor)) != 0u &&
                                             baseIdx < imageViewCount;

                additiveConstants.baseColorFactor = baseColor;
                additiveConstants.emissiveFactor = vec4(emissive, 0.f);
                additiveConstants.meshDataOffset = offset;
                additiveConstants.baseColorTexIdx = hasBaseColorTex ? baseIdx : ~0u;
                additiveConstants.linearColor = linearColor;
                additiveConstants.pad0 = 0u;

                cmd->SetConstants(additiveConstants);
                cmd->PushConstants();
                cmd->DrawIndexed(mesh.indexCount, 1, mesh.indexOffset, mesh.vertexOffset, 0);
            };
            forEachMesh(targetType, drawUnlit);
        };

        if (scene->HasUnlitAlphaMeshes())
            drawUnlitBatch(*m_unlitAlphaPassInfo, RenderType::UnlitAlpha);
        if (scene->HasAdditiveMeshes())
            drawUnlitBatch(*m_additivePassInfo, RenderType::Additive);

        cmd->EndPass();

        cmd->EndDebugRegion();
    }

    void LinesPass::Resize(uint32_t width, uint32_t height)
    {
        Init();
        UpdateDescriptorSets();
    }

    void LinesPass::Destroy()
    {
        m_lastGeometryVersion = ~0ull;
    }
} // namespace pe
