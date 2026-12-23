#include "RenderPasses/ParticlePass.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Camera/Camera.h"
#include "Particles/ParticleManager.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Render/SceneRenderGraph.h"
#include "Render/SceneRenderTargets.h"
#include "Render/SceneRendererHost.h"
#include "RenderPasses/FullscreenPass.h"

namespace pe
{
    namespace
    {
        // Mirrors PerFrameData_Particle in Structures.hlsl. The spare .w components carry the depth conversion and the
        // target size.
        struct ParticleConstants
        {
            mat4 viewProjection;
            vec4 cameraRight;    // w: near plane; orthographic: world units per unit of depth
            vec4 cameraUp;       // w: target height, negative for linear emission
            vec4 cameraPosition; // w: target width, negative for an orthographic camera
            uint32_t firstParticle;
            uint32_t emitterCount;
            vec2 depthJitter;
        };
        static_assert(sizeof(ParticleConstants) == 128);

        constexpr uint32_t kCompactedDraw = UINT32_MAX; // firstParticle: take the index from the drawable list

        // World units per unit of orthographic depth. Matches Camera's stand-in for an infinite far plane.
        float OrthographicDepthRange(const Camera &camera)
        {
            const float nearPlane = camera.GetNearPlane();
            const float farPlane = camera.GetFarPlane();
            const bool finite = std::isfinite(farPlane) && farPlane > nearPlane && farPlane < FLT_MAX * 0.5f;
            return (finite ? farPlane : 1000.f) - nearPlane;
        }

        ParticleConstants MakeConstants(const Camera *camera, const Image &target, uint32_t emitterCount, bool emission)
        {
            ParticleConstants constants{};
            constants.emitterCount = emitterCount;
            constants.cameraPosition.w = target.GetWidth_f();
            constants.cameraUp.w = emission ? -target.GetHeight_f() : target.GetHeight_f();
            if (!camera)
                return constants;

            // Both blend modes composite after temporal history is written.
            constants.viewProjection = camera->GetProjectionNoJitter() * camera->GetView();
            constants.depthJitter = camera->GetProjJitter() * 0.5f;
            constants.cameraRight = vec4(camera->GetRight(), camera->GetNearPlane());
            constants.cameraUp = vec4(camera->GetUp(), constants.cameraUp.w);
            constants.cameraPosition = vec4(camera->GetPosition(), constants.cameraPosition.w);
            if (camera->IsOrthographic())
            {
                const float direction = Settings::Get<SceneSettings>().reverse_depth ? 1.f : -1.f;
                constants.cameraRight.w = OrthographicDepthRange(*camera) * direction;
                constants.cameraPosition.w = -constants.cameraPosition.w;
            }

            return constants;
        }

        void WaitForSimulation(CommandBuffer *cmd, Buffer *particles, Buffer *indices, Buffer *args)
        {
            BufferBarrierInfo barrier{};
            barrier.stageMask = PE_STAGE_VERTEX_SHADER;
            barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
            barrier.buffer = particles;
            barrier.size = PE_WHOLE_SIZE;
            cmd->BufferBarrier(barrier);

            if (!indices)
                return;

            barrier.buffer = indices;
            cmd->BufferBarrier(barrier);

            barrier.buffer = args;
            barrier.stageMask = PE_STAGE_DRAW_INDIRECT;
            barrier.accessMask = PE_ACCESS_INDIRECT_COMMAND_READ;
            cmd->BufferBarrier(barrier);
        }

        bool CanDrawCompacted(const ParticleManager &particles, const Buffer *indices, const Buffer *args)
        {
            const size_t count = particles.GetParticleCount();
            return particles.HasCompactedDraw() &&
                   indices &&
                   count <= UINT32_MAX / 6 &&
                   indices->Size() / sizeof(uint32_t) >= count &&
                   args &&
                   args->Size() >= PE_DRAW_INDIRECT_COMMAND_SIZE;
        }
    } // namespace

    ParticlePass::~ParticlePass()
    {
        Destroy();
    }

    bool ParticlePass::UsesEmissionTarget() const
    {
        using Pass = SceneRenderGraphPassId;
        if (!SceneUsesHDR() || !RequireActiveSceneRendererHost().IsPassEnabled(Pass::Tonemap))
            return false;

        // Saved orders can be rejected at compile time. Follow the actual graph, not the saved values.
        if (!m_orderGraph)
            return true;

        uint32_t particle = UINT32_MAX;
        uint32_t tonemap = 0;
        for (const auto &pass : m_orderGraph->GetPasses())
        {
            if (pass.id == static_cast<RenderGraph::PassID>(Pass::Particle))
                particle = pass.order;
            if (pass.id == static_cast<RenderGraph::PassID>(Pass::Tonemap) && pass.component)
                tonemap = pass.order;
        }

        return particle < tonemap;
    }

    void ParticlePass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_attachments.resize(1);
        m_emission = SceneUsesHDR();
        m_attachments[0].image = rs->GetRenderTarget(m_emission ? "hdrDisplay" : "display");
        m_attachments[0].loadOp = PE_LOAD_OP_LOAD;
        m_attachments[0].storeOp = PE_STORE_OP_STORE;

        Image *display = m_attachments[0].image;
        Image *depth = rs->GetDepthStencilTarget("depthStencil");
        if (!m_emission || !depth || !display)
            return;

        if (depth->GetWidth() >= display->GetWidth() || depth->GetHeight() >= display->GetHeight())
            return;

        ImageDesc desc{};
        desc.name = "ParticleEmission";
        desc.format = display->GetFormat();
        desc.width = depth->GetWidth();
        desc.height = depth->GetHeight();
        desc.usage = PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_COLOR_ATTACHMENT;
        m_reduced = Image::Create(desc);
        m_reduced->CreateRTV();
        m_reduced->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
    }

    void ParticlePass::UpdatePassInfo()
    {
        // Scene-depth rejection and soft intersection fade happen in the fragment shader.
        m_passInfo->name = "ParticleGraphicsPipeline";
        m_passInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Particle/ParticleVS.hlsl",
                                                  .entryPoint = "mainVS",
                                                  .stage = PE_SHADER_STAGE_VERTEX});
        m_passInfo->pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Particle/ParticlePS.hlsl",
                                                  .entryPoint = "mainPS",
                                                  .stage = PE_SHADER_STAGE_FRAGMENT});
        m_passInfo->cullMode = PE_CULL_MODE_NONE;
        m_passInfo->blendEnable = true;
        m_passInfo->colorBlendAttachments = {m_emission ? BlendState::AdditiveAlpha : BlendState::ParticlesBlend};
        m_passInfo->colorFormats = {m_attachments[0].image->GetFormat()};
        m_passInfo->depthTestEnable = false;
        m_passInfo->depthWriteEnable = false;
        m_passInfo->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        m_passInfo->Update();

        if (!m_resolveInfo)
            m_resolveInfo = std::make_shared<PassInfo>();

        m_resolveInfo->blendEnable = true;
        ConfigureFullscreenPass(*m_resolveInfo,
                                "ParticleResolve",
                                Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Particle/ParticleResolvePS.hlsl",
                                                .entryPoint = "mainPS",
                                                .stage = PE_SHADER_STAGE_FRAGMENT}),
                                m_passInfo->colorFormats[0],
                                BlendState::AdditiveAlpha);
    }

    void ParticlePass::CreateUniforms(CommandBuffer *cmd)
    {
        if (ParticleManager *pm = RequireActiveSceneRendererHost().GetScene().GetParticleManager())
            pm->InitTextures(cmd);

        UpdateDescriptorSets();
    }

    void ParticlePass::UpdateDescriptorSets()
    {
        SceneRendererHost &host = RequireActiveSceneRendererHost();
        ParticleManager *pm = host.GetScene().GetParticleManager();
        Buffer *particles = pm ? pm->GetParticleBuffer() : nullptr;
        if (!particles)
            return;

        std::vector<ImageView *> textures;
        textures.reserve(pm->GetTextures().size());
        for (Image *texture : pm->GetTextures())
            textures.push_back(texture->GetSRV());

        Image *depth = host.GetDepthStencilTarget("depthStencil");
        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
        {
            const auto &descriptors = m_passInfo->GetDescriptors(i);
            if (descriptors.size() < 2 || !descriptors[0] || !descriptors[1])
                continue;

            descriptors[0]->SetBuffer(0, particles);
            descriptors[0]->SetBuffer(2, particles);
            if (Buffer *emitters = pm->GetEmitterBuffer(i))
                descriptors[0]->SetBuffer(1, emitters);

            descriptors[0]->Update();

            if (textures.empty())
                continue;

            // One array at binding 0, or on the web (ParticlePS.hlsl) texture k at binding 20 + k.
            if (descriptors[1]->HasBinding(0))
            {
                descriptors[1]->SetImageViews(0, textures);
            }
            else
            {
                for (size_t k = 0; k < textures.size(); k++)
                    descriptors[1]->SetImageView(static_cast<uint32_t>(20 + k), textures[k]);
            }

            descriptors[1]->SetSampler(1, pm->GetSampler());
            if (depth)
                descriptors[1]->SetImageView(16, depth->GetSRV());

            descriptors[1]->Update();
        }
    }

    void ParticlePass::Update()
    {
        ParticleManager *pm = m_scene ? m_scene->GetParticleManager() : nullptr;
        if (!pm)
            return;

        const bool buffersChanged = pm->GetBufferVersion() > m_lastBufferVersion;
        if (!pm->HasTextureChanged() && !buffersChanged)
            return;

        UpdateDescriptorSets();
        pm->ResetTextureChanged();
        m_lastBufferVersion = pm->GetBufferVersion();
    }

    void ParticlePass::DeclareInputs(RGBuilder &builder)
    {
        if (Scene *scene = GetActiveScene(); scene && scene->GetParticleManager())
        {
            auto *pm = scene->GetParticleManager();
            builder.ReadBuffer(pm->GetParticleBuffer());
            if (pm->GetParticleBuffer())
            {
                const uint32_t frame = RHII.GetFrameIndex();
                builder.ReadBuffer(pm->GetDrawableIndices(frame));
                builder.ReadBuffer(pm->GetParticleDrawArgs(frame));
            }

            if (!pm->GetSimulationRanges().empty())
                builder.Read(RequireActiveSceneRendererHost().GetDepthStencilTarget("depthStencil"));
        }
    }

    void ParticlePass::DeclareOutputs(RGBuilder &builder)
    {
        // Resolve display again for direct presentation; the swapchain image changes each frame.
        auto &host = RequireActiveSceneRendererHost();
        if (m_attachments.empty())
            return;

        m_emission = UsesEmissionTarget();
        m_attachments[0].image = host.GetRenderTarget(m_emission ? "hdrDisplay" : "display");
        IRenderPassComponent::DeclareOutputs(builder);
    }

    void ParticlePass::ExecutePass(CommandBuffer *cmd)
    {
        ParticleManager *pm = m_scene ? m_scene->GetParticleManager() : nullptr;
        if (!cmd || !pm || pm->GetSimulationRanges().empty())
            return;

        Image *display = m_attachments[0].image;
        Image *depth = RequireActiveSceneRendererHost().GetDepthStencilTarget("depthStencil");
        if (!depth || !display || !display->GetWidth() || !display->GetHeight())
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        Buffer *particles = pm->GetParticleBuffer();
        Buffer *emitters = particles ? pm->PrepareEmitterBufferForFrame(frame) : nullptr;
        const auto &descriptors = m_passInfo->GetDescriptors(frame);
        if (!emitters || descriptors.size() < 2 || !descriptors[0] || !descriptors[1])
            return;

        Buffer *indices = pm->GetDrawableIndices(frame);
        Buffer *args = pm->GetParticleDrawArgs(frame);
        const bool compact = CanDrawCompacted(*pm, indices, args);

        descriptors[0]->SetBuffer(0, particles);
        descriptors[0]->SetBuffer(1, emitters);
        // Direct draws leave binding 2 unread, but still need a valid read-only storage view.
        descriptors[0]->SetBuffer(2, compact ? indices : particles);
        descriptors[0]->Update();

        descriptors[1]->SetImageView(16, depth->GetSRV());
        descriptors[1]->Update();

        SyncOutputState(display->GetFormat());
        WaitForSimulation(cmd, particles, compact ? indices : nullptr, args);

        const bool reduced = m_emission &&
                             m_reduced &&
                             m_reduced->GetFormat() == display->GetFormat() &&
                             m_resolveInfo->colorFormats[0] == display->GetFormat();

        Attachment target = m_attachments[0];
        if (reduced)
        {
            target.image = m_reduced;
            target.loadOp = PE_LOAD_OP_CLEAR;
        }

        const Camera *camera = m_scene->GetActiveCamera();
        ParticleConstants constants = MakeConstants(camera, *target.image, pm->GetEmitterCount(), m_emission);

        cmd->BeginPass(1, &target, "ParticlePass");
        cmd->BindPipeline(*m_passInfo);
        cmd->SetViewport(0.f, 0.f, target.image->GetWidth_f(), target.image->GetHeight_f());
        cmd->SetScissor(0, 0, target.image->GetWidth(), target.image->GetHeight());

        if (compact)
        {
            constants.firstParticle = kCompactedDraw;
            cmd->SetConstants(constants);
            cmd->PushConstants();
            cmd->DrawIndirect(args, 0, 1);
        }
        else
        {
            for (const auto &range : pm->GetSimulationRanges())
            {
                constants.firstParticle = range.first;
                cmd->SetConstants(constants);
                cmd->PushConstants();
                cmd->Draw(range.count * 6, 1, 0, 0);
            }
        }

        cmd->EndPass();

        if (reduced)
            ResolveEmission(cmd, depth, camera);
    }

    // The target alternates between hdrDisplay (additive emission) and display (screen blend) with HDR and pass order.
    void ParticlePass::SyncOutputState(::PeFormat format)
    {
        const BlendState &blend = m_emission ? BlendState::AdditiveAlpha : BlendState::ParticlesBlend;
        BlendState &currentBlend = m_passInfo->colorBlendAttachments[0];
        if (currentBlend.srcColorBlendFactor == blend.srcColorBlendFactor && m_passInfo->colorFormats[0] == format)
            return;

        CommandBuffer::RetirePipelines(*m_passInfo);
        m_passInfo->colorFormats[0] = format;
        currentBlend = blend;
        // Only fixed-function state changed. Rehash without re-reflecting descriptors still in flight.
        static_cast<Hashable &>(*m_passInfo).UpdateHash();
    }

    void ParticlePass::ResolveEmission(CommandBuffer *cmd, Image *depth, const Camera *camera)
    {
        // Mirrors ResolveParams in ParticleResolvePS.hlsl.
        struct ResolveConstants
        {
            vec2 jitter;
            float relativeTolerance;
            float absoluteTolerance;
        } constants{vec2(0.f), 0.03f, 0.f};

        if (camera)
            constants.jitter = camera->GetProjJitter() * 0.5f;

        // Orthographic depth is linear over the whole range, so a share of it would span many world units.
        if (camera && camera->IsOrthographic())
        {
            constexpr float kWorldTolerance = 0.3f;
            constants.relativeTolerance = 0.f;
            constants.absoluteTolerance = kWorldTolerance / OrthographicDepthRange(*camera);
        }

        MakeSampleable(cmd, m_reduced, PE_STAGE_FRAGMENT_SHADER);

        Descriptor *set = m_resolveInfo->GetDescriptors(RHII.GetFrameIndex())[0];
        set->SetImageView(0, m_reduced->GetSRV());
        set->SetImageView(1, depth->GetSRV());
        set->Update();

        cmd->BeginPass(1, m_attachments.data(), "ParticleResolve");
        cmd->BindPipeline(*m_resolveInfo);
        cmd->SetConstants(constants);
        cmd->PushConstants();
        DrawFullscreen(cmd, *m_attachments[0].image);
        cmd->EndPass();
    }

    std::vector<PassInfo *> ParticlePass::GetPassInfos() noexcept
    {
        std::vector<PassInfo *> infos{m_passInfo.get()};
        if (m_resolveInfo)
            infos.push_back(m_resolveInfo.get());

        return infos;
    }

    void ParticlePass::Resize(uint32_t width, uint32_t height)
    {
        Image::Destroy(m_reduced);
        Init();
        UpdateDescriptorSets();
    }

    void ParticlePass::Destroy()
    {
        Image::Destroy(m_reduced);
        if (!m_resolveInfo)
            return;

        Shader::Destroy(m_resolveInfo->pVertShader);
        Shader::Destroy(m_resolveInfo->pFragShader);
        m_resolveInfo.reset();
    }
} // namespace pe
