#include "LinesPass.h"
#include "Render/SceneRenderTargets.h"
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
        m_passInfo->name = "Lines_pipeline";
        m_passInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Utilities/LinesVS.hlsl", .entryPoint = "mainVS", .stage = PE_SHADER_STAGE_VERTEX, .defines = std::vector<Define>{}});
        m_passInfo->pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Utilities/LinesPS.hlsl", .entryPoint = "mainPS", .stage = PE_SHADER_STAGE_FRAGMENT, .defines = std::vector<Define>{}});
        m_passInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        m_passInfo->topology = PE_TOPOLOGY_LINE_STRIP;
        m_passInfo->cullMode = PE_CULL_MODE_NONE;
        m_passInfo->colorBlendAttachments = {BlendState::Default};
        m_passInfo->colorFormats = {m_viewportRT->GetFormat()};
        m_passInfo->depthFormat = m_depthRT->GetFormat();
        m_passInfo->depthTestEnable = true;
        m_passInfo->depthWriteEnable = false;
        m_passInfo->Update();

        m_spriteOutlinePassInfo->name = "SpriteOutline_pipeline";
        m_spriteOutlinePassInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Utilities/SpriteOutlineVS.hlsl", .entryPoint = "mainVS", .stage = PE_SHADER_STAGE_VERTEX, .defines = std::vector<Define>{}});
        m_spriteOutlinePassInfo->pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Utilities/LinesPS.hlsl", .entryPoint = "mainPS", .stage = PE_SHADER_STAGE_FRAGMENT, .defines = std::vector<Define>{}});
        m_spriteOutlinePassInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        m_spriteOutlinePassInfo->topology = PE_TOPOLOGY_TRIANGLE_LIST;
        m_spriteOutlinePassInfo->cullMode = PE_CULL_MODE_NONE;
        m_spriteOutlinePassInfo->blendEnable = true;
        m_spriteOutlinePassInfo->colorBlendAttachments = {BlendState::Default};
        m_spriteOutlinePassInfo->colorFormats = {m_viewportRT->GetFormat()};
        m_spriteOutlinePassInfo->depthFormat = m_depthRT->GetFormat();
        m_spriteOutlinePassInfo->depthTestEnable = true;
        m_spriteOutlinePassInfo->depthWriteEnable = false;
        m_spriteOutlinePassInfo->depthBiasEnable = true;
        m_spriteOutlinePassInfo->depthBiasConstantFactor =
            Settings::Get<SceneSettings>().reverse_depth ? 1.0f : -1.0f;
        m_spriteOutlinePassInfo->Update();

        const auto initUnlitPass = [&](PassInfo &info, const char *name, const BlendState &blend)
        {
            info.name = name;
            info.pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Utilities/AdditiveVS.hlsl",
                                               .entryPoint = "mainVS",
                                               .stage = PE_SHADER_STAGE_VERTEX,
                                               .defines = std::vector<Define>{}});
            info.pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Utilities/AdditivePS.hlsl",
                                               .entryPoint = "mainPS",
                                               .stage = PE_SHADER_STAGE_FRAGMENT,
                                               .defines = std::vector<Define>{}});
            info.dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
            info.topology = PE_TOPOLOGY_TRIANGLE_LIST;
            info.cullMode = PE_CULL_MODE_NONE;
            info.blendEnable = true;
            info.colorBlendAttachments = {blend};
            info.colorFormats = {m_viewportRT->GetFormat()};
            info.depthFormat = m_depthRT->GetFormat();
            info.depthTestEnable = true;
            info.depthWriteEnable = false;
            info.depthCompareOp = Settings::Get<SceneSettings>().reverse_depth
                                      ? PE_COMPARE_OP_GREATER_OR_EQUAL
                                      : PE_COMPARE_OP_LESS_OR_EQUAL;
            info.Update();
        };
        initUnlitPass(*m_unlitAlphaPassInfo, "UnlitAlpha_pipeline", BlendState::Default);
        initUnlitPass(*m_additivePassInfo, "Additive_pipeline", BlendState::AdditiveAlpha);
        m_lastGeometryVersion = ~0ull;
    }

    void LinesPass::UpdateDescriptorSets()
    {
        m_lastGeometryVersion = ~0ull;
    }

    void LinesPass::Update()
    {
        Scene &scene = *GetActiveScene();
        const uint32_t frame = RHII.GetFrameIndex();
        if (scene.HasLinesMeshes())
        {
            const auto &sets = m_passInfo->GetDescriptors(frame);
            Descriptor *setUniforms = sets[0];
            setUniforms->SetBuffer(0, scene.GetUniforms(frame));
            setUniforms->Update();

            const auto &outlineSets = m_spriteOutlinePassInfo->GetDescriptors(frame);
            Descriptor *outlineUniforms = outlineSets[0];
            outlineUniforms->SetBuffer(0, scene.GetUniforms(frame));
            outlineUniforms->Update();
        }

        if (scene.HasAdditiveMeshes() || scene.HasUnlitAlphaMeshes())
        {
            const uint64_t geoVersion = scene.GetGeometryVersion();
            if (geoVersion != m_lastGeometryVersion)
            {
                m_lastGeometryVersion = geoVersion;
                for (uint32_t i = 0; i < RHII.GetSwapchainImageCount(); i++)
                {
                    for (PassInfo *info : {m_unlitAlphaPassInfo.get(), m_additivePassInfo.get()})
                    {
                        const auto &sets = info->GetDescriptors(i);
                        Descriptor *uniforms = sets[0];
                        uniforms->SetSampler(1, scene.GetDefaultSampler());
                        uniforms->Update();
                    }
                }
            }

            if (scene.HasUnlitAlphaMeshes())
            {
                const auto &sets = m_unlitAlphaPassInfo->GetDescriptors(frame);
                Descriptor *uniforms = sets[0];
                uniforms->SetBuffer(0, scene.GetUniforms(frame));
                uniforms->Update();
            }
            if (scene.HasAdditiveMeshes())
            {
                const auto &sets = m_additivePassInfo->GetDescriptors(frame);
                Descriptor *uniforms = sets[0];
                uniforms->SetBuffer(0, scene.GetUniforms(frame));
                uniforms->Update();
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
        cmd->BindIndexBuffer(scene->GetBuffer(), 0);

        if (scene->HasLinesMeshes())
        {
            cmd->BindPipeline(*m_passInfo);
            cmd->BindVertexBuffer(scene->GetBuffer(), scene->GetPositionsOffset());
            scene->BindDrawIdBuffer(cmd);

            for (uint32_t i = 0; i < scene->GetNodeCount(); i++)
            {
                NodeId *node = scene->GetNodeId(i);
                const NodeRuntime &rt = scene->GetNodeRuntime(node);
                if (rt.gpuPending || rt.gpuData.renderVisible == 0u)
                    continue;

                const auto &refs = scene->GetMeshRefs(node);
                if (refs.empty())
                    continue;

                for (int meshIdx : refs)
                {
                    if (meshIdx < 0)
                        continue;

                    const Mesh &mesh = scene->GetMesh(meshIdx);
                    if (mesh.renderType != RenderType::Lines || mesh.indexCount == 0)
                        continue;

                    vec3 emissive = mesh.materialInstance ? mesh.materialInstance->GetEmissiveFactor()
                                                          : (mesh.material ? mesh.material->emissiveFactor : vec3(1.f));
                    vec4 baseColor = mesh.materialInstance ? mesh.materialInstance->GetBaseColorFactor()
                                                           : (mesh.material ? mesh.material->baseColorFactor : vec4(1.f));
                    // Emissive is the line color when set (lit shading is meaningless for
                    // guide lines); base_color is the fallback.
                    constants.color = dot(emissive, emissive) > 0.f ? vec4(SceneColor(emissive), baseColor.a)
                                                                    : vec4(SceneColor(vec3(baseColor)), baseColor.a);
                    constants.meshDataOffset = static_cast<uint32_t>(rt.dataOffset);

                    cmd->SetConstants(constants);
                    cmd->PushConstants();
                    cmd->DrawIndexed(mesh.indexCount, 1, mesh.indexOffset, mesh.vertexOffset, 0);
                }
            }

            cmd->BindPipeline(*m_spriteOutlinePassInfo);
            cmd->BindVertexBuffer(scene->GetBuffer(), scene->GetPositionsOffset());
            scene->BindDrawIdBuffer(cmd);

            for (uint32_t i = 0; i < scene->GetNodeCount(); i++)
            {
                NodeId *node = scene->GetNodeId(i);
                const NodeRuntime &rt = scene->GetNodeRuntime(node);
                if (rt.gpuPending || rt.gpuData.renderVisible == 0u)
                    continue;

                for (int meshIdx : scene->GetMeshRefs(node))
                {
                    if (meshIdx < 0)
                        continue;

                    const Mesh &mesh = scene->GetMesh(meshIdx);
                    if (mesh.renderType != RenderType::SpriteOutline || mesh.indexCount == 0)
                        continue;

                    const vec3 emissive = mesh.materialInstance ? mesh.materialInstance->GetEmissiveFactor()
                                                                : mesh.material->emissiveFactor;
                    const vec4 baseColor = mesh.materialInstance ? mesh.materialInstance->GetBaseColorFactor()
                                                                 : mesh.material->baseColorFactor;
                    constants.color = vec4(SceneColor(emissive), baseColor.a);
                    constants.meshDataOffset = static_cast<uint32_t>(rt.dataOffset);

                    cmd->SetConstants(constants);
                    cmd->PushConstants();
                    cmd->DrawIndexed(mesh.indexCount, 1, mesh.indexOffset, mesh.positionsOffset, 0);
                }
            }
        }

        const auto drawUnlitBatch = [&](PassInfo &passInfo, RenderType targetType)
        {
            const uint32_t linearColor = SceneUsesLinearColor() ? 1u : 0u;
            const size_t imageViewCount = scene->GetImageViews().size();

            cmd->BindPipeline(passInfo);
            cmd->BindVertexBuffer(scene->GetBuffer(), scene->GetVerticesOffset());

            for (uint32_t i = 0; i < scene->GetNodeCount(); i++)
            {
                NodeId *node = scene->GetNodeId(i);
                const NodeRuntime &rt = scene->GetNodeRuntime(node);
                if (rt.gpuPending ||
                    rt.gpuData.renderVisible == 0u ||
                    rt.dataOffset == static_cast<size_t>(-1) ||
                    !scene->IsNodeHierarchyEnabled(node))
                {
                    continue;
                }

                const auto &refs = scene->GetMeshRefs(node);
                if (refs.empty())
                    continue;

                for (int meshIdx : refs)
                {
                    if (meshIdx < 0 || !scene->IsValidMeshIndex(meshIdx))
                        continue;

                    const Mesh &mesh = scene->GetMesh(meshIdx);
                    if (mesh.renderType != targetType || mesh.indexCount == 0)
                        continue;

                    const vec4 baseColor = mesh.materialInstance ? mesh.materialInstance->GetBaseColorFactor()
                                                                 : (mesh.material ? mesh.material->baseColorFactor : vec4(1.f));
                    const vec3 emissive = mesh.materialInstance ? mesh.materialInstance->GetEmissiveFactor()
                                                                : (mesh.material ? mesh.material->emissiveFactor : vec3(0.f));
                    const uint32_t texMask = mesh.materialInstance ? mesh.materialInstance->GetTextureMask()
                                                                   : (mesh.material ? mesh.material->textureMask : 0u);
                    const uint32_t baseIdx = scene->GetMeshRuntime(meshIdx).imageViewIndices[0];
                    const bool hasBaseColorTex = (texMask & TextureBit(TextureType::BaseColor)) != 0u &&
                                                 baseIdx < imageViewCount;

                    additiveConstants.baseColorFactor = baseColor;
                    additiveConstants.emissiveFactor = vec4(emissive, 0.f);
                    additiveConstants.meshDataOffset = static_cast<uint32_t>(rt.dataOffset);
                    additiveConstants.baseColorTexIdx = hasBaseColorTex ? baseIdx : ~0u;
                    additiveConstants.linearColor = linearColor;
                    additiveConstants.pad0 = 0u;

                    cmd->SetConstants(additiveConstants);
                    cmd->PushConstants();
                    cmd->DrawIndexed(mesh.indexCount, 1, mesh.indexOffset, mesh.vertexOffset, 0);
                }
            }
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
