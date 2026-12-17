#include "GbufferPass.h"
#include "DepthPass.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Sampler.h"
#include "API/Shader.h"
#include "Camera/Camera.h"
#include "Project/ProjectSelection.h"
#include "Scene/HingeField.h"
#include "Scene/PassInfoAsset.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Render/SceneRendererHost.h"
#include "Render/SceneRenderTargets.h"

namespace pe
{
    namespace
    {
        // Matches Shaders/Field/HingeGBufferVS.hlsl.
        struct PushConstants_HingeField
        {
            vec2 projJitter;
            vec2 prevProjJitter;
            float time;
            float prevTime;
            uint32_t generation;
            uint32_t base;
            float eye[3]; // not vec3: that is 16 bytes here (aligned GLM types), and the shader packs farLod right after
            uint32_t farLod;
            float nearDistance;
        };
        static_assert(offsetof(PushConstants_HingeField, farLod) == 44 && offsetof(PushConstants_HingeField, nearDistance) == 48);

        void ApplyGBufferSurface(PassInfo &pi, const PassVariant &surface, bool writeVelocity, bool visibilityAttachment,
                                 bool writeVisibility, bool openpbrActive = false)
        {
            pi.Apply(surface);

#if !defined(PE_WEB)
            // Apply already loads the velocity variant. A TAA-enabled startup scene never
            // selects the other layout, but the browser can disable TAA or lose its module.
            static const bool bakeWeb = SceneUsesWebProfile() && ReadRuntimeBakeWebShaders();
            if (bakeWeb && writeVelocity && !surface.fragmentShader.empty() && pi.pFragShader)
            {
                Shader *shader = Shader::Create({.sourcePath = Path::ResolveAsset(surface.fragmentShader),
                                                 .entryPoint = "mainPS",
                                                 .stage = PE_SHADER_STAGE_FRAGMENT,
                                                 .defines = {{"GBUFFER_NO_VELOCITY", "1"}}});
                Shader::Destroy(shader);
            }
#endif

            const bool visibilityVariant = visibilityAttachment && writeVisibility;
            const bool deformationVariant = openpbrActive && visibilityAttachment && !writeVisibility;
            if (deformationVariant && !surface.vertexShader.empty() && pi.pVertShader)
            {
                ShaderDesc desc{};
                desc.sourcePath = Path::ResolveAsset(surface.vertexShader);
                desc.entryPoint = "mainVS";
                desc.stage = PE_SHADER_STAGE_VERTEX;
                desc.defines.push_back({"PE_DEFORMED_VERTEX", "1"});

                Shader *oldVert = pi.pVertShader;
                pi.pVertShader = Shader::Create(desc);
                Shader::Destroy(oldVert);
            }

            if ((!writeVelocity || visibilityVariant || deformationVariant) &&
                !surface.fragmentShader.empty() && pi.pFragShader)
            {
                ShaderDesc desc{};
                desc.sourcePath = Path::ResolveAsset(surface.fragmentShader);
                desc.entryPoint = "mainPS";
                desc.stage = PE_SHADER_STAGE_FRAGMENT;

                if (!writeVelocity)
                    desc.defines.push_back({"GBUFFER_NO_VELOCITY", "1"});
                if (visibilityVariant)
                    desc.defines.push_back({"GBUFFER_VISIBILITY", "1"});
                if (deformationVariant)
                    desc.defines.push_back({"GBUFFER_GENERATED_MASK", "1"});

                Shader *oldFrag = pi.pFragShader;
                pi.pFragShader = Shader::Create(desc);
                Shader::Destroy(oldFrag);
            }

            // SRM alpha is transmission, not opacity. Blending with it leaves the background material
            // on alpha-blended surfaces, including zero AO and roughness over sky.
            if (pi.blendEnable && pi.colorBlendAttachments.size() > 2)
                pi.colorBlendAttachments[2].blendEnable = false;

            // .pass lists 6 color blends: n,a,srm,velocity,emissive,transparency → drop velocity.
            if (!writeVelocity && pi.colorBlendAttachments.size() >= 6)
                pi.colorBlendAttachments.erase(pi.colorBlendAttachments.begin() + 3);

            // Standard meshes preserve the prepass payload; terrain and voxels clear it where they win depth.
            if (visibilityAttachment)
                pi.colorBlendAttachments.push_back(VisibilityBlendState(writeVisibility));
        }

        void BuildGBufferAttachments(std::vector<Attachment> &attachments,
                                     Image *normal,
                                     Image *albedo,
                                     Image *srm,
                                     Image *velocity,
                                     Image *emissive,
                                     Image *transparency,
                                     Image *depth,
                                     Image *visibility,
                                     PeLoadOp colorLoadOp)
        {
            attachments.clear();
            auto pushColor = [&](Image *img)
            {
                Attachment a{};
                a.image = img;
                a.loadOp = colorLoadOp;
                a.storeOp = PE_STORE_OP_STORE;
                attachments.push_back(a);
            };
            pushColor(normal);
            pushColor(albedo);
            pushColor(srm);
            if (velocity)
                pushColor(velocity);
            pushColor(emissive);
            pushColor(transparency);

            if (visibility)
            {
                Attachment a{};
                a.image = visibility;
                a.loadOp = PE_LOAD_OP_LOAD; // the depth prepass wrote the payload
                a.storeOp = PE_STORE_OP_STORE;
                attachments.push_back(a);
            }

            Attachment depthAtt{};
            depthAtt.image = depth;
            depthAtt.loadOp = PE_LOAD_OP_LOAD;
            depthAtt.storeOp = PE_STORE_OP_STORE;
            attachments.push_back(depthAtt);
        }

        std::vector<::PeFormat> BuildGBufferColorFormats(Image *normal,
                                                         Image *albedo,
                                                         Image *srm,
                                                         Image *velocity,
                                                         Image *emissive,
                                                         Image *transparency,
                                                         Image *visibility)
        {
            std::vector<::PeFormat> formats{normal->GetFormat(), albedo->GetFormat(), srm->GetFormat()};
            if (velocity)
                formats.push_back(velocity->GetFormat());
            formats.push_back(emissive->GetFormat());
            formats.push_back(transparency->GetFormat());
            if (visibility)
                formats.push_back(visibility->GetFormat());
            return formats;
        }
    } // namespace

    void GbufferOpaquePass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_srmRT = rs->GetRenderTarget("srm"); // Specular Roughness Metallic
        m_normalRT = rs->GetRenderTarget("normal");
        m_albedoRT = rs->GetRenderTarget("albedo");
        m_velocityRT = rs->GetRenderTarget("velocity");
        m_emissiveRT = rs->GetRenderTarget("emissive");
        m_viewportRT = rs->GetRenderTarget("viewport");
        m_transparencyRT = rs->GetRenderTarget("transparency");
        m_depthStencilRT = rs->GetDepthStencilTarget("depthStencil");
        m_visibilityRT = SceneUsesVisibilityBuffer() ? rs->GetRenderTarget("visibility") : nullptr;

        BuildGBufferAttachments(m_attachments,
                                m_normalRT,
                                m_albedoRT,
                                m_srmRT,
                                m_velocityRT,
                                m_emissiveRT,
                                m_transparencyRT,
                                m_depthStencilRT,
                                m_visibilityRT,
                                PE_LOAD_OP_CLEAR);

        if (!m_passInfoDS)
            m_passInfoDS = std::make_shared<PassInfo>();
        if (!m_voxelPassInfo)
            m_voxelPassInfo = std::make_shared<PassInfo>();
        if (!m_terrainPassInfo)
            m_terrainPassInfo = std::make_shared<PassInfo>();
        if (!m_hingePassInfo)
            m_hingePassInfo = std::make_shared<PassInfo>();
        m_lastVoxelAtlasView = nullptr;
        m_lastTerrainSplatView = nullptr;
        m_scene = nullptr;
    }

    void GbufferOpaquePass::UpdatePassInfo()
    {
        if (!m_passAsset)
            m_passAsset = ResourceManager::Get().Load<PassInfoAsset>(Path::RuntimeAssets + "PassInfo/standard_pbr.pass");

        const bool writeVelocity = m_velocityRT != nullptr;
        m_openpbrActive = SceneUsesOpenPBR();
        std::vector<::PeFormat> colorformats = BuildGBufferColorFormats(
            m_normalRT, m_albedoRT, m_srmRT, m_velocityRT, m_emissiveRT, m_transparencyRT, m_visibilityRT);

        ::PeFormat depthFormat = RHII.GetDepthFormat();

        const PassVariant *surface = m_passAsset->GetVariant("surface");
        PE_ERROR_IF(!surface, "standard_pbr.pass missing 'surface' variant");

        m_passInfo->name = "gbuffer_opaque_pipeline";
        ApplyGBufferSurface(*m_passInfo, *surface, writeVelocity, m_visibilityRT != nullptr, false, m_openpbrActive);
        m_passInfo->colorFormats = colorformats;
        m_passInfo->depthFormat = depthFormat;
        m_passInfo->Update();

        Shader *oldDSVert = m_passInfoDS->pVertShader;
        Shader *oldDSFrag = m_passInfoDS->pFragShader;
        m_passInfoDS->name = "gbuffer_opaque_ds_pipeline";
        try
        {
            ApplyGBufferSurface(*m_passInfoDS, *surface, writeVelocity, m_visibilityRT != nullptr, false, m_openpbrActive);
            m_passInfoDS->cullMode = PE_CULL_MODE_NONE;
            m_passInfoDS->colorFormats = colorformats;
            m_passInfoDS->depthFormat = depthFormat;
            m_passInfoDS->Update();
        }
        catch (...)
        {
            if (m_passInfoDS->pVertShader != oldDSVert)
                Shader::Destroy(m_passInfoDS->pVertShader);
            if (m_passInfoDS->pFragShader != oldDSFrag)
                Shader::Destroy(m_passInfoDS->pFragShader);
            m_passInfoDS->pVertShader = oldDSVert;
            m_passInfoDS->pFragShader = oldDSFrag;
            throw;
        }

        // Subsystem GBuffer pipelines (voxel, terrain): each reuses the stock GBufferVS and swaps only
        // the pixel shader. On any failure the old shaders are restored and it PE_WARNs — that
        // subsystem's bucket is simply not drawn, rather than taking down the whole opaque pass.
        auto buildSubsystemPipeline = [&](std::shared_ptr<PassInfo> &pi, ResourceHandle<PassInfoAsset> &asset,
                                          const char *passinfoPath, const char *pipelineName)
        {
            Shader *oldVert = pi->pVertShader;
            Shader *oldFrag = pi->pFragShader;
            auto restore = [&]()
            {
                if (pi->pVertShader != oldVert)
                    Shader::Destroy(pi->pVertShader);
                if (pi->pFragShader != oldFrag)
                    Shader::Destroy(pi->pFragShader);
                pi->pVertShader = oldVert;
                pi->pFragShader = oldFrag;
            };
            try
            {
                if (!asset)
                    asset = ResourceManager::Get().Load<PassInfoAsset>(Path::RuntimeAssets + passinfoPath);
                const PassVariant *surf = asset ? asset->GetVariant("surface") : nullptr;
                if (!surf)
                {
                    PE_WARN("%s missing 'surface' variant", passinfoPath);
                    return;
                }
                pi->name = pipelineName;
                ApplyGBufferSurface(*pi, *surf, writeVelocity, m_visibilityRT != nullptr, true);
                pi->colorFormats = colorformats;
                pi->depthFormat = depthFormat;
                pi->Update();
            }
            catch (const std::exception &e)
            {
                restore();
                PE_WARN("GbufferOpaquePass %s update failed: %s", pipelineName, e.what());
            }
            catch (...)
            {
                restore();
                PE_WARN("GbufferOpaquePass %s update failed", pipelineName);
            }
        };

        buildSubsystemPipeline(m_voxelPassInfo, m_voxelPassAsset, "Shaders/Voxel/voxel_gbuffer.passinfo",
                               "gbuffer_voxel_pipeline");
        buildSubsystemPipeline(m_terrainPassInfo, m_terrainPassAsset, "Shaders/Terrain/terrain_gbuffer.passinfo",
                               "gbuffer_terrain_pipeline");
        buildSubsystemPipeline(m_hingePassInfo, m_hingePassAsset, "Shaders/Field/hinge_gbuffer.passinfo",
                               "gbuffer_hinge_pipeline");
    }

    void GbufferOpaquePass::Update()
    {
        Scene &scene = *GetActiveScene();
        uint32_t frame = RHII.GetFrameIndex();
        const bool voxelPipelineReady = m_voxelPassInfo && m_voxelPassInfo->pFragShader;

        auto updateVoxelAtlasDescriptors = [&](ImageView *atlasView)
        {
            if (!atlasView)
            {
                m_lastVoxelAtlasView = nullptr;
                return;
            }
            if (!voxelPipelineReady)
                return;

            for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
            {
                const auto &sets = m_voxelPassInfo->GetDescriptors(i);
                if (sets.size() <= 1)
                    continue;

                Descriptor *setAtlas = sets[1];
                setAtlas->SetSampler(0, scene.GetDefaultSampler());
                setAtlas->SetImageView(1, atlasView);
                setAtlas->Update();
            }

            m_lastVoxelAtlasView = atlasView;
        };

        const bool terrainPipelineReady = m_terrainPassInfo && m_terrainPassInfo->pFragShader;
        auto updateTerrainDescriptors = [&]()
        {
            if (!terrainPipelineReady || !scene.HasTerrain())
            {
                m_lastTerrainSplatView = nullptr;
                return;
            }

            if (!m_terrainSplatSampler)
            {
                SamplerDesc desc = scene.GetDefaultSampler()->GetDesc();
                desc.addressModeU = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                desc.addressModeV = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                m_terrainSplatSampler = Sampler::Create(desc, "TerrainSplat");
            }

            for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
            {
                const auto &sets = m_terrainPassInfo->GetDescriptors(i);
                if (sets.size() <= 1)
                    continue;

                Descriptor *setTex = sets[1];
                setTex->SetSampler(0, scene.GetDefaultSampler());
                setTex->SetSampler(10, m_terrainSplatSampler);
                setTex->SetImageView(1, scene.GetTerrainSplatView());
                for (int l = 0; l < 4; ++l)
                    setTex->SetImageView(2 + l, scene.GetTerrainLayerView(l));
                for (int l = 0; l < 4; ++l)
                    setTex->SetImageView(6 + l, scene.GetTerrainMaterialView(l));
                setTex->Update();
            }
            m_lastTerrainSplatView = scene.GetTerrainSplatView();
        };

        uint64_t geoVersion = scene.GetGeometryVersion();
        if (geoVersion != m_lastGeometryVersion)
        {
            m_lastGeometryVersion = geoVersion;

            // Update ALL frames' texture descriptors since buffers changed
            for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
            {
                for (PassInfo *passInfo : {m_passInfo.get(), m_passInfoDS.get()})
                {
                    if (!passInfo)
                        continue;

                    const auto &sets = passInfo->GetDescriptors(i);
                    Descriptor *setTextures = sets[1];
                    setTextures->SetBuffer(0, scene.GetMeshConstants());
                    setTextures->SetSampler(1, scene.GetDefaultSampler());
                    setTextures->SetBuffer(2, scene.GetMaterialTable());
                    setTextures->SetBuffer(3, scene.GetMaterialByteBuffer());
                    setTextures->Update();
                }
            }

            updateVoxelAtlasDescriptors(scene.GetVoxelAtlasView());
            updateTerrainDescriptors();
        }

        if (scene.HasArenaVoxels() && scene.GetVoxelAtlasView() != m_lastVoxelAtlasView)
            updateVoxelAtlasDescriptors(scene.GetVoxelAtlasView());
        if (scene.HasTerrain() && scene.GetTerrainSplatView() != m_lastTerrainSplatView)
            updateTerrainDescriptors();

        if (scene.GetMeshCount() > 0)
        {
            for (PassInfo *passInfo : {m_passInfo.get(), m_passInfoDS.get()})
            {
                if (!passInfo)
                    continue;

                const auto &sets = passInfo->GetDescriptors(frame);
                Descriptor *setUniforms = sets[0];
                setUniforms->SetBuffer(0, scene.GetUniforms(frame));
                setUniforms->SetBuffer(1, scene.GetMeshConstants());
                if (setUniforms->HasBinding(2))
                    setUniforms->SetBuffer(2, scene.GetIndirectAll());
                if (setUniforms->HasBinding(3))
                    setUniforms->SetBuffer(3, scene.GetOpenPBRSkinningBinding(frame));

                setUniforms->Update();
            }

            if (voxelPipelineReady)
            {
                const auto &sets = m_voxelPassInfo->GetDescriptors(frame);
                if (!sets.empty())
                {
                    Descriptor *setUniforms = sets[0];
                    setUniforms->SetBuffer(0, scene.GetUniforms(frame));
                    setUniforms->SetBuffer(1, scene.GetMeshConstants());
                    setUniforms->Update();
                }
            }

            if (terrainPipelineReady)
            {
                const auto &sets = m_terrainPassInfo->GetDescriptors(frame);
                if (!sets.empty())
                {
                    Descriptor *setUniforms = sets[0];
                    setUniforms->SetBuffer(0, scene.GetUniforms(frame));
                    setUniforms->SetBuffer(1, scene.GetMeshConstants());
                    setUniforms->Update();
                }
            }
        }
    }

    void GbufferOpaquePass::PassBarriers(CommandBuffer *cmd)
    {
    }

    void GbufferOpaquePass::DeclareInputs(RGBuilder &builder)
    {
        Scene *scene = GetActiveScene();
        if (!scene)
            return;
        // Voxels and terrain always draw from the frustum lists; meshes from A + B under occlusion.
        const uint32_t frame = RHII.GetFrameIndex();
        builder.ReadBuffer(scene->GetCullingCountersBuffer(frame));
        builder.ReadBuffer(scene->GetOpenPBRSkinningBuffer(frame));
        if (Settings::Get<SceneSettings>().occlusion_culling)
        {
            builder.ReadBuffer(scene->GetOccCountersA(frame));
            builder.ReadBuffer(scene->GetOccCountersB(frame));
        }
    }

    void GbufferOpaquePass::ExecutePass(CommandBuffer *cmd)
    {
        PE_ERROR_IF(m_scene == nullptr, "Scene was not set");

        Camera *camera = GetActiveScene()->GetActiveCamera();

        if (m_scene->GetMeshCount() == 0)
        {
            // Just clear the render targets
            ClearRenderTargets(cmd);
        }
        else
        {
            PushConstants_GBuffer pushConstants{};
            pushConstants.jointsCount = static_cast<uint32_t>(m_scene->GetMaxJointCount());
            pushConstants.projJitter = camera->GetProjJitter();
            pushConstants.prevProjJitter = camera->GetPrevProjJitter();
            pushConstants.passType = 0u;
            pushConstants.linearColor = SceneUsesLinearColor() ? 1u : 0u;

            uint32_t frame = RHII.GetFrameIndex();
            const uint32_t opaqueMaxDraws = SceneUsesClusterVisBuffer() ? m_scene->GetMeshIndirectCapacity()
                                                                        : m_scene->GetIndirectCapacity();
            const uint32_t meshMaxDraws = m_scene->GetMeshIndirectCapacity();

            // Two-phase Hi-Z: when occlusion culling is on, draw set A (CullPhase1@180) then set B
            // (CullPhase2@260). Their depth was written by DepthPass@200 (A) and DepthLatePass@270
            // (B), so the reverse-Z EQUAL test selects the nearest surface per pixel for both sets.
            // Occluded objects are in neither set, so they are never drawn. Otherwise draw the
            // frustum-culled set from CullingPass@50.
            const bool occlusion = Settings::Get<SceneSettings>().occlusion_culling;
            const bool hasArenaVoxels = m_scene->HasArenaVoxels();
            const bool hasVoxelAtlas = m_scene->GetVoxelAtlasView() != nullptr;
            const bool hasVoxelFrag = m_voxelPassInfo && m_voxelPassInfo->pFragShader;
            Buffer *voxelIndirect = m_scene->GetIndirectVoxels(frame);
            const bool hasVoxelIndirect = voxelIndirect != nullptr;
            const bool hasVoxelGeometry = m_scene->GetVoxelVertexBuffer() && m_scene->GetVoxelIndexBuffer();
            // WebGPU has no indirect count: the web profile draws voxels per section (Scene::DrawWebVoxels) and does
            // not draw terrain yet.
            const bool countedDraws = !SceneUsesWebProfile();
            const bool voxelDrawReady = hasArenaVoxels && hasVoxelAtlas && hasVoxelFrag && hasVoxelIndirect &&
                                        hasVoxelGeometry;

            cmd->BeginPass(static_cast<uint32_t>(m_attachments.size()), m_attachments.data(), "GbufferOpaquePass");
            cmd->SetViewport(0.f, 0.f, m_depthStencilRT->GetWidth_f(), m_depthStencilRT->GetHeight_f());
            cmd->SetScissor(0, 0, m_depthStencilRT->GetWidth(), m_depthStencilRT->GetHeight());

            cmd->BindPipeline(*m_passInfo);
            cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
            cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetVerticesOffset());
            m_scene->BindDrawIdBuffer(cmd);
            cmd->SetConstants(pushConstants);
            cmd->PushConstants();
            if (occlusion)
            {
                cmd->DrawIndexedIndirectCount(m_scene->GetOccOpaqueSSA(frame), 0, m_scene->GetOccCountersA(frame), 0 * sizeof(uint32_t), opaqueMaxDraws);
                cmd->DrawIndexedIndirectCount(m_scene->GetOccAlphaCutSSA(frame), 0, m_scene->GetOccCountersA(frame), 1 * sizeof(uint32_t), meshMaxDraws);
                cmd->DrawIndexedIndirectCount(m_scene->GetOccOpaqueSSB(frame), 0, m_scene->GetOccCountersB(frame), 0 * sizeof(uint32_t), opaqueMaxDraws);
                cmd->DrawIndexedIndirectCount(m_scene->GetOccAlphaCutSSB(frame), 0, m_scene->GetOccCountersB(frame), 1 * sizeof(uint32_t), meshMaxDraws);

                cmd->BindPipeline(*m_passInfoDS);
                cmd->DrawIndexedIndirectCount(m_scene->GetOccOpaqueDSA(frame), 0, m_scene->GetOccCountersA(frame), 5 * sizeof(uint32_t), opaqueMaxDraws);
                cmd->DrawIndexedIndirectCount(m_scene->GetOccAlphaCutDSA(frame), 0, m_scene->GetOccCountersA(frame), 6 * sizeof(uint32_t), meshMaxDraws);
                cmd->DrawIndexedIndirectCount(m_scene->GetOccOpaqueDSB(frame), 0, m_scene->GetOccCountersB(frame), 5 * sizeof(uint32_t), opaqueMaxDraws);
                cmd->DrawIndexedIndirectCount(m_scene->GetOccAlphaCutDSB(frame), 0, m_scene->GetOccCountersB(frame), 6 * sizeof(uint32_t), meshMaxDraws);
            }
            else
            {
                Buffer *counters = m_scene->GetCullingCountersBuffer(frame);
                m_scene->DrawBucket(cmd, m_scene->GetIndirectOpaqueSS(frame), counters, 0, opaqueMaxDraws);
                m_scene->DrawBucket(cmd, m_scene->GetIndirectAlphaCutSS(frame), counters, 1, meshMaxDraws);

                cmd->BindPipeline(*m_passInfoDS);
                m_scene->DrawBucket(cmd, m_scene->GetIndirectOpaqueDS(frame), counters, 5, opaqueMaxDraws);
                m_scene->DrawBucket(cmd, m_scene->GetIndirectAlphaCutDS(frame), counters, 6, meshMaxDraws);
            }

            if (voxelDrawReady)
            {
                cmd->BindPipeline(*m_voxelPassInfo);
                cmd->BindIndexBuffer(m_scene->GetVoxelIndexBuffer(), 0, PE_INDEX_TYPE_UINT16);
                cmd->BindVertexBuffer(m_scene->GetVoxelVertexBuffer(), 0);
                cmd->SetConstants(pushConstants);
                cmd->PushConstants();

                if (countedDraws)
                {
                    cmd->DrawIndexedIndirectCount(voxelIndirect,
                                                  0,
                                                  m_scene->GetCullingCountersBuffer(frame),
                                                  7 * sizeof(uint32_t),
                                                  meshMaxDraws);
                }
                else
                {
                    m_scene->DrawWebVoxels(cmd, m_scene->GetIndirectOpaqueSS(frame));
                }
            }

            // Terrain: standard geometry drawn with the dedicated triplanar-splat pipeline from its
            // own cull bucket (index 8). Drawn last so it depth-tests against the opaque scene.
            Buffer *terrainIndirect = m_scene->GetIndirectTerrain(frame);
            const bool terrainDrawReady = countedDraws && m_scene->HasTerrain() && m_terrainPassInfo &&
                                          m_terrainPassInfo->pFragShader && terrainIndirect != nullptr;
            if (terrainDrawReady)
            {
                cmd->BindPipeline(*m_terrainPassInfo);
                cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
                cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetVerticesOffset());
                pushConstants.terrainTexScale = m_scene->GetTerrainTexScale(); // metres per triplanar tile
                cmd->SetConstants(pushConstants);
                cmd->PushConstants();

                cmd->DrawIndexedIndirectCount(terrainIndirect,
                                              0,
                                              m_scene->GetCullingCountersBuffer(frame),
                                              8 * sizeof(uint32_t),
                                              meshMaxDraws);
            }

            HingeField *hinges = m_scene->GetHingeField();
            if (hinges && hinges->Ready() && m_hingePassInfo && m_hingePassInfo->pFragShader)
            {
                Descriptor *set = m_hingePassInfo->GetDescriptors(frame)[0];
                set->SetBuffer(0, m_scene->GetUniforms(frame));
                set->SetBuffer(1, hinges->GetBuffer());
                set->Update();

                PushConstants_HingeField hingeConstants{};
                hingeConstants.projJitter = camera->GetProjJitter();
                hingeConstants.prevProjJitter = camera->GetPrevProjJitter();
                hingeConstants.time = hinges->GetClock();
                hingeConstants.prevTime = hinges->GetPreviousClock();
                hingeConstants.generation = hinges->GetGeneration();
                const vec3 hingeEye = camera->GetPosition();
                hingeConstants.eye[0] = hingeEye.x;
                hingeConstants.eye[1] = hingeEye.y;
                hingeConstants.eye[2] = hingeEye.z;
                hingeConstants.nearDistance = hinges->GetNearDistance();

                cmd->BindPipeline(*m_hingePassInfo);
                const auto planes = HingeField::PlanesFromMatrix(camera->GetViewProjection());
                hinges->ForEachVisible(planes, camera->GetPosition(), [&](uint32_t first, uint32_t count, uint32_t vertices)
                                       {
                    hingeConstants.base = first;
                    hingeConstants.farLod = vertices == HingeField::kFarVertices ? 1u : 0u;
                    cmd->SetConstants(hingeConstants);
                    cmd->PushConstants();
                    cmd->Draw(vertices, count, 0, 0); });
            }

            cmd->EndPass();
        }

        m_scene = nullptr;
    }

    void GbufferOpaquePass::Resize(uint32_t width, uint32_t height)
    {
        Init();
        const std::vector<::PeFormat> colorFormats = BuildGBufferColorFormats(
            m_normalRT, m_albedoRT, m_srmRT, m_velocityRT, m_emissiveRT, m_transparencyRT, m_visibilityRT);
        if (m_passInfo &&
            m_passInfo->colorFormats == colorFormats &&
            m_passInfo->depthFormat == RHII.GetDepthFormat() &&
            m_openpbrActive == SceneUsesOpenPBR())
            return;

        for (PassInfo *pi : GetPassInfos())
        {
            if (pi)
                pi->DestroyShaders();
        }
        UpdatePassInfo();
        UpdateDescriptorSets();
    }

    void GbufferOpaquePass::ClearRenderTargets(CommandBuffer *cmd)
    {
        std::vector<Image *> colorTargets{m_normalRT, m_albedoRT, m_srmRT};
        if (m_velocityRT)
            colorTargets.push_back(m_velocityRT);
        colorTargets.push_back(m_emissiveRT);
        colorTargets.push_back(m_viewportRT);
        colorTargets.push_back(m_transparencyRT);
        cmd->ClearColors(colorTargets);
    }

    void GbufferOpaquePass::ClearDepthStencil(CommandBuffer *cmd)
    {
        cmd->ClearDepthStencils({m_depthStencilRT});
    }

    void GbufferOpaquePass::Destroy()
    {
        m_lastGeometryVersion = ~0ull; // a re-initialized pass starts with empty descriptors
        if (m_passInfoDS)
        {
            Shader::Destroy(m_passInfoDS->pVertShader);
            Shader::Destroy(m_passInfoDS->pFragShader);
            m_passInfoDS.reset();
        }

        if (m_voxelPassInfo)
        {
            Shader::Destroy(m_voxelPassInfo->pVertShader);
            Shader::Destroy(m_voxelPassInfo->pFragShader);
            m_voxelPassInfo.reset();
        }
        if (m_terrainPassInfo)
        {
            Shader::Destroy(m_terrainPassInfo->pVertShader);
            Shader::Destroy(m_terrainPassInfo->pFragShader);
            m_terrainPassInfo.reset();
        }

        if (m_terrainSplatSampler)
        {
            RHII.AddToDeletionQueue([sampler = m_terrainSplatSampler]() mutable
                                    { Sampler::Destroy(sampler); });
            m_terrainSplatSampler = nullptr;
        }

        if (m_hingePassInfo)
        {
            Shader::Destroy(m_hingePassInfo->pVertShader);
            Shader::Destroy(m_hingePassInfo->pFragShader);
            m_hingePassInfo.reset();
        }
        m_lastVoxelAtlasView = nullptr;
        m_lastTerrainSplatView = nullptr;
    }

    void GbufferTransparentPass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_weightedColor = rs->GetRenderTarget("weightedColor");
        m_weightedEmission = rs->GetRenderTarget("weightedEmission");
        m_srmRT = rs->GetRenderTarget("srm"); // Specular Roughness Metallic
        m_normalRT = rs->GetRenderTarget("normal");
        m_albedoRT = rs->GetRenderTarget("albedo");
        m_velocityRT = rs->GetRenderTarget("velocity");
        m_emissiveRT = rs->GetRenderTarget("emissive");
        m_viewportRT = rs->GetRenderTarget("viewport");
        m_transparencyRT = rs->GetRenderTarget("transparency");
        m_depthStencilRT = rs->GetDepthStencilTarget("depthStencil");

        BuildGBufferAttachments(m_attachments,
                                m_normalRT,
                                m_albedoRT,
                                m_srmRT,
                                m_velocityRT,
                                m_emissiveRT,
                                m_transparencyRT,
                                m_depthStencilRT,
                                nullptr,
                                PE_LOAD_OP_LOAD);

        if (!m_voxelPassInfo)
            m_voxelPassInfo = std::make_shared<PassInfo>();
        m_lastVoxelAtlasView = nullptr;
        m_scene = nullptr;
    }

    void GbufferTransparentPass::UpdatePassInfo()
    {
        if (!m_passAsset)
            m_passAsset = ResourceManager::Get().Load<PassInfoAsset>(Path::RuntimeAssets + "PassInfo/standard_pbr.pass");

        const bool writeVelocity = m_velocityRT != nullptr;
        std::vector<::PeFormat> colorformats = BuildGBufferColorFormats(
            m_normalRT, m_albedoRT, m_srmRT, m_velocityRT, m_emissiveRT, m_transparencyRT, nullptr);

        ::PeFormat depthFormat = RHII.GetDepthFormat();

        const PassVariant *transparent = m_passAsset->GetVariant("transparent");
        PE_ERROR_IF(!transparent, "standard_pbr.pass missing 'transparent' variant");

        m_passInfo->name = "gbuffer_transparent_pipeline";
        ApplyGBufferSurface(*m_passInfo, *transparent, writeVelocity, false, false);

        // Only this variant skips the forward pass's MaterialX meshes, so the opaque G-buffer shader stays unchanged.
        Shader *sharedVert = m_passInfo->pVertShader;
        m_passInfo->pVertShader = Shader::Create({.sourcePath = Path::ResolveAsset(transparent->vertexShader),
                                                  .entryPoint = "mainVS",
                                                  .stage = PE_SHADER_STAGE_VERTEX,
                                                  .defines = {Define{"GBUFFER_TRANSPARENT", "1"}}});
        Shader::Destroy(sharedVert);

        m_passInfo->colorFormats = colorformats;
        m_passInfo->depthFormat = depthFormat;
        if (Settings::Get<SceneSettings>().reverse_depth)
            m_passInfo->depthCompareOp = PE_COMPARE_OP_GREATER_OR_EQUAL;
        m_passInfo->Update();

        if (m_weightedColor && m_weightedEmission)
        {
            if (!m_weighted)
                m_weighted = std::make_shared<PassInfo>();

            auto &info = *m_weighted;
            info.name = "weighted_transparency";
            info.pVertShader = Shader::Create({.sourcePath = Path::ResolveAsset(transparent->vertexShader),
                                               .entryPoint = "mainVS",
                                               .stage = PE_SHADER_STAGE_VERTEX,
                                               .defines = {Define{"GBUFFER_TRANSPARENT", "1"}}});
            info.pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Gbuffer/WeightedBlend.hlsl",
                                               .entryPoint = "mainPS",
                                               .stage = PE_SHADER_STAGE_FRAGMENT});
            info.dynamicStates = m_passInfo->dynamicStates;
            info.depthFormat = depthFormat;
            info.depthCompareOp = m_passInfo->depthCompareOp;
            info.depthTestEnable = true;
            info.depthWriteEnable = false;
            info.cullMode = m_passInfo->cullMode;
            info.colorFormats = {m_weightedColor->GetFormat(), m_weightedEmission->GetFormat()};
            info.blendEnable = true;
            const BlendState sum(true, PE_BLEND_FACTOR_ONE, PE_BLEND_FACTOR_ONE, PE_BLEND_OP_ADD,
                                 PE_BLEND_FACTOR_ONE, PE_BLEND_FACTOR_ONE, PE_BLEND_OP_ADD, PE_COLOR_COMPONENT_RGBA);
            info.colorBlendAttachments = {sum, sum};
            info.Update();
        }
        else
        {
            m_weighted.reset();
        }

        // Voxel water pipeline: the transparent variant of voxel_gbuffer (blend on, transparency MRT).
        // depthCompareOp is left unset so it inherits the reverse-Z default (an explicit value here once
        // made opaque voxels invisible under reverse-Z — see voxel core-engine notes). Failure to build
        // (e.g. shader edit) is non-fatal: the standard transparent draw above still works.
        Shader *oldVoxelVert = m_voxelPassInfo->pVertShader;
        Shader *oldVoxelFrag = m_voxelPassInfo->pFragShader;
        auto restoreVoxelShaders = [&]()
        {
            if (m_voxelPassInfo->pVertShader != oldVoxelVert)
                Shader::Destroy(m_voxelPassInfo->pVertShader);
            if (m_voxelPassInfo->pFragShader != oldVoxelFrag)
                Shader::Destroy(m_voxelPassInfo->pFragShader);
            m_voxelPassInfo->pVertShader = oldVoxelVert;
            m_voxelPassInfo->pFragShader = oldVoxelFrag;
        };
        try
        {
            if (!m_voxelPassAsset)
                m_voxelPassAsset = ResourceManager::Get().Load<PassInfoAsset>(Path::RuntimeAssets + "Shaders/Voxel/voxel_gbuffer.passinfo");
            const PassVariant *voxelTransparent = m_voxelPassAsset ? m_voxelPassAsset->GetVariant("transparent") : nullptr;
            if (!voxelTransparent)
            {
                PE_WARN("voxel_gbuffer.passinfo missing 'transparent' variant");
            }
            else
            {
                m_voxelPassInfo->name = "gbuffer_voxel_transparent_pipeline";
                ApplyGBufferSurface(*m_voxelPassInfo, *voxelTransparent, writeVelocity, false, false);
                m_voxelPassInfo->colorFormats = colorformats;
                m_voxelPassInfo->depthFormat = depthFormat;
                m_voxelPassInfo->Update();
            }
        }
        catch (const std::exception &e)
        {
            restoreVoxelShaders();
            PE_WARN("GbufferTransparentPass voxel pipeline update failed: %s", e.what());
        }
        catch (...)
        {
            restoreVoxelShaders();
            PE_WARN("GbufferTransparentPass voxel pipeline update failed");
        }
    }

    void GbufferTransparentPass::Update()
    {
        Scene &scene = *GetActiveScene();
        // Lighting applies opacity. Only the unsplit multi-pane fallback needs preblended materials.
        const bool preblend = scene.HasMultiplePanes() && !m_weighted && !OrderedLayers(scene);
        auto &states = m_passInfo->colorBlendAttachments;
        if (states[1].blendEnable != preblend)
        {
            CommandBuffer::RetirePipelines(*m_passInfo);
            states[1].blendEnable = preblend;
            states[m_velocityRT ? 4 : 3].blendEnable = preblend;
            static_cast<Hashable &>(*m_passInfo).UpdateHash();
        }

        uint32_t frame = RHII.GetFrameIndex();
        const bool voxelPipelineReady = m_voxelPassInfo && m_voxelPassInfo->pFragShader;

        // set1 of the voxel water pipeline = sampler s0 + Texture2DArray atlas t1 (same as opaque voxel).
        auto updateVoxelAtlasDescriptors = [&](ImageView *atlasView)
        {
            if (!atlasView)
            {
                m_lastVoxelAtlasView = nullptr;
                return;
            }
            if (!voxelPipelineReady)
                return;

            for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
            {
                const auto &sets = m_voxelPassInfo->GetDescriptors(i);
                if (sets.size() <= 1)
                    continue;
                Descriptor *setAtlas = sets[1];
                setAtlas->SetSampler(0, scene.GetDefaultSampler());
                setAtlas->SetImageView(1, atlasView);
                setAtlas->Update();
            }
            m_lastVoxelAtlasView = atlasView;
        };

        uint64_t geoVersion = scene.GetGeometryVersion();
        if (geoVersion != m_lastGeometryVersion)
        {
            m_lastGeometryVersion = geoVersion;

            // Update ALL frames' texture descriptors since buffers changed
            for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
            {
                for (PassInfo *info : {m_passInfo.get(), m_weighted.get()})
                {
                    if (!info)
                        continue;

                    Descriptor *setTextures = info->GetDescriptors(i)[1];
                    setTextures->SetBuffer(0, scene.GetMeshConstants());
                    setTextures->SetSampler(1, scene.GetDefaultSampler());
                    setTextures->SetBuffer(2, scene.GetMaterialTable());
                    setTextures->SetBuffer(3, scene.GetMaterialByteBuffer());
                    setTextures->Update();
                }
            }

            updateVoxelAtlasDescriptors(scene.GetVoxelAtlasView());
        }

        if (scene.HasArenaVoxels() && scene.GetVoxelAtlasView() != m_lastVoxelAtlasView)
            updateVoxelAtlasDescriptors(scene.GetVoxelAtlasView());

        if (scene.GetMeshCount() > 0)
        {
            for (PassInfo *info : {m_passInfo.get(), m_weighted.get()})
            {
                if (!info)
                    continue;

                Descriptor *setUniforms = info->GetDescriptors(frame)[0];
                setUniforms->SetBuffer(0, scene.GetUniforms(frame));
                setUniforms->SetBuffer(1, scene.GetMeshConstants());
                setUniforms->Update();
            }

            if (voxelPipelineReady)
            {
                const auto &vsets = m_voxelPassInfo->GetDescriptors(frame);
                if (!vsets.empty())
                {
                    Descriptor *setVoxelUniforms = vsets[0];
                    setVoxelUniforms->SetBuffer(0, scene.GetUniforms(frame));
                    setVoxelUniforms->SetBuffer(1, scene.GetMeshConstants());
                    setVoxelUniforms->Update();
                }
            }
        }
    }

    void GbufferTransparentPass::PassBarriers(CommandBuffer *cmd)
    {
    }

    void GbufferTransparentPass::DeclareInputs(RGBuilder &builder)
    {
        if (Scene *scene = GetActiveScene())
            builder.ReadBuffer(scene->GetCullingCountersBuffer(RHII.GetFrameIndex()));
    }

    void GbufferTransparentPass::DrawWeighted(CommandBuffer *cmd, const PushConstants_GBuffer &constants)
    {
        Attachment attachments[3]{};
        attachments[0].image = m_weightedColor;
        attachments[1].image = m_weightedEmission;
        attachments[0].loadOp = PE_LOAD_OP_CLEAR;
        attachments[1].loadOp = PE_LOAD_OP_CLEAR;
        attachments[0].storeOp = PE_STORE_OP_STORE;
        attachments[1].storeOp = PE_STORE_OP_STORE;
        attachments[2] = m_attachments.back();

        cmd->BeginPass(3, attachments, "WeightedTransparency");
        cmd->SetViewport(0.f, 0.f, m_depthStencilRT->GetWidth_f(), m_depthStencilRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_depthStencilRT->GetWidth(), m_depthStencilRT->GetHeight());
        cmd->BindPipeline(*m_weighted);
        cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
        cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetVerticesOffset());
        m_scene->BindDrawIdBuffer(cmd);
        cmd->SetConstants(constants);
        cmd->PushConstants();
        const uint32_t frame = RHII.GetFrameIndex();
        m_scene->DrawBucket(cmd, m_scene->GetIndirectAlphaBlend(frame),
                            m_scene->GetCullingCountersBuffer(frame), 2, m_scene->GetMeshCount());
        cmd->EndPass();

        for (Image *image : {m_weightedColor, m_weightedEmission})
        {
            cmd->ImageBarrier({.image = image,
                               .layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               .stageFlags = PE_STAGE_FRAGMENT_SHADER,
                               .accessMask = PE_ACCESS_SHADER_SAMPLED_READ});
        }
    }

    bool GbufferTransparentPass::OrderedLayers(const Scene &scene)
    {
        if (Settings::Get<SceneSettings>().render_mode != RenderMode::Raster || scene.HasTransparentArenaVoxels())
            return false;

        return RequireActiveSceneRendererHost().GetRenderTarget("transmissionColor") != nullptr;
    }

    void GbufferTransparentPass::DrawLayer(CommandBuffer *cmd, Scene &scene, uint32_t slot, uint32_t count,
                                           uint32_t firstIndex, int32_t vertexOffset, bool transmission)
    {
        CaptureTransmission(cmd);
        Camera *camera = scene.GetActiveCamera();
        PushConstants_GBuffer constants{};
        constants.jointsCount = static_cast<uint32_t>(scene.GetMaxJointCount());
        constants.projJitter = camera->GetProjJitter();
        constants.prevProjJitter = camera->GetPrevProjJitter();
        constants.passType = transmission ? 2u : 1u;
        constants.linearColor = SceneUsesLinearColor() ? 1u : 0u;

        cmd->BeginPass(static_cast<uint32_t>(m_attachments.size()), m_attachments.data(), "GBufferLayer");
        cmd->SetViewport(0.f, 0.f, m_depthStencilRT->GetWidth_f(), m_depthStencilRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_depthStencilRT->GetWidth(), m_depthStencilRT->GetHeight());
        cmd->BindPipeline(*m_passInfo);
        cmd->BindIndexBuffer(scene.GetBuffer(), 0);
        cmd->BindVertexBuffer(scene.GetBuffer(), scene.GetVerticesOffset());
        scene.BindDrawIdBuffer(cmd);
        cmd->SetConstants(constants);
        cmd->PushConstants();
        cmd->DrawIndexed(count, 1, firstIndex, vertexOffset, slot);
        cmd->EndPass();

        for (Image *image : {m_depthStencilRT, m_normalRT, m_albedoRT, m_srmRT, m_emissiveRT, m_transparencyRT})
        {
            cmd->ImageBarrier({.image = image,
                               .layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               .stageFlags = PE_STAGE_FRAGMENT_SHADER,
                               .accessMask = PE_ACCESS_SHADER_SAMPLED_READ});
        }
    }

    bool GbufferTransparentPass::CaptureTransmission(CommandBuffer *cmd)
    {
        auto &host = RequireActiveSceneRendererHost();
        Image *color = host.GetRenderTarget("transmissionColor");
        Image *depth = host.GetRenderTarget("transmissionDepth");
        if (!color || !depth)
            return false;

        cmd->CopyImage(host.GetRenderTarget("viewport"), color);
        cmd->CopyImage(host.GetDepthStencilTarget("depthStencil"), depth);
        for (Image *image : {color, depth})
        {
            cmd->ImageBarrier({.image = image,
                               .layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               .stageFlags = PE_STAGE_FRAGMENT_SHADER,
                               .accessMask = PE_ACCESS_SHADER_SAMPLED_READ});
        }

        return true;
    }

    void GbufferTransparentPass::ExecutePass(CommandBuffer *cmd)
    {
        PE_ERROR_IF(m_scene == nullptr, "Scene was not set");

        if (OrderedLayers(*m_scene))
        {
            m_waterDrawCount = 0;
            m_scene = nullptr;
            return;
        }

        const bool hasAlphaBlendMeshes = m_scene->HasAlphaBlendMeshes();
        const bool hasTransmissionMeshes = m_scene->HasTransmissionMeshes();

        const bool voxelReady = m_voxelPassInfo && m_voxelPassInfo->pFragShader &&
                                m_scene->HasArenaVoxels() && m_scene->GetVoxelAtlasView() &&
                                m_scene->GetVoxelVertexBuffer() && m_scene->GetVoxelIndexBuffer();
        std::vector<Scene::VoxelTransparentDraw> voxelDraws;
        if (voxelReady)
            voxelDraws = m_scene->GetVoxelTransparentDraws();
        const bool hasVoxelWater = !voxelDraws.empty();
        m_waterDrawCount = m_scene->GetMeshCount() ? static_cast<uint32_t>(voxelDraws.size()) : 0u;

        if (m_scene->GetMeshCount() == 0 || (!hasAlphaBlendMeshes && !hasTransmissionMeshes && !hasVoxelWater))
        {
            m_scene = nullptr;
            return;
        }

        Camera *camera = GetActiveScene()->GetActiveCamera();

        PushConstants_GBuffer pushConstants{};
        pushConstants.jointsCount = static_cast<uint32_t>(m_scene->GetMaxJointCount());
        pushConstants.projJitter = camera->GetProjJitter();
        pushConstants.prevProjJitter = camera->GetPrevProjJitter();

        pushConstants.passType = hasAlphaBlendMeshes && hasTransmissionMeshes ? 3u : 1u;
        pushConstants.linearColor = SceneUsesLinearColor() ? 1u : 0u;
        pushConstants.openpbrForward = SceneUsesOpenPBR() ? 1u : 0u;
        uint32_t frame = RHII.GetFrameIndex();

        if (m_weighted && hasAlphaBlendMeshes && !hasTransmissionMeshes)
            DrawWeighted(cmd, pushConstants);

        if (hasAlphaBlendMeshes)
        {
            cmd->BeginPass(static_cast<uint32_t>(m_attachments.size()), m_attachments.data(), "GbufferTransparentPass_AlphaBlend");
            cmd->SetViewport(0.f, 0.f, m_depthStencilRT->GetWidth_f(), m_depthStencilRT->GetHeight_f());
            cmd->SetScissor(0, 0, m_depthStencilRT->GetWidth(), m_depthStencilRT->GetHeight());
            cmd->BindPipeline(*m_passInfo);
            cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
            cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetVerticesOffset());
            m_scene->BindDrawIdBuffer(cmd);
            cmd->SetConstants(pushConstants);
            cmd->PushConstants();
            m_scene->DrawBucket(cmd, m_scene->GetIndirectAlphaBlend(frame), m_scene->GetCullingCountersBuffer(frame), 2, m_scene->GetMeshCount());
            cmd->EndPass();
        }
        else if (hasTransmissionMeshes)
        {
            pushConstants.passType = 2u;
            cmd->BeginPass(static_cast<uint32_t>(m_attachments.size()), m_attachments.data(), "GbufferTransparentPass_Transmission");
            cmd->SetViewport(0.f, 0.f, m_depthStencilRT->GetWidth_f(), m_depthStencilRT->GetHeight_f());
            cmd->SetScissor(0, 0, m_depthStencilRT->GetWidth(), m_depthStencilRT->GetHeight());
            cmd->BindPipeline(*m_passInfo);
            cmd->BindIndexBuffer(m_scene->GetBuffer(), 0);
            cmd->BindVertexBuffer(m_scene->GetBuffer(), m_scene->GetVerticesOffset());
            m_scene->BindDrawIdBuffer(cmd);
            cmd->SetConstants(pushConstants);
            cmd->PushConstants();
            m_scene->DrawBucket(cmd, m_scene->GetIndirectTransmission(frame), m_scene->GetCullingCountersBuffer(frame), 3, m_scene->GetMeshCount());
            cmd->EndPass();
        }

        if (hasVoxelWater)
        {
            // The CPU filters sections by owner visibility and frustum. Keep the original slot as
            // firstInstance so the voxel VS reads the matching host transform and section origin.
            pushConstants.passType = 1u;
            cmd->BeginPass(static_cast<uint32_t>(m_attachments.size()), m_attachments.data(), "GbufferTransparentPass_VoxelWater");
            cmd->SetViewport(0.f, 0.f, m_depthStencilRT->GetWidth_f(), m_depthStencilRT->GetHeight_f());
            cmd->SetScissor(0, 0, m_depthStencilRT->GetWidth(), m_depthStencilRT->GetHeight());
            cmd->BindPipeline(*m_voxelPassInfo);
            cmd->BindIndexBuffer(m_scene->GetVoxelIndexBuffer(), 0, PE_INDEX_TYPE_UINT16);
            cmd->BindVertexBuffer(m_scene->GetVoxelVertexBuffer(), 0);
            m_scene->BindDrawIdBuffer(cmd);
            cmd->SetConstants(pushConstants);
            cmd->PushConstants();
            for (const auto &d : voxelDraws)
                cmd->DrawIndexed(d.indexCount, 1, d.firstIndex, d.vertexOffset, d.slot);
            cmd->EndPass();
        }

        m_scene = nullptr;
    }

    void GbufferTransparentPass::Resize(uint32_t width, uint32_t height)
    {
        Init();
        const std::vector<::PeFormat> colorFormats = BuildGBufferColorFormats(
            m_normalRT, m_albedoRT, m_srmRT, m_velocityRT, m_emissiveRT, m_transparencyRT, nullptr);
        const bool weighted = m_weightedColor && m_weightedEmission;
        const bool variantsMatch = weighted == bool(m_weighted);
        const bool formatsMatch = m_passInfo && m_passInfo->colorFormats == colorFormats &&
                                  m_passInfo->depthFormat == RHII.GetDepthFormat();
        if (variantsMatch && formatsMatch)
            return;

        for (PassInfo *pi : GetPassInfos())
        {
            if (pi)
                pi->DestroyShaders();
        }
        UpdatePassInfo();
        UpdateDescriptorSets();
    }

    void GbufferTransparentPass::ClearRenderTargets(CommandBuffer *cmd)
    {
        std::vector<Image *> colorTargets{m_normalRT, m_albedoRT, m_srmRT};
        if (m_velocityRT)
            colorTargets.push_back(m_velocityRT);
        colorTargets.push_back(m_emissiveRT);
        colorTargets.push_back(m_viewportRT);
        colorTargets.push_back(m_transparencyRT);
        cmd->ClearColors(colorTargets);
    }

    void GbufferTransparentPass::ClearDepthStencil(CommandBuffer *cmd)
    {
        cmd->ClearDepthStencils({m_depthStencilRT});
    }

    void GbufferTransparentPass::Destroy()
    {
        if (m_weighted)
        {
            m_weighted->DestroyShaders();
            m_weighted.reset();
        }

        m_lastGeometryVersion = ~0ull; // a re-initialized pass starts with empty descriptors
        if (m_voxelPassInfo)
        {
            Shader::Destroy(m_voxelPassInfo->pVertShader);
            Shader::Destroy(m_voxelPassInfo->pFragShader);
            m_voxelPassInfo.reset();
        }
        m_lastVoxelAtlasView = nullptr;
    }
} // namespace pe
