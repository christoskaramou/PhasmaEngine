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
#include "RenderPasses/MeshDrawLists.h"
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
        static_assert(offsetof(PushConstants_HingeField, farLod) == 44);
        static_assert(offsetof(PushConstants_HingeField, nearDistance) == 48);

        enum PassType : uint32_t // PushConstants_GBuffer::passType in GBufferPS.hlsl
        {
            OpaquePassType = 0,
            AlphaBlendPassType = 1,
            TransmissionPassType = 2,
            MixedTransparentPassType = 3, // each mesh picks by its render type
        };

        struct SurfaceOptions
        {
            bool writeVelocity = true;
            bool hasVisibility = false;
            bool clearsVisibility = false; // the surface wins depth over a prepass payload and must erase it
            bool deformed = false;         // reads vertices a MaterialX module deformed
        };

        void ReplaceShader(Shader *&slot,
                           const std::string &path,
                           const char *entryPoint,
                           PeShaderStageFlags stage,
                           const std::vector<Define> &defines)
        {
            Shader *replaced = slot;
            slot = Shader::Create({.sourcePath = path, .entryPoint = entryPoint, .stage = stage, .defines = defines});
            Shader::Destroy(replaced);
        }

        // The browser or phone can disable TAA or lose its module, so their bakes need the pixel shader without velocity too.
        void BakeNoVelocityVariant([[maybe_unused]] const PassVariant &surface)
        {
#if !defined(PE_WEB)
            static const bool bakeWeb = SceneUsesWebProfile() && ReadRuntimeBakeWebShaders();
            static const bool bake = bakeWeb || ReadRuntimeBakeAndroidShaders();
            if (!bake || surface.fragmentShader.empty())
                return;

            Shader *shader = Shader::Create({.sourcePath = Path::ResolveAsset(surface.fragmentShader),
                                             .entryPoint = "mainPS",
                                             .stage = PE_SHADER_STAGE_FRAGMENT,
                                             .defines = {{"GBUFFER_NO_VELOCITY", "1"}}});
            Shader::Destroy(shader);
#endif
        }

        // The phone needs this one as soon as a scene shows a second alpha-blend mesh.
        void BakeWeightedBlend()
        {
#if !defined(PE_WEB)
            static const bool bake = ReadRuntimeBakeAndroidShaders();
            if (!bake)
                return;

            Shader *shader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Gbuffer/WeightedBlend.hlsl",
                                             .entryPoint = "mainPS",
                                             .stage = PE_SHADER_STAGE_FRAGMENT});
            Shader::Destroy(shader);
#endif
        }

        void ApplyShaderVariants(PassInfo &info, const PassVariant &surface, const SurfaceOptions &options)
        {
            const bool readsDeformed = options.deformed && options.hasVisibility;
            if (readsDeformed && info.pVertShader)
            {
                ReplaceShader(info.pVertShader,
                              Path::ResolveAsset(surface.vertexShader),
                              "mainVS",
                              PE_SHADER_STAGE_VERTEX,
                              {{"PE_DEFORMED_VERTEX", "1"}});
            }

            std::vector<Define> pixelDefines;
            if (!options.writeVelocity)
                pixelDefines.push_back({"GBUFFER_NO_VELOCITY", "1"});
            if (options.hasVisibility && options.clearsVisibility)
                pixelDefines.push_back({"GBUFFER_VISIBILITY", "1"});
            if (readsDeformed)
                pixelDefines.push_back({"GBUFFER_GENERATED_MASK", "1"});

            if (!pixelDefines.empty() && info.pFragShader)
            {
                ReplaceShader(info.pFragShader,
                              Path::ResolveAsset(surface.fragmentShader),
                              "mainPS",
                              PE_SHADER_STAGE_FRAGMENT,
                              pixelDefines);
            }
        }

        void ApplyBlendStates(PassInfo &info, const SurfaceOptions &options)
        {
            std::vector<BlendState> &states = info.colorBlendAttachments;

            // SRM alpha is transmission, not opacity. Blending with it leaves the background material
            // on alpha-blended surfaces, including zero AO and roughness over sky.
            if (info.blendEnable && states.size() > 2)
                states[2].blendEnable = false;

            // Pass files list the velocity blend fourth, whether or not the target exists.
            if (!options.writeVelocity && states.size() >= 6)
                states.erase(states.begin() + 3);

            if (options.hasVisibility)
                states.push_back(VisibilityBlendState(options.clearsVisibility));
        }

        void ConfigureSurface(PassInfo &info,
                              const char *name,
                              const PassVariant &surface,
                              const GBufferTargets &targets,
                              SurfaceOptions options)
        {
            options.writeVelocity = targets.velocity != nullptr;
            options.hasVisibility = targets.visibility != nullptr;

            info.name = name;
            info.Apply(surface);
            if (options.writeVelocity)
                BakeNoVelocityVariant(surface);

            ApplyShaderVariants(info, surface, options);
            ApplyBlendStates(info, options);
            info.colorFormats = targets.GetColorFormats();
            info.depthFormat = RHII.GetDepthFormat();
        }

        const PassVariant &RequireVariant(ResourceHandle<PassInfoAsset> &asset, const char *path, const char *variantName)
        {
            if (!asset)
                asset = ResourceManager::Get().Load<PassInfoAsset>(Path::RuntimeAssets + path);

            const PassVariant *variant = asset ? asset->GetVariant(variantName) : nullptr;
            PE_ERROR_IF(!variant, "%s is missing the '%s' variant", path, variantName);
            return *variant;
        }

        // Voxels, terrain and hinges are optional: when their shaders fail to build the pass keeps the last working ones,
        // or skips those draws, instead of losing every opaque surface.
        void RebuildOptionalSurface(PassInfo &info,
                                    const char *name,
                                    ResourceHandle<PassInfoAsset> &asset,
                                    const char *path,
                                    const char *variantName,
                                    const GBufferTargets &targets)
        {
            Shader *const workingVertex = info.pVertShader;
            Shader *const workingPixel = info.pFragShader;
            const auto restoreShader = [](Shader *&slot, Shader *working)
            {
                if (slot != working)
                    Shader::Destroy(slot);

                slot = working;
            };

            try
            {
                const PassVariant &surface = RequireVariant(asset, path, variantName);
                ConfigureSurface(info, name, surface, targets, {.clearsVisibility = true});
                info.Update();
            }
            catch (const std::exception &error)
            {
                restoreShader(info.pVertShader, workingVertex);
                restoreShader(info.pFragShader, workingPixel);
                PE_WARN("%s update failed: %s", name, error.what());
            }
        }

        bool IsBuilt(const std::shared_ptr<PassInfo> &info)
        {
            return info && info->pFragShader;
        }

        void UpdateFrameSet(PassInfo &info, Scene &scene)
        {
            Descriptor *set = GetFrameSet(info);
            if (!set)
                return;

            const uint32_t frame = RHII.GetFrameIndex();
            set->SetBuffer(0, scene.GetUniforms(frame));
            set->SetBuffer(1, scene.GetMeshConstants());
            SetBufferIfBound(*set, 2, scene.GetIndirectAll());
            SetBufferIfBound(*set, 3, scene.GetOpenPBRSkinningBinding(frame));
            set->Update();
        }

        void UpdateMaterialSets(PassInfo &info, Scene &scene)
        {
            for (uint32_t slot = 0; slot < RHII.GetFrameSlotCount(); ++slot)
            {
                Descriptor *set = info.GetDescriptors(slot)[1];
                set->SetBuffer(0, scene.GetMeshConstants());
                set->SetSampler(1, scene.GetDefaultSampler());
                set->SetBuffer(2, scene.GetMaterialTable());
                set->SetBuffer(3, scene.GetMaterialByteBuffer());
                set->Update();
            }
        }

        // Binds the block atlas when it changed; lastView is what the sets hold.
        void UpdateVoxelAtlas(const std::shared_ptr<PassInfo> &info, Scene &scene, ImageView *&lastView)
        {
            ImageView *atlas = scene.GetVoxelAtlasView();
            if (atlas == lastView || (atlas && !IsBuilt(info)))
                return;

            lastView = atlas;
            if (!atlas)
                return;

            for (uint32_t slot = 0; slot < RHII.GetFrameSlotCount(); ++slot)
            {
                const auto &sets = info->GetDescriptors(slot);
                if (sets.size() <= 1)
                    continue;

                sets[1]->SetSampler(0, scene.GetDefaultSampler());
                sets[1]->SetImageView(1, atlas);
                sets[1]->Update();
            }
        }

        PushConstants_GBuffer MakeConstants(const Scene &scene, PassType passType)
        {
            const Camera &camera = *scene.GetActiveCamera();
            PushConstants_GBuffer constants{};
            constants.jointsCount = static_cast<uint32_t>(scene.GetMaxJointCount());
            constants.projJitter = camera.GetProjJitter();
            constants.prevProjJitter = camera.GetPrevProjJitter();
            constants.passType = passType;
            constants.linearColor = SceneUsesLinearColor() ? 1u : 0u;
            return constants;
        }

        void BindMeshGeometry(CommandBuffer *cmd,
                              PassInfo &pipeline,
                              Scene &scene,
                              const PushConstants_GBuffer &constants)
        {
            cmd->BindPipeline(pipeline);
            cmd->BindIndexBuffer(scene.GetBuffer(), 0);
            cmd->BindVertexBuffer(scene.GetBuffer(), scene.GetVerticesOffset());
            scene.BindDrawIdBuffer(cmd);
            cmd->SetConstants(constants);
            cmd->PushConstants();
        }

        void BindVoxelGeometry(CommandBuffer *cmd,
                               PassInfo &pipeline,
                               Scene &scene,
                               const PushConstants_GBuffer &constants)
        {
            cmd->BindPipeline(pipeline);
            cmd->BindIndexBuffer(scene.GetVoxelIndexBuffer(), 0, PE_INDEX_TYPE_UINT16);
            cmd->BindVertexBuffer(scene.GetVoxelVertexBuffer(), 0);
            scene.BindDrawIdBuffer(cmd);
            cmd->SetConstants(constants);
            cmd->PushConstants();
        }

        bool HasDrawableVoxels(Scene &scene)
        {
            return scene.HasArenaVoxels() && scene.GetVoxelAtlasView() && scene.GetVoxelVertexBuffer() &&
                   scene.GetVoxelIndexBuffer();
        }

        void MakeSampled(CommandBuffer *cmd, std::initializer_list<Image *> images)
        {
            for (Image *image : images)
            {
                cmd->ImageBarrier({.image = image,
                                   .layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                   .stageFlags = PE_STAGE_FRAGMENT_SHADER,
                                   .accessMask = PE_ACCESS_SHADER_SAMPLED_READ});
            }
        }
    } // namespace

    void GbufferOpaquePass::Init()
    {
        m_targets.Acquire(SceneUsesVisibilityBuffer());
        m_viewport = RequireActiveSceneRendererHost().GetRenderTarget("viewport");
        m_attachments = m_targets.GetAttachments(PE_LOAD_OP_CLEAR);

        m_meshes.singleSided = m_passInfo;
        m_meshes.EnsureCreated();
        for (std::shared_ptr<PassInfo> *info : {&m_voxels, &m_terrain, &m_hinges})
            EnsurePassInfo(*info);

        m_lastVoxelAtlasView = nullptr;
        m_lastTerrainSplatView = nullptr;
        m_scene = nullptr;
    }

    void GbufferOpaquePass::UpdatePassInfo()
    {
        m_openpbrActive = SceneUsesOpenPBR();

        // Meshes keep the payload the depth prepass wrote for them.
        const PassVariant &surface = RequireVariant(m_meshAsset, "PassInfo/standard_pbr.pass", "surface");
        const SurfaceOptions options{.deformed = m_openpbrActive};
        ConfigureSurface(*m_meshes.singleSided, "gbuffer_opaque_pipeline", surface, m_targets, options);
        m_meshes.singleSided->Update();

        ConfigureSurface(*m_meshes.doubleSided, "gbuffer_opaque_ds_pipeline", surface, m_targets, options);
        m_meshes.doubleSided->cullMode = PE_CULL_MODE_NONE;
        m_meshes.doubleSided->Update();

        RebuildOptionalSurface(*m_voxels,
                               "gbuffer_voxel_pipeline",
                               m_voxelAsset,
                               "Shaders/Voxel/voxel_gbuffer.passinfo",
                               "surface",
                               m_targets);
        RebuildOptionalSurface(*m_terrain,
                               "gbuffer_terrain_pipeline",
                               m_terrainAsset,
                               "Shaders/Terrain/terrain_gbuffer.passinfo",
                               "surface",
                               m_targets);
        RebuildOptionalSurface(*m_hinges,
                               "gbuffer_hinge_pipeline",
                               m_hingeAsset,
                               "Shaders/Field/hinge_gbuffer.passinfo",
                               "surface",
                               m_targets);
    }

    void GbufferOpaquePass::Update()
    {
        Scene &scene = *GetActiveScene();
        const auto meshPipelines = {m_meshes.singleSided.get(), m_meshes.doubleSided.get()};

        if (scene.GetGeometryVersion() != m_lastGeometryVersion)
        {
            m_lastGeometryVersion = scene.GetGeometryVersion();
            m_lastVoxelAtlasView = nullptr;
            m_lastTerrainSplatView = nullptr;

            for (PassInfo *info : meshPipelines)
                UpdateMaterialSets(*info, scene);
        }

        UpdateVoxelAtlas(m_voxels, scene, m_lastVoxelAtlasView);
        UpdateTerrainTextures(scene);

        if (scene.GetMeshCount() == 0)
            return;

        for (PassInfo *info : meshPipelines)
            UpdateFrameSet(*info, scene);

        for (const std::shared_ptr<PassInfo> &info : {m_voxels, m_terrain})
        {
            if (IsBuilt(info))
                UpdateFrameSet(*info, scene);
        }
    }

    void GbufferOpaquePass::UpdateTerrainTextures(Scene &scene)
    {
        if (!IsBuilt(m_terrain) || !scene.HasTerrain())
        {
            m_lastTerrainSplatView = nullptr;
            return;
        }

        if (scene.GetTerrainSplatView() == m_lastTerrainSplatView)
            return;

        if (!m_terrainSplatSampler)
        {
            SamplerDesc desc = scene.GetDefaultSampler()->GetDesc();
            desc.addressModeU = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            desc.addressModeV = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            m_terrainSplatSampler = Sampler::Create(desc, "TerrainSplat");
        }

        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
        {
            const auto &sets = m_terrain->GetDescriptors(i);
            if (sets.size() <= 1)
                continue;

            Descriptor *setTex = sets[1];
            setTex->SetSampler(0, scene.GetDefaultSampler());
            setTex->SetSampler(10, m_terrainSplatSampler);
            setTex->SetImageView(1, scene.GetTerrainSplatView());
            for (int l = 0; l < 4; ++l)
            {
                setTex->SetImageView(2 + l, scene.GetTerrainLayerView(l));
                setTex->SetImageView(6 + l, scene.GetTerrainMaterialView(l));
            }

            setTex->Update();
        }

        m_lastTerrainSplatView = scene.GetTerrainSplatView();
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

        const bool hasMeshes = m_scene->GetMeshCount() != 0;
        HingeField *hinges = m_scene->GetHingeField();
        const bool drawsHinges = hinges && hinges->Ready() && IsBuilt(m_hinges);
        if (!hasMeshes && !drawsHinges)
        {
            std::vector<Image *> targets = m_targets.GetSurfaceTargets();
            targets.push_back(m_viewport);
            cmd->ClearColors(targets);
            m_scene = nullptr;
            return;
        }

        const PushConstants_GBuffer constants = MakeConstants(*m_scene, OpaquePassType);

        cmd->BeginPass(static_cast<uint32_t>(m_attachments.size()), m_attachments.data(), "GbufferOpaquePass");
        m_targets.SetFullViewport(cmd);

        if (hasMeshes)
            DrawMeshes(cmd, constants);

        if (IsBuilt(m_voxels) && HasDrawableVoxels(*m_scene))
            DrawVoxels(cmd, constants);

        // ponytail: the web profile has no indirect count and does not draw terrain yet.
        if (hasMeshes && IsBuilt(m_terrain) && m_scene->HasTerrain() && !SceneUsesWebProfile())
            DrawTerrain(cmd, constants);

        if (drawsHinges)
            DrawHinges(cmd, *hinges);

        cmd->EndPass();
        m_scene = nullptr;
    }

    // The depth prepass drew the same lists, so the EQUAL test keeps one surface per pixel whatever the order. Clusters
    // are absent: ClusterVisResolvePass writes their surface.
    void GbufferOpaquePass::DrawMeshes(CommandBuffer *cmd, const PushConstants_GBuffer &constants)
    {
        const bool occlusionCulling = Settings::Get<SceneSettings>().occlusion_culling;
        const MeshDrawSet firstSet = occlusionCulling ? MeshDrawSet::VisibleLastFrame : MeshDrawSet::Frustum;

        for (const bool doubleSided : {false, true})
        {
            BindMeshGeometry(cmd, m_meshes.For(doubleSided), *m_scene, constants);

            const MeshDrawLists lists = GetMeshDrawLists(*m_scene, firstSet);
            DrawMeshLists(cmd, *m_scene, lists, lists.sides[doubleSided]);

            if (occlusionCulling)
            {
                const MeshDrawLists revealed = GetMeshDrawLists(*m_scene, MeshDrawSet::NewlyVisible);
                DrawMeshLists(cmd, *m_scene, revealed, revealed.sides[doubleSided]);
            }
        }
    }

    void GbufferOpaquePass::DrawVoxels(CommandBuffer *cmd, const PushConstants_GBuffer &constants)
    {
        const uint32_t frame = RHII.GetFrameIndex();
        BindVoxelGeometry(cmd, *m_voxels, *m_scene, constants);

        if (SceneUsesWebProfile()) // no indirect count: one draw per section
        {
            m_scene->DrawWebVoxels(cmd, m_scene->GetIndirectOpaqueSS(frame));
            return;
        }

        cmd->DrawIndexedIndirectCount(m_scene->GetIndirectVoxels(frame),
                                      0,
                                      m_scene->GetCullingCountersBuffer(frame),
                                      VoxelBucket * sizeof(uint32_t),
                                      m_scene->GetMeshIndirectCapacity());
    }

    void GbufferOpaquePass::DrawTerrain(CommandBuffer *cmd, PushConstants_GBuffer constants)
    {
        const uint32_t frame = RHII.GetFrameIndex();
        constants.terrainTexScale = m_scene->GetTerrainTexScale();
        BindMeshGeometry(cmd, *m_terrain, *m_scene, constants);
        cmd->DrawIndexedIndirectCount(m_scene->GetIndirectTerrain(frame),
                                      0,
                                      m_scene->GetCullingCountersBuffer(frame),
                                      TerrainBucket * sizeof(uint32_t),
                                      m_scene->GetMeshIndirectCapacity());
    }

    void GbufferOpaquePass::DrawHinges(CommandBuffer *cmd, HingeField &hinges)
    {
        Descriptor *set = GetFrameSet(*m_hinges);
        set->SetBuffer(0, m_scene->GetUniforms(RHII.GetFrameIndex()));
        set->SetBuffer(1, hinges.GetBuffer());
        set->Update();

        const Camera &camera = *m_scene->GetActiveCamera();
        const vec3 eye = camera.GetPosition();
        PushConstants_HingeField constants{};
        constants.projJitter = camera.GetProjJitter();
        constants.prevProjJitter = camera.GetPrevProjJitter();
        constants.time = hinges.GetClock();
        constants.prevTime = hinges.GetPreviousClock();
        constants.generation = hinges.GetGeneration();
        constants.eye[0] = eye.x;
        constants.eye[1] = eye.y;
        constants.eye[2] = eye.z;
        constants.nearDistance = hinges.GetNearDistance();

        const auto drawRange = [&](uint32_t first, uint32_t count, uint32_t vertices)
        {
            constants.base = first;
            constants.farLod = vertices == HingeField::kFarVertices ? 1u : 0u;
            cmd->SetConstants(constants);
            cmd->PushConstants();
            cmd->Draw(vertices, count, 0, 0);
        };

        cmd->BindPipeline(*m_hinges);
        hinges.ForEachVisible(HingeField::PlanesFromMatrix(camera.GetViewProjection()), eye, drawRange);
    }

    void GbufferOpaquePass::Resize(uint32_t width, uint32_t height)
    {
        Init();

        const bool upToDate = m_passInfo->colorFormats == m_targets.GetColorFormats() &&
                              m_passInfo->depthFormat == RHII.GetDepthFormat() &&
                              m_openpbrActive == SceneUsesOpenPBR();
        if (upToDate)
            return;

        for (PassInfo *info : GetPassInfos())
            info->DestroyShaders();

        UpdatePassInfo();
        UpdateDescriptorSets();
    }

    void GbufferOpaquePass::Destroy()
    {
        m_meshes.Retire();
        for (std::shared_ptr<PassInfo> *info : {&m_voxels, &m_terrain, &m_hinges})
            RetirePassInfo(*info);

        if (m_terrainSplatSampler)
        {
            RHII.AddToDeletionQueue([sampler = m_terrainSplatSampler]() mutable
                                    { Sampler::Destroy(sampler); });
            m_terrainSplatSampler = nullptr;
        }

        m_lastVoxelAtlasView = nullptr;
        m_lastTerrainSplatView = nullptr;
        UpdateDescriptorSets(); // a re-initialized pass starts with empty descriptors
    }

    std::vector<PassInfo *> GbufferOpaquePass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> passInfos;
        m_meshes.AppendTo(passInfos);
        for (PassInfo *info : {m_voxels.get(), m_terrain.get(), m_hinges.get()})
        {
            if (info)
                passInfos.push_back(info);
        }

        return passInfos;
    }

    void GbufferTransparentPass::Init()
    {
        SceneRendererHost &host = RequireActiveSceneRendererHost();
        m_weightedColor = host.GetRenderTarget("weightedColor");
        m_weightedEmission = host.GetRenderTarget("weightedEmission");

        m_targets.Acquire(false);
        m_attachments = m_targets.GetAttachments(PE_LOAD_OP_LOAD);

        EnsurePassInfo(m_voxelWater);
        m_lastVoxelAtlasView = nullptr;
        m_scene = nullptr;
    }

    void GbufferTransparentPass::UpdatePassInfo()
    {
        const PassVariant &surface = RequireVariant(m_meshAsset, "PassInfo/standard_pbr.pass", "transparent");
        const std::string vertexShader = Path::ResolveAsset(surface.vertexShader);
        ConfigureSurface(*m_passInfo, "gbuffer_transparent_pipeline", surface, m_targets, {});

        // Only this variant skips the forward pass's MaterialX meshes, so the opaque G-buffer shader stays unchanged.
        ReplaceShader(m_passInfo->pVertShader,
                      vertexShader,
                      "mainVS",
                      PE_SHADER_STAGE_VERTEX,
                      {{"GBUFFER_TRANSPARENT", "1"}});
        if (Settings::Get<SceneSettings>().reverse_depth)
            m_passInfo->depthCompareOp = PE_COMPARE_OP_GREATER_OR_EQUAL;

        m_passInfo->Update();

        if (m_weightedColor && m_weightedEmission)
        {
            RebuildWeighted(vertexShader);
        }
        else
        {
            RetirePassInfo(m_weighted);
            BakeWeightedBlend();
        }

        RebuildOptionalSurface(*m_voxelWater,
                               "gbuffer_voxel_transparent_pipeline",
                               m_voxelAsset,
                               "Shaders/Voxel/voxel_gbuffer.passinfo",
                               "transparent",
                               m_targets);
    }

    void GbufferTransparentPass::RebuildWeighted(const std::string &vertexShader)
    {
        EnsurePassInfo(m_weighted);

        PassInfo &info = *m_weighted;
        info.name = "weighted_transparency";
        info.pVertShader = Shader::Create({.sourcePath = vertexShader,
                                           .entryPoint = "mainVS",
                                           .stage = PE_SHADER_STAGE_VERTEX,
                                           .defines = {{"GBUFFER_TRANSPARENT", "1"}}});
        info.pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Gbuffer/WeightedBlend.hlsl",
                                           .entryPoint = "mainPS",
                                           .stage = PE_SHADER_STAGE_FRAGMENT});
        info.dynamicStates = m_passInfo->dynamicStates;
        info.cullMode = m_passInfo->cullMode;
        info.depthFormat = m_passInfo->depthFormat;
        info.depthCompareOp = m_passInfo->depthCompareOp;
        info.depthTestEnable = true;
        info.depthWriteEnable = false;
        info.colorFormats = {m_weightedColor->GetFormat(), m_weightedEmission->GetFormat()};
        info.blendEnable = true;
        const BlendState sum(true,
                             PE_BLEND_FACTOR_ONE,
                             PE_BLEND_FACTOR_ONE,
                             PE_BLEND_OP_ADD,
                             PE_BLEND_FACTOR_ONE,
                             PE_BLEND_FACTOR_ONE,
                             PE_BLEND_OP_ADD,
                             PE_COLOR_COMPONENT_RGBA);
        info.colorBlendAttachments = {sum, sum};
        info.Update();
    }

    void GbufferTransparentPass::Update()
    {
        Scene &scene = *GetActiveScene();

        // Lighting applies opacity. Only the unsplit multi-pane fallback needs preblended materials.
        SetPreblend(scene.HasMultiplePanes() && !m_weighted && !OrderedLayers(scene));

        if (scene.GetGeometryVersion() != m_lastGeometryVersion)
        {
            m_lastGeometryVersion = scene.GetGeometryVersion();
            m_lastVoxelAtlasView = nullptr;

            UpdateMaterialSets(*m_passInfo, scene);
            if (m_weighted)
                UpdateMaterialSets(*m_weighted, scene);
        }

        UpdateVoxelAtlas(m_voxelWater, scene, m_lastVoxelAtlasView);

        if (scene.GetMeshCount() == 0)
            return;

        UpdateFrameSet(*m_passInfo, scene);
        if (m_weighted)
            UpdateFrameSet(*m_weighted, scene);
        if (IsBuilt(m_voxelWater))
            UpdateFrameSet(*m_voxelWater, scene);
    }

    void GbufferTransparentPass::SetPreblend(bool preblend)
    {
        constexpr size_t kAlbedo = 1;
        const size_t emissive = m_targets.velocity ? 4 : 3;
        std::vector<BlendState> &states = m_passInfo->colorBlendAttachments;
        if (states[kAlbedo].blendEnable == preblend)
            return;

        CommandBuffer::RetirePipelines(*m_passInfo);
        states[kAlbedo].blendEnable = preblend;
        states[emissive].blendEnable = preblend;
        static_cast<Hashable &>(*m_passInfo).UpdateHash();
    }

    void GbufferTransparentPass::DeclareInputs(RGBuilder &builder)
    {
        if (Scene *scene = GetActiveScene())
            builder.ReadBuffer(scene->GetCullingCountersBuffer(RHII.GetFrameIndex()));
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

        cmd->BeginPass(static_cast<uint32_t>(m_attachments.size()), m_attachments.data(), "GBufferLayer");
        m_targets.SetFullViewport(cmd);
        BindMeshGeometry(cmd,
                         *m_passInfo,
                         scene,
                         MakeConstants(scene, transmission ? TransmissionPassType : AlphaBlendPassType));
        cmd->DrawIndexed(count, 1, firstIndex, vertexOffset, slot);
        cmd->EndPass();

        MakeSampled(cmd,
                    {m_targets.depth,
                     m_targets.normal,
                     m_targets.albedo,
                     m_targets.srm,
                     m_targets.emissive,
                     m_targets.transparency});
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
        MakeSampled(cmd, {color, depth});
        return true;
    }

    void GbufferTransparentPass::ExecutePass(CommandBuffer *cmd)
    {
        PE_ERROR_IF(m_scene == nullptr, "Scene was not set");

        m_waterDrawCount = 0;
        if (m_scene->GetMeshCount() == 0 || OrderedLayers(*m_scene))
        {
            m_scene = nullptr;
            return;
        }

        const bool hasAlphaBlendMeshes = m_scene->HasAlphaBlendMeshes();
        const bool hasTransmissionMeshes = m_scene->HasTransmissionMeshes();
        std::vector<Scene::VoxelTransparentDraw> waterDraws;
        if (IsBuilt(m_voxelWater) && HasDrawableVoxels(*m_scene))
            waterDraws = m_scene->GetVoxelTransparentDraws();

        m_waterDrawCount = static_cast<uint32_t>(waterDraws.size());

        const uint32_t frame = RHII.GetFrameIndex();
        PushConstants_GBuffer constants = MakeConstants(*m_scene, AlphaBlendPassType);
        constants.openpbrForward = SceneUsesOpenPBR() ? 1u : 0u;

        if (hasAlphaBlendMeshes)
        {
            if (m_weighted && !hasTransmissionMeshes)
                DrawWeighted(cmd, constants);

            // With both kinds in the scene the alpha-blend list holds them all, sorted together.
            constants.passType = hasTransmissionMeshes ? MixedTransparentPassType : AlphaBlendPassType;
            DrawMeshBucket(cmd,
                           "GbufferTransparentPass_AlphaBlend",
                           constants,
                           m_scene->GetIndirectAlphaBlend(frame),
                           AlphaBlendBucket);
        }
        else if (hasTransmissionMeshes)
        {
            constants.passType = TransmissionPassType;
            DrawMeshBucket(cmd,
                           "GbufferTransparentPass_Transmission",
                           constants,
                           m_scene->GetIndirectTransmission(frame),
                           TransmissionBucket);
        }

        if (!waterDraws.empty())
        {
            constants.passType = AlphaBlendPassType;
            DrawVoxelWater(cmd, constants, waterDraws);
        }

        m_scene = nullptr;
    }

    void GbufferTransparentPass::DrawWeighted(CommandBuffer *cmd, const PushConstants_GBuffer &constants)
    {
        Attachment attachments[3]{};
        attachments[0].image = m_weightedColor;
        attachments[1].image = m_weightedEmission;
        for (Attachment *color : {&attachments[0], &attachments[1]})
        {
            color->loadOp = PE_LOAD_OP_CLEAR;
            color->storeOp = PE_STORE_OP_STORE;
        }
        attachments[2] = m_attachments.back(); // depth

        cmd->BeginPass(3, attachments, "WeightedTransparency");
        m_targets.SetFullViewport(cmd);
        BindMeshGeometry(cmd, *m_weighted, *m_scene, constants);

        const uint32_t frame = RHII.GetFrameIndex();
        m_scene->DrawBucket(cmd,
                            m_scene->GetIndirectAlphaBlend(frame),
                            m_scene->GetCullingCountersBuffer(frame),
                            AlphaBlendBucket,
                            m_scene->GetMeshCount());
        cmd->EndPass();

        MakeSampled(cmd, {m_weightedColor, m_weightedEmission});
    }

    void GbufferTransparentPass::DrawMeshBucket(CommandBuffer *cmd,
                                                const char *passName,
                                                const PushConstants_GBuffer &constants,
                                                Buffer *indirect,
                                                uint32_t bucket)
    {
        cmd->BeginPass(static_cast<uint32_t>(m_attachments.size()), m_attachments.data(), passName);
        m_targets.SetFullViewport(cmd);
        BindMeshGeometry(cmd, *m_passInfo, *m_scene, constants);
        m_scene->DrawBucket(cmd,
                            indirect,
                            m_scene->GetCullingCountersBuffer(RHII.GetFrameIndex()),
                            bucket,
                            m_scene->GetMeshCount());
        cmd->EndPass();
    }

    // The CPU filters sections by owner visibility and frustum. The original slot stays firstInstance, so the voxel
    // vertex shader reads the matching host transform and section origin.
    void GbufferTransparentPass::DrawVoxelWater(CommandBuffer *cmd,
                                                const PushConstants_GBuffer &constants,
                                                const std::vector<Scene::VoxelTransparentDraw> &draws)
    {
        cmd->BeginPass(static_cast<uint32_t>(m_attachments.size()),
                       m_attachments.data(),
                       "GbufferTransparentPass_VoxelWater");
        m_targets.SetFullViewport(cmd);
        BindVoxelGeometry(cmd, *m_voxelWater, *m_scene, constants);
        for (const Scene::VoxelTransparentDraw &draw : draws)
            cmd->DrawIndexed(draw.indexCount, 1, draw.firstIndex, draw.vertexOffset, draw.slot);

        cmd->EndPass();
    }

    void GbufferTransparentPass::Resize(uint32_t width, uint32_t height)
    {
        Init();

        const bool weighted = m_weightedColor && m_weightedEmission;
        const bool upToDate = weighted == bool(m_weighted) &&
                              m_passInfo->colorFormats == m_targets.GetColorFormats() &&
                              m_passInfo->depthFormat == RHII.GetDepthFormat();
        if (upToDate)
            return;

        for (PassInfo *info : GetPassInfos())
            info->DestroyShaders();

        UpdatePassInfo();
        UpdateDescriptorSets();
    }

    void GbufferTransparentPass::Destroy()
    {
        RetirePassInfo(m_weighted);
        RetirePassInfo(m_voxelWater);
        m_lastVoxelAtlasView = nullptr;
        UpdateDescriptorSets(); // a re-initialized pass starts with empty descriptors
    }

    std::vector<PassInfo *> GbufferTransparentPass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> passInfos{m_passInfo.get()};
        for (PassInfo *info : {m_weighted.get(), m_voxelWater.get()})
        {
            if (info)
                passInfos.push_back(info);
        }

        return passInfos;
    }
} // namespace pe
