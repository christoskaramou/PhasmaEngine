#include "ClusterVisResolvePass.h"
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
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    namespace
    {
        struct PushConstants_ClusterVisResolve
        {
            vec2 projJitter;
            vec2 prevProjJitter;
            uint32_t verticesOffset;
            uint32_t flags; // bit 0 = linearColor, bit 1 = openpbrActive, bits 2..4 = debugMode (0..5), bit 5 = streamingEnabled
            uint32_t width;
            uint32_t height;
            uint32_t swQueueCapacity;
            uint32_t pagePoolIndexBase;
            uint32_t pageCount;
            float errorThresholdPx;
        };
        static_assert(sizeof(PushConstants_ClusterVisResolve) == 48,
                      "PushConstants_ClusterVisResolve must match ClusterVisResolve.hlsl");

        std::vector<::PeFormat> BuildResolveColorFormats(Image *normal,
                                                         Image *albedo,
                                                         Image *srm,
                                                         Image *velocity,
                                                         Image *emissive,
                                                         Image *transparency)
        {
            std::vector<::PeFormat> formats{
                normal->GetFormat(),
                albedo->GetFormat(),
                srm->GetFormat(),
            };
            if (velocity)
                formats.push_back(velocity->GetFormat());
            formats.push_back(emissive->GetFormat());
            formats.push_back(transparency->GetFormat());
            return formats;
        }

        std::vector<::PeFormat> BuildThinResolveColorFormats(Image *normal, Image *velocity, Image *srm, Image *albedo)
        {
            std::vector<::PeFormat> formats{normal->GetFormat()};
            if (velocity)
                formats.push_back(velocity->GetFormat());
            if (srm)
                formats.push_back(srm->GetFormat());
            if (albedo)
                formats.push_back(albedo->GetFormat());

            return formats;
        }

        void PopulateThinAttachments(std::vector<Attachment> &attachments,
                                     Image *normal,
                                     Image *velocity,
                                     Image *srm,
                                     Image *albedo)
        {
            attachments.clear();

            auto pushLoadColor = [&](Image *image)
            {
                Attachment attachment{};
                attachment.image = image;
                attachment.loadOp = PE_LOAD_OP_LOAD;
                attachment.storeOp = PE_STORE_OP_STORE;
                attachments.push_back(attachment);
            };

            pushLoadColor(normal);
            if (velocity)
                pushLoadColor(velocity);
            if (srm)
                pushLoadColor(srm);
            if (albedo)
                pushLoadColor(albedo);
        }

        void PopulateResolvePassInfo(PassInfo &info,
                                     const char *name,
                                     const std::vector<::PeFormat> &colorFormats,
                                     bool hasVelocity,
                                     bool debugView,
                                     bool thinResolve,
                                     bool thinSrm = false,
                                     bool thinAlbedo = false)
        {
            std::vector<Define> defines;
            if (!hasVelocity)
                defines.push_back(Define{"GBUFFER_NO_VELOCITY", "1"});

            if (debugView)
                defines.push_back(Define{"CLUSTER_DEBUG_VIEW", "1"});

            if (thinResolve)
            {
                defines.push_back(Define{"CLUSTER_THIN_RESOLVE", "1"});
                if (thinSrm)
                    defines.push_back(Define{"CLUSTER_THIN_SRM", "1"});
                if (thinAlbedo)
                    defines.push_back(Define{"CLUSTER_THIN_ALBEDO", "1"});
            }

            const std::string shaderPath = Path::RuntimeAssets + "Shaders/Gbuffer/ClusterVisResolve.hlsl";
            info.name = name;
            info.pVertShader = Shader::Create({.sourcePath = shaderPath,
                                               .entryPoint = "mainVS",
                                               .stage = PE_SHADER_STAGE_VERTEX,
                                               .defines = defines});
            info.pFragShader = Shader::Create({.sourcePath = shaderPath,
                                               .entryPoint = "mainPS",
                                               .stage = PE_SHADER_STAGE_FRAGMENT,
                                               .defines = defines});
            info.dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
            info.cullMode = PE_CULL_MODE_NONE;
            info.depthTestEnable = false;
            info.depthWriteEnable = false;
            info.depthFormat = PE_FORMAT_UNDEFINED;
            info.colorFormats = colorFormats;
            info.colorBlendAttachments.assign(colorFormats.size(), BlendState::Default);
            info.Update();
        }
    } // namespace

    void ClusterVisResolvePass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_visibility = rs->GetRenderTarget("visibility");
        m_normal = rs->GetRenderTarget("normal");
        m_albedo = rs->GetRenderTarget("albedo");
        m_srm = rs->GetRenderTarget("srm");
        m_velocity = rs->GetRenderTarget("velocity");
        m_emissive = rs->GetRenderTarget("emissive");
        m_transparency = rs->GetRenderTarget("transparency");

        m_attachments.clear();
        auto pushLoadColor = [&](Image *image)
        {
            Attachment attachment{};
            attachment.image = image;
            attachment.loadOp = PE_LOAD_OP_LOAD;
            attachment.storeOp = PE_STORE_OP_STORE;
            m_attachments.push_back(attachment);
        };

        pushLoadColor(m_normal);
        pushLoadColor(m_albedo);
        pushLoadColor(m_srm);
        if (m_velocity)
            pushLoadColor(m_velocity);
        pushLoadColor(m_emissive);
        pushLoadColor(m_transparency);

        m_thinBuiltHasVelocity = ThinWritesVelocity();
        m_thinBuiltHasSrm = ThinWritesSrm();
        m_thinBuiltHasAlbedo = ThinWritesAlbedo();
        PopulateThinAttachments(m_thinAttachments,
                                m_normal,
                                m_thinBuiltHasVelocity ? m_velocity : nullptr,
                                m_thinBuiltHasSrm ? m_srm : nullptr,
                                m_thinBuiltHasAlbedo ? m_albedo : nullptr);

        m_lastGeometryVersion = ~0ull;
        m_lastDebugGeometryVersion = ~0ull;
        m_lastThinGeometryVersion = ~0ull;
        m_preparedThinResolve = false;
        m_scene = nullptr;
    }

    bool ClusterVisResolvePass::IsGiReflectionsActive() const
    {
        const auto &gs = Settings::Get<SceneSettings>();
        if (!gs.global_illumination || !RHII.GetCaps().rayTracing)
            return false;

        Scene *scene = GetActiveScene();
        return scene && scene->GetTLAS() != nullptr;
    }

    bool ClusterVisResolvePass::ThinWritesVelocity() const
    {
        return m_velocity != nullptr;
    }

    bool ClusterVisResolvePass::ThinWritesSrm() const
    {
        if (!m_srm)
            return false;

        return IsGiReflectionsActive() || ActivePostProcessProfile().ssr;
    }

    bool ClusterVisResolvePass::ThinWritesAlbedo() const
    {
        if (!m_albedo)
            return false;

        return ActivePostProcessProfile().ssr && !IsGiReflectionsActive();
    }

    const std::vector<Attachment> &ClusterVisResolvePass::ActiveAttachments(bool thinResolve) const noexcept
    {
        return thinResolve ? m_thinAttachments : m_attachments;
    }

    void ClusterVisResolvePass::EnsureDebugPassInfo()
    {
        if (m_debugPassInfo)
            return;

        if (!m_normal || !m_albedo || !m_srm || !m_emissive || !m_transparency)
            return;

        m_debugPassInfo = std::make_shared<PassInfo>();

        const std::vector<::PeFormat> colorFormats = BuildResolveColorFormats(
            m_normal, m_albedo, m_srm, m_velocity, m_emissive, m_transparency);
        PopulateResolvePassInfo(*m_debugPassInfo,
                                "ClusterVisResolveDebug_pipeline",
                                colorFormats,
                                m_velocity != nullptr,
                                true,
                                false);

        m_lastDebugGeometryVersion = ~0ull;
    }

    void ClusterVisResolvePass::ConfigureThinPassInfo()
    {
        const bool thinHasVelocity = ThinWritesVelocity();
        const bool thinHasSrm = ThinWritesSrm();
        const bool thinHasAlbedo = ThinWritesAlbedo();
        Image *thinVelocity = thinHasVelocity ? m_velocity : nullptr;
        Image *thinSrm = thinHasSrm ? m_srm : nullptr;
        Image *thinAlbedo = thinHasAlbedo ? m_albedo : nullptr;

        PopulateThinAttachments(m_thinAttachments, m_normal, thinVelocity, thinSrm, thinAlbedo);
        m_thinBuiltHasVelocity = thinHasVelocity;
        m_thinBuiltHasSrm = thinHasSrm;
        m_thinBuiltHasAlbedo = thinHasAlbedo;

        const std::vector<::PeFormat> colorFormats =
            BuildThinResolveColorFormats(m_normal, thinVelocity, thinSrm, thinAlbedo);
        PopulateResolvePassInfo(*m_thinPassInfo,
                                "ClusterVisResolveThin_pipeline",
                                colorFormats,
                                thinHasVelocity,
                                false,
                                true,
                                thinHasSrm,
                                thinHasAlbedo);

        m_lastThinGeometryVersion = ~0ull;
    }

    void ClusterVisResolvePass::EnsureThinPassInfo()
    {
        if (m_thinPassInfo || !m_normal)
            return;

        m_thinPassInfo = std::make_shared<PassInfo>();
        ConfigureThinPassInfo();
    }

    void ClusterVisResolvePass::UpdatePassInfo()
    {
        const std::vector<::PeFormat> colorFormats = BuildResolveColorFormats(
            m_normal, m_albedo, m_srm, m_velocity, m_emissive, m_transparency);
        const bool hasVelocity = m_velocity != nullptr;

        PopulateResolvePassInfo(*m_passInfo, "ClusterVisResolve_pipeline", colorFormats, hasVelocity, false, false);
        m_lastGeometryVersion = ~0ull;

        if (m_debugPassInfo)
        {
            PopulateResolvePassInfo(
                *m_debugPassInfo, "ClusterVisResolveDebug_pipeline", colorFormats, hasVelocity, true, false);
            m_lastDebugGeometryVersion = ~0ull;
        }

        if (m_thinPassInfo)
            ConfigureThinPassInfo();
    }

    std::vector<PassInfo *> ClusterVisResolvePass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> passInfos{m_passInfo.get()};
        if (m_debugPassInfo)
            passInfos.push_back(m_debugPassInfo.get());

        if (m_thinPassInfo)
            passInfos.push_back(m_thinPassInfo.get());

        return passInfos;
    }

    void ClusterVisResolvePass::Update()
    {
        m_preparedPassInfo = nullptr;
        m_preparedDebugMode = 0u;
        m_preparedThinResolve = false;

        Scene *scene = GetActiveScene();
        if (!scene || !m_visibility)
            return;

        const bool hasBuffers = scene->GetBuffer() &&
                                scene->GetMeshConstants() &&
                                scene->GetMaterialTable() &&
                                scene->GetMaterialByteBuffer();
        if (!hasBuffers)
            return;

        const auto &gs = Settings::Get<SceneSettings>();
        const bool useDebug = gs.cluster_debug_mode != 0;
        const bool useThin = !useDebug && SceneUsesClusterDirectShading();
        if (useDebug)
        {
            EnsureDebugPassInfo();
        }
        else if (useThin)
        {
            const bool thinMaskChanged = m_thinBuiltHasVelocity != ThinWritesVelocity() ||
                                         m_thinBuiltHasSrm != ThinWritesSrm() ||
                                         m_thinBuiltHasAlbedo != ThinWritesAlbedo();
            if (m_thinPassInfo && thinMaskChanged)
            {
                CommandBuffer::RetirePipelines(*m_thinPassInfo);
                m_thinPassInfo->DestroyShaders();
                m_thinPassInfo.reset();
            }

            EnsureThinPassInfo();
        }

        PassInfo *activeInfo = m_passInfo.get();
        if (useDebug && m_debugPassInfo)
            activeInfo = m_debugPassInfo.get();
        else if (useThin && m_thinPassInfo)
            activeInfo = m_thinPassInfo.get();

        if (!activeInfo)
            return;

        uint64_t &lastGeometryVersion =
            (activeInfo == m_debugPassInfo.get())
                ? m_lastDebugGeometryVersion
                : ((activeInfo == m_thinPassInfo.get()) ? m_lastThinGeometryVersion : m_lastGeometryVersion);
        if (scene->GetGeometryVersion() != lastGeometryVersion)
        {
            lastGeometryVersion = scene->GetGeometryVersion();

            for (uint32_t i = 0; i < RHII.GetSwapchainImageCount(); ++i)
            {
                const auto &sets = activeInfo->GetDescriptors(i);
                if (sets.size() > 1 && sets[1] && sets[1]->HasBinding(0))
                {
                    sets[1]->SetSampler(0, scene->GetDefaultSampler());
                    sets[1]->Update();
                }
            }
        }

        const uint32_t frame = RHII.GetFrameIndex();
        const auto &sets = activeInfo->GetDescriptors(frame);
        if (!sets.empty() && sets[0])
        {
            Descriptor *set = sets[0];
            if (set->HasBinding(0))
                set->SetImageView(0, m_visibility->GetSRV());

            Buffer *fallback = scene->GetBuffer();
            auto bindBufferOrFallback = [&](uint32_t binding, Buffer *buffer)
            {
                if (set->HasBinding(binding))
                    set->SetBuffer(binding, buffer ? buffer : fallback);
            };

            bindBufferOrFallback(1, scene->GetBuffer());
            bindBufferOrFallback(2, scene->GetUniforms(frame));
            bindBufferOrFallback(3, scene->GetMeshConstants());
            bindBufferOrFallback(4, scene->GetMaterialTable());
            bindBufferOrFallback(5, scene->GetMaterialByteBuffer());

            if (useDebug)
            {
                Buffer *swQueue = gs.occlusion_culling ? scene->GetClusterSwQueueA(frame)
                                                       : scene->GetClusterSwQueue(frame);
                bindBufferOrFallback(6, scene->GetClusterSwVisBuffer());
                bindBufferOrFallback(7, swQueue);
                bindBufferOrFallback(8, scene->GetClusterBvhBuffer());
                bindBufferOrFallback(9, scene->GetClusterBuffer());
                bindBufferOrFallback(10, scene->GetClusterPageRefsBuffer());
                bindBufferOrFallback(11, scene->GetClusterPageTableBuffer());
                bindBufferOrFallback(14, scene->GetClusterSwQueueB(frame));
            }

            bindBufferOrFallback(12, scene->GetClusterPositionBuffer());
            bindBufferOrFallback(13, scene->GetClusterAttributeBuffer());
            bindBufferOrFallback(15, scene->GetOpenPBRSkinningBinding(frame));

            set->Update();

            m_preparedPassInfo = activeInfo;
            m_preparedThinResolve = activeInfo == m_thinPassInfo.get();
            m_preparedDebugMode = (activeInfo == m_debugPassInfo.get())
                                      ? static_cast<uint32_t>(std::clamp(gs.cluster_debug_mode, 0, 5))
                                      : 0u;
        }
    }

    void ClusterVisResolvePass::DeclareInputs(RGBuilder &builder)
    {
        if (m_visibility)
            builder.Read(m_visibility);

        if (Scene *scene = GetActiveScene())
            builder.ReadBuffer(scene->GetOpenPBRSkinningBuffer(RHII.GetFrameIndex()));
    }

    void ClusterVisResolvePass::DeclareOutputs(RGBuilder &builder)
    {
        const std::vector<Attachment> &attachments = ActiveAttachments(m_preparedThinResolve);
        for (const Attachment &att : attachments)
        {
            if (!att.image)
                continue;

            builder.OutputColor(att.image, att.loadOp == PE_LOAD_OP_LOAD);
        }
    }

    void ClusterVisResolvePass::ExecutePass(CommandBuffer *cmd)
    {
        if (!m_scene || m_scene->GetMeshCount() == 0 || !m_visibility || !m_preparedPassInfo)
        {
            m_scene = nullptr;
            return;
        }

        Camera *camera = m_scene->GetActiveCamera();
        const auto &gs = Settings::Get<SceneSettings>();
        const uint32_t debugMode = m_preparedDebugMode;
        const bool streamingActive = m_scene->IsClusterStreamingActive();
        const bool swRasterReady = m_scene->IsClusterSwRasterActive() && m_scene->GetClusterSwVisBuffer();

        PushConstants_ClusterVisResolve pc{};
        pc.projJitter = camera->GetProjJitter();
        pc.prevProjJitter = camera->GetPrevProjJitter();
        pc.verticesOffset = static_cast<uint32_t>(m_scene->GetVerticesOffset());
        pc.flags = (SceneUsesLinearColor() ? 1u : 0u) |
                   (SceneUsesOpenPBR() ? 2u : 0u) |
                   ((debugMode & 7u) << 2u) |
                   (streamingActive ? 32u : 0u);
        pc.width = m_visibility->GetWidth();
        pc.height = m_visibility->GetHeight();
        pc.swQueueCapacity = swRasterReady ? m_scene->GetClusterSwQueueCapacity() : 0u;
        pc.pagePoolIndexBase = m_scene->GetClusterPagePoolIndexBase();
        pc.pageCount = m_scene->GetClusterPageCount();
        pc.errorThresholdPx = gs.cluster_error_pixels;

        PassInfo *activeInfo = m_preparedPassInfo;
        if (debugMode != 0u && swRasterReady)
        {
            Buffer *swVisBuffer = m_scene->GetClusterSwVisBuffer();
            const auto &sets = activeInfo->GetDescriptors(RHII.GetFrameIndex());
            if (swVisBuffer && !sets.empty() && sets[0] && sets[0]->HasBinding(6))
            {
                const auto &bound = sets[0]->GetBoundResources();
                const bool alreadyBound = std::any_of(bound.begin(),
                                                      bound.end(),
                                                      [swVisBuffer](const auto &info)
                                                      {
                                                          return info.binding == 6 &&
                                                                 !info.buffers.empty() &&
                                                                 info.buffers[0] == swVisBuffer;
                                                      });
                if (!alreadyBound)
                {
                    sets[0]->SetBuffer(6, swVisBuffer);
                    sets[0]->Update();
                }
            }
        }

        std::vector<Attachment> &attachments = m_preparedThinResolve ? m_thinAttachments : m_attachments;
        cmd->BeginPass(static_cast<uint32_t>(attachments.size()), attachments.data(), "ClusterVisResolvePass");
        cmd->SetViewport(0.f, 0.f, m_visibility->GetWidth_f(), m_visibility->GetHeight_f());
        cmd->SetScissor(0, 0, m_visibility->GetWidth(), m_visibility->GetHeight());
        cmd->BindPipeline(*activeInfo);
        cmd->SetConstants(pc);
        cmd->PushConstants();
        cmd->Draw(3, 1, 0, 0);
        cmd->EndPass();

        m_scene = nullptr;
    }

    void ClusterVisResolvePass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;

        m_preparedPassInfo = nullptr;
        m_preparedDebugMode = 0u;
        m_preparedThinResolve = false;

        const bool hadVelocity = m_velocity != nullptr;
        const bool hadThinVelocity = m_thinBuiltHasVelocity;
        const bool hadThinSrm = m_thinBuiltHasSrm;
        const bool hadThinAlbedo = m_thinBuiltHasAlbedo;
        Init();

        const std::vector<::PeFormat> colorFormats = BuildResolveColorFormats(
            m_normal, m_albedo, m_srm, m_velocity, m_emissive, m_transparency);
        const bool velocityChanged = hadVelocity != (m_velocity != nullptr);
        const bool thinMaskChanged = m_thinPassInfo &&
                                     (hadThinVelocity != ThinWritesVelocity() ||
                                      hadThinSrm != ThinWritesSrm() ||
                                      hadThinAlbedo != ThinWritesAlbedo());
        if (m_passInfo && !velocityChanged && !thinMaskChanged && m_passInfo->colorFormats == colorFormats)
            return;

        if (m_passInfo)
        {
            CommandBuffer::RetirePipelines(*m_passInfo);
            m_passInfo->DestroyShaders();
        }

        if (m_debugPassInfo)
        {
            CommandBuffer::RetirePipelines(*m_debugPassInfo);
            m_debugPassInfo->DestroyShaders();
        }

        if (m_thinPassInfo)
        {
            CommandBuffer::RetirePipelines(*m_thinPassInfo);
            m_thinPassInfo->DestroyShaders();
        }

        UpdatePassInfo();
        UpdateDescriptorSets();
    }

    void ClusterVisResolvePass::Destroy()
    {
        m_preparedPassInfo = nullptr;
        m_preparedDebugMode = 0u;
        m_preparedThinResolve = false;
        m_lastGeometryVersion = ~0ull;
        m_lastDebugGeometryVersion = ~0ull;
        m_lastThinGeometryVersion = ~0ull;

        if (m_passInfo)
        {
            CommandBuffer::RetirePipelines(*m_passInfo);
            m_passInfo->DestroyShaders();
        }

        if (m_debugPassInfo)
        {
            CommandBuffer::RetirePipelines(*m_debugPassInfo);
            m_debugPassInfo->DestroyShaders();
            m_debugPassInfo.reset();
        }

        if (m_thinPassInfo)
        {
            CommandBuffer::RetirePipelines(*m_thinPassInfo);
            m_thinPassInfo->DestroyShaders();
            m_thinPassInfo.reset();
        }

        m_thinAttachments.clear();
        m_thinBuiltHasVelocity = false;
        m_thinBuiltHasSrm = false;
        m_thinBuiltHasAlbedo = false;
        m_visibility = nullptr;
        m_normal = nullptr;
        m_albedo = nullptr;
        m_srm = nullptr;
        m_velocity = nullptr;
        m_emissive = nullptr;
        m_transparency = nullptr;
        m_scene = nullptr;
    }
} // namespace pe
