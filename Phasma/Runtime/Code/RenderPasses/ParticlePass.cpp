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

namespace pe
{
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
        m_passInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Particle/ParticleVS.hlsl", .entryPoint = "mainVS", .stage = PE_SHADER_STAGE_VERTEX, .defines = std::vector<Define>{}});
        m_passInfo->pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Particle/ParticlePS.hlsl", .entryPoint = "mainPS", .stage = PE_SHADER_STAGE_FRAGMENT, .defines = std::vector<Define>{}});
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

        m_resolveInfo->name = "ParticleResolve";
        m_resolveInfo->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Common/Quad.hlsl",
                                                     .entryPoint = "mainVS",
                                                     .stage = PE_SHADER_STAGE_VERTEX,
                                                     .defines = std::vector<Define>{}});
        m_resolveInfo->pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Particle/ParticleResolvePS.hlsl",
                                                     .entryPoint = "mainPS",
                                                     .stage = PE_SHADER_STAGE_FRAGMENT,
                                                     .defines = std::vector<Define>{}});
        m_resolveInfo->cullMode = PE_CULL_MODE_NONE;
        m_resolveInfo->blendEnable = true;
        m_resolveInfo->colorBlendAttachments = {BlendState::AdditiveAlpha};
        m_resolveInfo->colorFormats = m_passInfo->colorFormats;
        m_resolveInfo->depthTestEnable = false;
        m_resolveInfo->depthWriteEnable = false;
        m_resolveInfo->dynamicStates = m_passInfo->dynamicStates;
        m_resolveInfo->Update();
    }

    void ParticlePass::CreateUniforms(CommandBuffer *cmd)
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();
        Scene &scene = rs->GetScene();
        if (scene.GetParticleManager())
        {
            scene.GetParticleManager()->InitTextures(cmd);
        }

        UpdateDescriptorSets();
    }

    void ParticlePass::UpdateDescriptorSets()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();
        Scene &scene = rs->GetScene();
        if (!scene.GetParticleManager())
            return;

        Buffer *particleBuffer = scene.GetParticleManager()->GetParticleBuffer();
        if (!particleBuffer)
            return;

        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
        {
            auto &descriptors = m_passInfo->GetDescriptors(i);
            if (descriptors.size() < 2 || !descriptors[0] || !descriptors[1])
                continue;

            descriptors[0]->SetBuffer(0, particleBuffer);
            descriptors[0]->SetBuffer(2, particleBuffer);

            if (Buffer *emitterBuffer = scene.GetParticleManager()->GetEmitterBuffer(i))
                descriptors[0]->SetBuffer(1, emitterBuffer);

            descriptors[0]->Update();

            auto *pm = scene.GetParticleManager();
            const auto &textures = pm->GetTextures();
            if (!textures.empty())
            {
                std::vector<ImageView *> views;
                for (auto *img : textures)
                    views.push_back(img->GetSRV());
                // One array at binding 0, or on the web (ParticlePS.hlsl) texture k at binding 20 + k.
                if (descriptors[1]->HasBinding(0))
                {
                    descriptors[1]->SetImageViews(0, views);
                }
                else
                {
                    for (size_t k = 0; k < views.size(); k++)
                        descriptors[1]->SetImageView(static_cast<uint32_t>(20 + k), views[k]);
                }

                descriptors[1]->SetSampler(1, pm->GetSampler());
                if (Image *depth = rs->GetDepthStencilTarget("depthStencil"))
                    descriptors[1]->SetImageView(16, depth->GetSRV());
                descriptors[1]->Update();
            }
        }
    }

    void ParticlePass::Update()
    {
        if (m_scene && m_scene->GetParticleManager())
        {
            if (m_scene->GetParticleManager()->HasTextureChanged())
            {
                UpdateDescriptorSets();
                m_scene->GetParticleManager()->ResetTextureChanged();
            }

            if (m_scene->GetParticleManager()->GetBufferVersion() > m_lastBufferVersion)
            {
                UpdateDescriptorSets();
                m_lastBufferVersion = m_scene->GetParticleManager()->GetBufferVersion();
            }
        }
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
        auto *pm = m_scene ? m_scene->GetParticleManager() : nullptr;
        if (!cmd || !pm || pm->GetSimulationRanges().empty())
            return;

        Image *display = m_attachments[0].image;
        if (!display || !display->GetWidth() || !display->GetHeight())
            return;

        Buffer *particleBuffer = m_scene->GetParticleManager()->GetParticleBuffer();
        if (!particleBuffer)
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        Buffer *emitterBuffer = m_scene->GetParticleManager()->PrepareEmitterBufferForFrame(frame);
        if (!emitterBuffer)
            return;

        auto &descriptors = m_passInfo->GetDescriptors(frame);
        Image *depth = RequireActiveSceneRendererHost().GetDepthStencilTarget("depthStencil");
        if (!depth || descriptors.size() < 2 || !descriptors[0] || !descriptors[1])
            return;

        Buffer *indices = pm->GetDrawableIndices(frame);
        Buffer *args = pm->GetParticleDrawArgs(frame);
        const uint32_t capacity = pm->GetParticleCount();
        const bool validIndices = indices && capacity <= UINT32_MAX / 6 && indices->Size() / sizeof(uint32_t) >= capacity;
        const bool validArgs = args && args->Size() >= PE_DRAW_INDIRECT_COMMAND_SIZE;
        const bool compact = pm->HasCompactedDraw() && validIndices && validArgs;

        descriptors[0]->SetBuffer(0, particleBuffer);
        descriptors[0]->SetBuffer(1, emitterBuffer);
        // Direct draws leave binding 2 unread, but still need a valid read-only storage view.
        descriptors[0]->SetBuffer(2, compact ? indices : particleBuffer);
        descriptors[0]->Update();

        descriptors[1]->SetImageView(16, depth->GetSRV());
        descriptors[1]->Update();

        const bool emission = m_emission;
        const auto &blend = emission ? BlendState::AdditiveAlpha : BlendState::ParticlesBlend;
        auto &currentBlend = m_passInfo->colorBlendAttachments[0];
        if (currentBlend.srcColorBlendFactor != blend.srcColorBlendFactor ||
            m_passInfo->colorFormats[0] != display->GetFormat())
        {
            CommandBuffer::RetirePipelines(*m_passInfo);
            m_passInfo->colorFormats[0] = display->GetFormat();
            currentBlend = blend;
            // Only fixed-function state changed. Rehash without re-reflecting descriptors still in flight.
            static_cast<Hashable &>(*m_passInfo).UpdateHash();
        }

        // 1. Barrier: Wait for Compute Write to finish before Vertex Read
        BufferBarrierInfo barrier{};
        barrier.stageMask = PE_STAGE_VERTEX_SHADER;
        barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
        barrier.buffer = particleBuffer;
        barrier.size = PE_WHOLE_SIZE;
        cmd->BufferBarrier(barrier);

        if (compact)
        {
            barrier.buffer = indices;
            cmd->BufferBarrier(barrier);

            barrier.buffer = args;
            barrier.stageMask = PE_STAGE_DRAW_INDIRECT;
            barrier.accessMask = PE_ACCESS_INDIRECT_COMMAND_READ;
            cmd->BufferBarrier(barrier);
        }

        struct PushConstants
        {
            mat4 viewProjection;
            vec4 cameraRight;
            vec4 cameraUp;
            vec4 cameraPosition;
            uint32_t firstParticle;
            uint32_t emitterCount;
            vec2 depthJitter;
        } pc{};
        static_assert(sizeof(PushConstants) == 128);

        Camera *camera = m_scene->GetActiveCamera();
        if (camera)
        {
            // Both blend modes composite after temporal history is written.
            pc.viewProjection = camera->GetProjectionNoJitter() * camera->GetView();
            pc.depthJitter = camera->GetProjJitter() * 0.5f;
            pc.cameraRight = vec4(camera->GetRight(), 0.0f);
            pc.cameraUp = vec4(camera->GetUp(), 0.0f);
            pc.cameraPosition = vec4(camera->GetPosition(), 1.0f);
        }
        const bool reduced = emission && m_reduced && display->GetFormat() == m_resolveInfo->colorFormats[0] &&
                             m_reduced->GetFormat() == display->GetFormat();
        Image *image = reduced ? m_reduced : display;

        // Spare .w components carry depth conversion and output resolution without growing the push constants.
        pc.cameraPosition.w = image->GetWidth_f();
        pc.cameraUp.w = image->GetHeight_f();
        if (camera)
        {
            pc.cameraRight.w = camera->GetNearPlane();
            if (camera->IsOrthographic())
            {
                const float farPlane = std::isfinite(camera->GetFarPlane()) && camera->GetFarPlane() > camera->GetNearPlane() &&
                                               camera->GetFarPlane() < FLT_MAX * 0.5f
                                           ? camera->GetFarPlane()
                                           : 1000.f;
                pc.cameraPosition.w = -pc.cameraPosition.w;
                pc.cameraRight.w = (farPlane - camera->GetNearPlane()) * (Settings::Get<SceneSettings>().reverse_depth ? 1.f : -1.f);
            }
        }

        // Negative height marks linear emission; negative width already denotes orthographic depth.
        if (emission)
            pc.cameraUp.w = -pc.cameraUp.w;

        pc.emitterCount = pm->GetEmitterCount();

        Attachment target = m_attachments[0];
        target.image = image;
        if (reduced)
            target.loadOp = PE_LOAD_OP_CLEAR;

        cmd->BeginPass(1, &target, "ParticlePass");
        cmd->BindPipeline(*m_passInfo);

        // Dynamic Viewport & Scissor
        cmd->SetViewport(0.0f, 0.0f, image->GetWidth_f(), image->GetHeight_f());
        cmd->SetScissor(0, 0, image->GetWidth(), image->GetHeight());

        if (compact)
        {
            pc.firstParticle = UINT32_MAX;
            cmd->SetConstants(pc);
            cmd->PushConstants();
            cmd->DrawIndirect(args, 0, 1);
        }
        else
        {
            for (const auto &range : pm->GetSimulationRanges())
            {
                pc.firstParticle = range.first;
                cmd->SetConstants(pc);
                cmd->PushConstants();
                cmd->Draw(range.count * 6, 1, 0, 0);
            }
        }

        cmd->EndPass();

        if (reduced)
            ResolveEmission(cmd, depth, pc.depthJitter);
    }

    void ParticlePass::ResolveEmission(CommandBuffer *cmd, Image *depth, const vec2 &jitter)
    {
        ImageBarrierInfo barrier{};
        barrier.image = m_reduced;
        barrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.stageFlags = PE_STAGE_FRAGMENT_SHADER;
        barrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;
        cmd->ImageBarrier(barrier);

        auto *set = m_resolveInfo->GetDescriptors(RHII.GetFrameIndex())[0];
        set->SetImageView(0, m_reduced->GetSRV());
        set->SetImageView(1, depth->GetSRV());
        set->Update();

        Image *display = m_attachments[0].image;
        cmd->BeginPass(1, m_attachments.data(), "ParticleResolve");
        cmd->BindPipeline(*m_resolveInfo);
        cmd->SetViewport(0.f, 0.f, display->GetWidth_f(), display->GetHeight_f());
        cmd->SetScissor(0, 0, display->GetWidth(), display->GetHeight());
        cmd->SetConstantAt(0, jitter);
        cmd->PushConstants();
        cmd->Draw(3, 1, 0, 0);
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
