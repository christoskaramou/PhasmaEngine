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
#include "RenderPasses/PassInfoUtils.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    namespace
    {
        // The debug view (0..5) takes bits 2 to 4.
        enum ResolveFlags : uint32_t
        {
            LinearColorFlag = 1u << 0u,
            OpenPBRFlag = 1u << 1u,
            StreamingFlag = 1u << 5u,
        };
        constexpr uint32_t kDebugViewShift = 2u;

        struct PushConstants_ClusterVisResolve
        {
            vec2 projJitter;
            vec2 prevProjJitter;
            uint32_t verticesOffset;
            uint32_t flags; // ResolveFlags
            uint32_t width;
            uint32_t height;
            uint32_t swQueueCapacity;
            uint32_t pagePoolIndexBase;
            uint32_t pageCount;
            float errorThresholdPx;
        };
        static_assert(sizeof(PushConstants_ClusterVisResolve) == 48,
                      "PushConstants_ClusterVisResolve must match ClusterVisResolve.hlsl");

        std::vector<Attachment> LoadAttachments(const std::vector<Image *> &targets)
        {
            std::vector<Attachment> attachments;
            for (Image *target : targets)
            {
                Attachment attachment{};
                attachment.image = target;
                attachment.loadOp = PE_LOAD_OP_LOAD;
                attachment.storeOp = PE_STORE_OP_STORE;
                attachments.push_back(attachment);
            }

            return attachments;
        }

        void ConfigureResolve(PassInfo &info,
                              const char *name,
                              const std::vector<Attachment> &attachments,
                              const std::vector<Define> &defines)
        {
            const std::string shader = Path::RuntimeAssets + "Shaders/Gbuffer/ClusterVisResolve.hlsl";
            info.name = name;
            info.pVertShader = Shader::Create({.sourcePath = shader,
                                               .entryPoint = "mainVS",
                                               .stage = PE_SHADER_STAGE_VERTEX,
                                               .defines = defines});
            info.pFragShader = Shader::Create({.sourcePath = shader,
                                               .entryPoint = "mainPS",
                                               .stage = PE_SHADER_STAGE_FRAGMENT,
                                               .defines = defines});
            info.dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
            info.cullMode = PE_CULL_MODE_NONE;
            info.depthTestEnable = false;
            info.depthWriteEnable = false;
            info.depthFormat = PE_FORMAT_UNDEFINED;
            info.colorFormats.clear();
            for (const Attachment &attachment : attachments)
                info.colorFormats.push_back(attachment.image->GetFormat());

            info.colorBlendAttachments.assign(info.colorFormats.size(), BlendState::Default);
            info.Update();
        }

        bool HasSceneBuffers(Scene &scene)
        {
            return scene.GetBuffer() && scene.GetMeshConstants() && scene.GetMaterialTable() &&
                   scene.GetMaterialByteBuffer();
        }

        bool IsGiReflectionsActive()
        {
            const auto &settings = Settings::Get<SceneSettings>();
            if (!settings.NeedsProbeTracing() || !settings.rt_reflections || !RHII.GetCaps().rayTracing)
                return false;

            Scene *scene = GetActiveScene();
            return scene && scene->GetTLAS() != nullptr;
        }
    } // namespace

    void ClusterVisResolvePass::Init()
    {
        m_visibility = RequireActiveSceneRendererHost().GetRenderTarget("visibility");
        m_targets.Acquire(false);

        m_full.passInfo = m_passInfo;
        m_full.attachments = LoadAttachments(m_targets.GetSurfaceTargets());
        m_debug.attachments = m_full.attachments;
        m_thin.attachments = LoadAttachments(GetThinTargets());
        m_attachments = m_full.attachments;

        UpdateDescriptorSets();
        m_prepared = nullptr;
        m_scene = nullptr;
    }

    ClusterVisResolvePass::ThinOutputs ClusterVisResolvePass::GetThinOutputs() const
    {
        // MaterialThin keeps the resolved AO of its pixels.
        Scene *scene = GetActiveScene();
        const bool materialX = SceneUsesOpenPBR() && scene && !scene->GetOpenPBRModules().empty();
        const bool giReflections = IsGiReflectionsActive();
        const bool ssr = ActivePostProcessProfile().ssr;

        return {.srm = materialX || giReflections || ssr, .albedo = ssr && !giReflections};
    }

    // In the MRT order of PS_OUTPUT_ClusterThin in ClusterVisResolve.hlsl.
    std::vector<Image *> ClusterVisResolvePass::GetThinTargets() const
    {
        std::vector<Image *> targets{m_targets.normal};
        if (m_targets.velocity)
            targets.push_back(m_targets.velocity);
        if (m_thinOutputs.srm)
            targets.push_back(m_targets.srm);
        if (m_thinOutputs.albedo)
            targets.push_back(m_targets.albedo);

        return targets;
    }

    void ClusterVisResolvePass::RebuildSurfaceResolve(Resolve &resolve, const char *name, std::vector<Define> defines)
    {
        if (!m_targets.velocity)
            defines.push_back({"GBUFFER_NO_VELOCITY", "1"});

        EnsurePassInfo(resolve.passInfo);
        resolve.attachments = LoadAttachments(m_targets.GetSurfaceTargets());
        resolve.lastGeometryVersion = ~0ull;
        ConfigureResolve(*resolve.passInfo, name, resolve.attachments, defines);
    }

    void ClusterVisResolvePass::RebuildThinResolve()
    {
        m_thinOutputs = GetThinOutputs();

        std::vector<Define> defines{{"CLUSTER_THIN_RESOLVE", "1"}};
        if (!m_targets.velocity)
            defines.push_back({"GBUFFER_NO_VELOCITY", "1"});
        if (m_thinOutputs.srm)
            defines.push_back({"CLUSTER_THIN_SRM", "1"});
        if (m_thinOutputs.albedo)
            defines.push_back({"CLUSTER_THIN_ALBEDO", "1"});

        EnsurePassInfo(m_thin.passInfo);
        m_thin.attachments = LoadAttachments(GetThinTargets());
        m_thin.lastGeometryVersion = ~0ull;
        ConfigureResolve(*m_thin.passInfo, "ClusterVisResolveThin_pipeline", m_thin.attachments, defines);
    }

    void ClusterVisResolvePass::UpdatePassInfo()
    {
        RebuildSurfaceResolve(m_full, "ClusterVisResolve_pipeline", {});

        if (m_debug.passInfo)
            RebuildSurfaceResolve(m_debug, "ClusterVisResolveDebug_pipeline", {{"CLUSTER_DEBUG_VIEW", "1"}});

        if (m_thin.passInfo)
            RebuildThinResolve();
    }

    void ClusterVisResolvePass::UpdateDescriptorSets()
    {
        for (Resolve *resolve : {&m_full, &m_debug, &m_thin})
            resolve->lastGeometryVersion = ~0ull;
    }

    std::vector<PassInfo *> ClusterVisResolvePass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> passInfos{m_passInfo.get()};
        for (const Resolve *resolve : {&m_debug, &m_thin})
        {
            if (resolve->passInfo)
                passInfos.push_back(resolve->passInfo.get());
        }

        return passInfos;
    }

    ClusterVisResolvePass::Resolve &ClusterVisResolvePass::SelectResolve()
    {
        if (Settings::Get<SceneSettings>().cluster_debug_mode != 0)
        {
            if (!m_debug.passInfo)
                RebuildSurfaceResolve(m_debug, "ClusterVisResolveDebug_pipeline", {{"CLUSTER_DEBUG_VIEW", "1"}});

            return m_debug;
        }

        if (!SceneUsesClusterDirectShading())
            return m_full;

        if (m_thinOutputs != GetThinOutputs())
            RetirePassInfo(m_thin.passInfo);

        if (!m_thin.passInfo)
            RebuildThinResolve();

        return m_thin;
    }

    void ClusterVisResolvePass::Update()
    {
        m_prepared = nullptr;

        Scene *scene = GetActiveScene();
        if (!scene || !m_visibility || !HasSceneBuffers(*scene))
            return;

        Resolve &resolve = SelectResolve();
        BindSampler(resolve, *scene);
        BindFrame(*resolve.passInfo, *scene, &resolve == &m_debug);
        m_prepared = &resolve;
    }

    void ClusterVisResolvePass::BindSampler(Resolve &resolve, Scene &scene)
    {
        if (scene.GetGeometryVersion() == resolve.lastGeometryVersion)
            return;

        resolve.lastGeometryVersion = scene.GetGeometryVersion();
        for (uint32_t slot = 0; slot < RHII.GetFrameSlotCount(); ++slot)
        {
            const auto &sets = resolve.passInfo->GetDescriptors(slot);
            if (sets.size() <= 1 || !sets[1] || !sets[1]->HasBinding(0))
                continue;

            sets[1]->SetSampler(0, scene.GetDefaultSampler());
            sets[1]->Update();
        }
    }

    void ClusterVisResolvePass::BindFrame(PassInfo &info, Scene &scene, bool debugView)
    {
        const uint32_t frame = RHII.GetFrameIndex();
        Descriptor &set = *GetFrameSet(info);
        const auto bindOrGeometry = [&](uint32_t binding, Buffer *buffer)
        {
            SetBufferIfBound(set, binding, buffer ? buffer : scene.GetBuffer());
        };

        set.SetImageView(0, m_visibility->GetSRV());
        bindOrGeometry(1, scene.GetBuffer());
        bindOrGeometry(2, scene.GetUniforms(frame));
        bindOrGeometry(3, scene.GetMeshConstants());
        bindOrGeometry(4, scene.GetMaterialTable());
        bindOrGeometry(5, scene.GetMaterialByteBuffer());
        bindOrGeometry(12, scene.GetClusterPositionBuffer());
        bindOrGeometry(13, scene.GetClusterAttributeBuffer());
        bindOrGeometry(15, scene.GetOpenPBRSkinningBinding(frame));

        if (debugView)
        {
            const bool occlusion = Settings::Get<SceneSettings>().occlusion_culling;
            bindOrGeometry(6, scene.GetClusterSwVisBuffer());
            bindOrGeometry(7, occlusion ? scene.GetClusterSwQueueA(frame) : scene.GetClusterSwQueue(frame));
            bindOrGeometry(8, scene.GetClusterBvhBuffer());
            bindOrGeometry(9, scene.GetClusterBuffer());
            bindOrGeometry(10, scene.GetClusterPageRefsBuffer());
            bindOrGeometry(11, scene.GetClusterPageTableBuffer());
            bindOrGeometry(14, scene.GetClusterSwQueueB(frame));
        }

        set.Update();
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
        for (const Attachment &attachment : (m_prepared ? *m_prepared : m_full).attachments)
        {
            if (attachment.image)
                builder.OutputColor(attachment.image, true);
        }
    }

    // The software raster resizes this buffer while the depth passes record, after Update bound the old one.
    void ClusterVisResolvePass::BindSwVisBuffer(PassInfo &info, Buffer *swVisBuffer)
    {
        constexpr uint32_t kSwVisBinding = 6;
        Descriptor *set = GetFrameSet(info);
        if (!set->HasBinding(kSwVisBinding))
            return;

        for (const auto &bound : set->GetBoundResources())
        {
            if (bound.binding == kSwVisBinding && !bound.buffers.empty() && bound.buffers[0] == swVisBuffer)
                return;
        }

        set->SetBuffer(kSwVisBinding, swVisBuffer);
        set->Update();
    }

    void ClusterVisResolvePass::ExecutePass(CommandBuffer *cmd)
    {
        if (!m_scene || m_scene->GetMeshCount() == 0 || !m_visibility || !m_prepared)
        {
            m_scene = nullptr;
            return;
        }

        const auto &settings = Settings::Get<SceneSettings>();
        const Camera &camera = *m_scene->GetActiveCamera();
        const bool debugView = m_prepared == &m_debug;
        const bool swRasterReady = m_scene->IsClusterSwRasterActive() && m_scene->GetClusterSwVisBuffer();

        PushConstants_ClusterVisResolve constants{};
        constants.projJitter = camera.GetProjJitter();
        constants.prevProjJitter = camera.GetPrevProjJitter();
        constants.verticesOffset = static_cast<uint32_t>(m_scene->GetVerticesOffset());
        constants.width = m_visibility->GetWidth();
        constants.height = m_visibility->GetHeight();
        constants.swQueueCapacity = swRasterReady ? m_scene->GetClusterSwQueueCapacity() : 0u;
        constants.pagePoolIndexBase = m_scene->GetClusterPagePoolIndexBase();
        constants.pageCount = m_scene->GetClusterPageCount();
        constants.errorThresholdPx = settings.cluster_error_pixels;
        if (SceneUsesLinearColor())
            constants.flags |= LinearColorFlag;
        if (SceneUsesOpenPBR())
            constants.flags |= OpenPBRFlag;
        if (m_scene->IsClusterStreamingActive())
            constants.flags |= StreamingFlag;
        if (debugView)
            constants.flags |= static_cast<uint32_t>(std::clamp(settings.cluster_debug_mode, 0, 5)) << kDebugViewShift;

        if (debugView && swRasterReady)
            BindSwVisBuffer(*m_prepared->passInfo, m_scene->GetClusterSwVisBuffer());

        std::vector<Attachment> &attachments = m_prepared->attachments;
        cmd->BeginPass(static_cast<uint32_t>(attachments.size()), attachments.data(), "ClusterVisResolvePass");
        cmd->SetViewport(0.f, 0.f, m_visibility->GetWidth_f(), m_visibility->GetHeight_f());
        cmd->SetScissor(0, 0, m_visibility->GetWidth(), m_visibility->GetHeight());
        cmd->BindPipeline(*m_prepared->passInfo);
        cmd->SetConstants(constants);
        cmd->PushConstants();
        cmd->Draw(3, 1, 0, 0);
        cmd->EndPass();

        m_scene = nullptr;
    }

    void ClusterVisResolvePass::Resize(uint32_t width, uint32_t height)
    {
        Init();

        // Update rebuilds the thin resolve when only its own outputs change.
        if (m_passInfo->colorFormats == m_targets.GetColorFormats())
            return;

        for (PassInfo *info : GetPassInfos())
        {
            CommandBuffer::RetirePipelines(*info);
            info->DestroyShaders();
        }

        UpdatePassInfo();
    }

    void ClusterVisResolvePass::Destroy()
    {
        RetirePassInfo(m_debug.passInfo);
        RetirePassInfo(m_thin.passInfo);
        if (m_passInfo)
        {
            CommandBuffer::RetirePipelines(*m_passInfo);
            m_passInfo->DestroyShaders();
        }

        for (Resolve *resolve : {&m_full, &m_debug, &m_thin})
            *resolve = {};

        m_targets = {};
        m_visibility = nullptr;
        m_prepared = nullptr;
        m_scene = nullptr;
    }
} // namespace pe
