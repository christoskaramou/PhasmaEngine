#include "AtmospherePass.h"
#include "API/Buffer.h"
#include "Render/SceneRenderTargets.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Camera/Camera.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Render/SceneRenderGraph.h"
#include "Render/SceneRendererHost.h"
#include "ShadowPass.h"
#include <chrono>

namespace pe
{
    struct AtmosphereData
    {
        mat4 inverse;
        mat4 vp;
        mat4 shadow;
        vec4 eye;
        vec4 sun;
        vec4 budgets;
        vec4 controls;
        vec4 viewDirection;
        mat4 previousVP;
    };

    void AtmospherePass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        m_viewportRT = rs->GetRenderTarget("viewport");
        m_depth = rs->GetDepthStencilTarget("depthStencil");
        m_frameImage = rs->CreateFSSampledImage(m_viewportRT);

        ImageDesc desc{};
        desc.width = 768;
        desc.height = 216;
        desc.format = PE_FORMAT_R16G16B16A16_SFLOAT;
        desc.usage = PE_IMAGE_USAGE_SAMPLED | PE_IMAGE_USAGE_COLOR_ATTACHMENT |
                     PE_IMAGE_USAGE_TRANSFER_SRC | PE_IMAGE_USAGE_TRANSFER_DST;
        desc.name = "SkyAerialLUT";
        m_atlas = Image::Create(desc);
        m_atlas->CreateRTV();
        m_atlas->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
        desc.name = "SkyHistory";
        m_history = Image::Create(desc);
        m_history->CreateSRV(PE_IMAGE_VIEW_TYPE_2D);
        m_valid = false;

        m_attachments.resize(1);
        m_attachments[0].image = m_viewportRT;
        m_attachments[0].loadOp = PE_LOAD_OP_LOAD;
        m_attachments[0].storeOp = PE_STORE_OP_STORE;
        m_uniforms.resize(RHII.GetFrameSlotCount());
    }

    void AtmospherePass::UpdatePassInfo()
    {
        for (auto *pass : GetPassInfos())
        {
            const bool scatter = pass == m_scatter.get();
            pass->name = scatter ? "SkyAerial" : "Atmosphere";
            pass->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Common/Quad.hlsl",
                                                .entryPoint = "mainVS",
                                                .stage = PE_SHADER_STAGE_VERTEX});
            pass->pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Atmosphere/Sky.hlsl",
                                                .entryPoint = scatter ? "scatterPS" : "mainPS",
                                                .stage = PE_SHADER_STAGE_FRAGMENT});
            pass->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
            pass->cullMode = PE_CULL_MODE_NONE;
            pass->depthTestEnable = false;
            pass->depthWriteEnable = false;
            pass->colorBlendAttachments = {BlendState::Default};
            pass->colorFormats = {scatter ? m_atlas->GetFormat() : m_viewportRT->GetFormat()};
            pass->Update();
        }
    }

    void AtmospherePass::CreateUniforms(CommandBuffer *cmd)
    {
        for (auto &uniform : m_uniforms)
        {
            uniform = Buffer::Create({
                .size = RHII.AlignUniform(sizeof(AtmosphereData)),
                .usage = PE_BUFFER_USAGE_UNIFORM_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = "SkyData",
            });
            uniform->Map();
            uniform->Zero();
            uniform->Flush();
            uniform->Unmap();
        }

        UpdateDescriptorSets();
    }

    void AtmospherePass::UpdateDescriptorSets()
    {
        for (uint32_t i = 0; i < m_uniforms.size(); ++i)
        {
            auto *resolve = m_passInfo->GetDescriptors(i)[0];
            resolve->SetBuffer(4, m_uniforms[i]);
            resolve->SetImageView(1, m_depth->GetSRV());
            resolve->SetImageView(2, m_frameImage->GetSRV());
            resolve->SetImageView(3, m_atlas->GetSRV());
            resolve->Update();

            auto *scatter = m_scatter->GetDescriptors(i)[0];
            scatter->SetBuffer(4, m_uniforms[i]);
            scatter->SetImageView(1, m_depth->GetSRV());
            scatter->SetImageView(2, m_history->GetSRV());
            scatter->SetImageView(3, m_depth->GetSRV());
            scatter->Update();
        }
    }

    static Image *SunDepth(mat4 &matrix)
    {
        auto *pass = GetGlobalComponent<ShadowPass>();
        if (!RequireActiveSceneRendererHost().IsPassEnabled(SceneRenderGraphPassId::Shadow) ||
            !pass || !pass->HasLiveResources() || !pass->GetCascadeCount())
        {
            return nullptr;
        }

        const auto last = pass->GetCascadeCount() - 1;
        matrix = pass->GetCascadeMatrix(last);
        return pass->GetResourceView().textures->at(last);
    }

    void AtmospherePass::DeclareInputs(RGBuilder &builder)
    {
        builder.Read(m_depth);

        mat4 unused;
        if (auto *map = SunDepth(unused))
            builder.Read(map);
    }

    void AtmospherePass::Update()
    {
    }

    int AtmospherePass::StepCount(int tier, int custom)
    {
        constexpr int steps[] = {1, 6, 12, 24};
        const auto quality = ResolveQualityTier(tier);
        if (quality == QualityTier::Custom)
            return std::clamp(custom, 1, 32);

        return steps[static_cast<int>(quality)];
    }

    // xyz points at the sun; w is 0 without a sun, whose sky is unlit.
    static vec4 SunDirection()
    {
        const auto &lights = GetActiveScene()->GetDirectionalLights();
        if (lights.empty() || lights.front().color.w <= 0.f)
            return vec4(0, 1, 0, 0);

        const auto &rotation = lights.front().rotation;
        return vec4(glm::quat(rotation.w, rotation.x, rotation.y, rotation.z) * vec3(0, 0, 1), 1.f);
    }

    static float SecondsSinceStart()
    {
        static const auto epoch = std::chrono::steady_clock::now();
        return std::chrono::duration<float>(std::chrono::steady_clock::now() - epoch).count();
    }

    AtmosphereData AtmospherePass::ResolveFrame(bool hasSunDepth) const
    {
        const Camera &camera = *GetActiveScene()->GetActiveCamera();
        const auto &gs = Settings::Get<SceneSettings>();
        const float parallelBit = camera.IsOrthographic() ? 1.f : 0.f;
        const float forwardDepthBit = gs.reverse_depth ? 0.f : 2.f;

        AtmosphereData data{};
        data.inverse = camera.GetInvViewProjection();
        data.vp = camera.GetViewProjection();
        data.eye = vec4(camera.GetPosition(), SecondsSinceStart());
        data.sun = SunDirection();
        data.budgets = vec4(gs.atmosphere ? StepCount(gs.atmosphere_quality, gs.atmosphere_steps) : 0,
                            gs.clouds ? StepCount(gs.clouds_quality, gs.clouds_steps) : 0,
                            gs.shafts ? StepCount(gs.shafts_quality, gs.shafts_steps) : 0,
                            hasSunDepth ? 1.f : 0.f);
        data.controls = vec4(gs.fog_density, gs.fog_start, std::clamp(gs.cloud_coverage, 0.f, 1.f), 0.f);
        data.viewDirection = vec4(camera.GetFront(), parallelBit + forwardDepthBit);
        data.previousVP = m_previous;
        return data;
    }

    // Compares this frame with the last one drawn, then remembers it for the next.
    AtmospherePass::HistoryUse AtmospherePass::AdvanceHistory(const AtmosphereData &data)
    {
        const Camera &camera = *GetActiveScene()->GetActiveCamera();
        const uint64_t frame = RHII.GetFrameCounter();
        const mat4 pose = camera.GetProjectionNoJitter() * camera.GetView();
        const vec3 position = camera.GetPosition();
        const vec3 front = camera.GetFront();
        const float coverage = data.controls.z;
        const auto generation = GetActiveScene()->GetGeneration();

        const bool sameSky = m_sun == data.sun &&
                             m_budgets == data.budgets &&
                             m_coverage == coverage &&
                             m_generation == generation;
        const bool sameView = m_valid && frame == m_frame + 1 && pose == m_previous;
        const bool turned = m_valid &&
                            frame == m_frame + 1 &&
                            m_position == position &&
                            dot(m_front, front) > 0.99f &&
                            !camera.IsOrthographic();

        m_position = position;
        m_front = front;
        m_sun = data.sun;
        m_budgets = data.budgets;
        m_coverage = coverage;
        m_generation = generation;
        m_previous = pose;
        m_frame = frame;

        if (!sameSky)
            return HistoryUse::None;

        if (sameView)
            return HistoryUse::SameView;

        return turned ? HistoryUse::Reproject : HistoryUse::None;
    }

    void AtmospherePass::ExecutePass(CommandBuffer *cmd)
    {
        mat4 sunMatrix{};
        Image *sunDepth = SunDepth(sunMatrix);
        AtmosphereData data = ResolveFrame(sunDepth != nullptr);
        data.shadow = sunMatrix;
        data.controls.w = static_cast<float>(AdvanceHistory(data));

        const auto slot = RHII.GetFrameIndex();
        BufferRange range{};
        range.data = &data;
        range.size = sizeof(data);
        m_uniforms[slot]->Copy(1, &range, false);

        auto *scatter = m_scatter->GetDescriptors(slot)[0];
        scatter->SetImageView(3, (sunDepth ? sunDepth : m_depth)->GetSRV());
        scatter->Update();

        DrawSky(cmd);
    }

    void AtmospherePass::DrawSky(CommandBuffer *cmd)
    {
        auto read = [cmd](Image *image)
        {
            ImageBarrierInfo barrier{};
            barrier.image = image;
            barrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barrier.stageFlags = PE_STAGE_FRAGMENT_SHADER;
            barrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;
            cmd->ImageBarrier(barrier);
        };

        cmd->CopyImage(m_viewportRT, m_frameImage);
        read(m_frameImage);
        read(m_history);

        auto target = m_attachments[0];
        target.image = m_atlas;
        target.loadOp = PE_LOAD_OP_CLEAR;
        cmd->BeginPass(1, &target, "SkyAerial");
        cmd->BindPipeline(*m_scatter);
        cmd->SetViewport(0.f, 0.f, m_atlas->GetWidth_f(), m_atlas->GetHeight_f());
        cmd->SetScissor(0, 0, m_atlas->GetWidth(), m_atlas->GetHeight());
        cmd->Draw(3, 1, 0, 0);
        cmd->EndPass();
        cmd->CopyImage(m_atlas, m_history);
        read(m_atlas);
        m_valid = true;

        cmd->BeginPass(1, m_attachments.data(), "Atmosphere");
        cmd->BindPipeline(*m_passInfo);
        cmd->SetViewport(0.f, 0.f, m_viewportRT->GetWidth_f(), m_viewportRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_viewportRT->GetWidth(), m_viewportRT->GetHeight());
        cmd->Draw(3, 1, 0, 0);
        cmd->EndPass();
    }

    void AtmospherePass::Resize(uint32_t width, uint32_t height)
    {
        Image::Destroy(m_frameImage);
        Image::Destroy(m_atlas);
        Image::Destroy(m_history);
        Init();
        UpdateDescriptorSets();
    }

    void AtmospherePass::Destroy()
    {
        Image::Destroy(m_frameImage);
        Image::Destroy(m_atlas);
        Image::Destroy(m_history);

        for (auto &uniform : m_uniforms)
            Buffer::Destroy(uniform);
    }
} // namespace pe
