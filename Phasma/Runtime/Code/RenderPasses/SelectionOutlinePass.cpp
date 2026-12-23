#include "SelectionOutlinePass.h"
#include "Render/SceneRenderTargets.h"
#include "DepthPass.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Render/SceneRendererHost.h"
#include "RenderPasses/FullscreenPass.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    namespace
    {
        constexpr uint32_t kSelectedBucket = 4; // CullingCS counter slot of the selected draws

        // Mirrors PushConstants_SelectionOutline in Structures.hlsl.
        struct PushConstants_SelectionOutline
        {
            vec4 color;
            vec4 params0; // x/y = mask texel size, z = solid thickness px, w = inner fade px
            vec4 params1; // x = outer fade px, yz = display pixels per mask texel
        };
    } // namespace

    void SelectionOutlinePass::Init()
    {
        SceneRendererHost *rs = &RequireActiveSceneRendererHost();

        // Composite into the pre-TAA "viewport" color target (not "display"): scheduled before TAA so
        // the temporal resolve de-jitters the outline along with the scene, and the mask (render-scale)
        // matches this target 1:1.
        m_colorRT = rs->GetRenderTarget("viewport");
        m_maskRT = rs->GetRenderTarget("selectionMask");
        if (!m_maskRT)
            m_maskRT = rs->CreateRenderTarget("selectionMask", PE_FORMAT_R8_UNORM);
        m_scene = nullptr;

        m_attachments.resize(1);
        m_attachments[0] = {};
        m_attachments[0].image = m_colorRT;
        m_attachments[0].loadOp = PE_LOAD_OP_LOAD;
        m_attachments[0].storeOp = PE_STORE_OP_STORE;

        if (!m_passInfoMask)
            m_passInfoMask = std::make_shared<PassInfo>();
    }

    void SelectionOutlinePass::UpdatePassInfo()
    {
        // Mask pipeline: draw selected silhouettes into R8, no depth (x-ray), overwrite.
        m_passInfoMask->name = "SelectionOutlineMask_pipeline";
        m_passInfoMask->pVertShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Depth/DepthVS.hlsl",
                                                      .entryPoint = "mainVS",
                                                      .stage = PE_SHADER_STAGE_VERTEX,
                                                      .defines = std::vector<Define>{}});
        m_passInfoMask->pFragShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Outline/OutlineMaskPS.hlsl",
                                                      .entryPoint = "mainPS",
                                                      .stage = PE_SHADER_STAGE_FRAGMENT,
                                                      .defines = std::vector<Define>{}});
        m_passInfoMask->dynamicStates = {PE_DYNAMIC_STATE_VIEWPORT, PE_DYNAMIC_STATE_SCISSOR};
        m_passInfoMask->cullMode = PE_CULL_MODE_NONE;
        m_passInfoMask->colorBlendAttachments = {BlendState::Default};
        m_passInfoMask->colorFormats = {m_maskRT->GetFormat()};
        m_passInfoMask->depthTestEnable = false;
        m_passInfoMask->depthWriteEnable = false;
        m_passInfoMask->stencilTestEnable = false;
        m_passInfoMask->Update();

        // Composite pipeline: fullscreen, sample mask, alpha-blend outline over the viewport.
        m_passInfo->blendEnable = true;
        ConfigureFullscreenPass(*m_passInfo,
                                "SelectionOutlineComposite_pipeline",
                                Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Outline/OutlineCompositePS.hlsl",
                                                .entryPoint = "mainPS",
                                                .stage = PE_SHADER_STAGE_FRAGMENT}),
                                m_colorRT->GetFormat());
    }

    void SelectionOutlinePass::UpdateDescriptorSets()
    {
        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
        {
            const auto &sets = m_passInfo->GetDescriptors(i);
            if (sets.empty() || !sets[0])
                continue;
            sets[0]->SetImageView(0, m_maskRT->GetSRV(), m_maskRT->GetSampler());
            sets[0]->Update();
        }
    }

    void SelectionOutlinePass::Update()
    {
        if (!m_passInfoMask)
            return;

        Scene &scene = *GetActiveScene();
        if (scene.GetMeshCount() == 0)
            return;
        if (!Settings::Get<SceneSettings>().selection_outline || !scene.HasSelectedRenderableMeshes())
            return;

        uint32_t frame = RHII.GetFrameIndex();
        const auto &sets = m_passInfoMask->GetDescriptors(frame);
        if (sets.empty() || !sets[0])
            return;

        sets[0]->SetBuffer(0, scene.GetUniforms(frame));
        sets[0]->SetBuffer(1, scene.GetMeshConstants());
        sets[0]->Update();
    }

    void SelectionOutlinePass::DeclareInputs(RGBuilder &builder)
    {
        if (Scene *scene = GetActiveScene())
            builder.ReadBuffer(scene->GetCullingCountersBuffer(RHII.GetFrameIndex()));
    }

    void SelectionOutlinePass::ExecutePass(CommandBuffer *cmd)
    {
        PE_ERROR_IF(m_scene == nullptr, "Scene was not set");
        Scene *scene = m_scene;
        m_scene = nullptr;

        const SceneSettings &gs = Settings::Get<SceneSettings>();
        if (!gs.selection_outline || scene->GetMeshCount() == 0 || !scene->HasSelectedRenderableMeshes())
            return;

        cmd->BeginDebugRegion("SelectionOutline");
        DrawMask(cmd, *scene);
        MakeSampleable(cmd, m_maskRT, PE_STAGE_FRAGMENT_SHADER);
        CompositeOutline(cmd, gs);
        cmd->EndDebugRegion();
    }

    void SelectionOutlinePass::DrawMask(CommandBuffer *cmd, Scene &scene)
    {
        const uint32_t frame = RHII.GetFrameIndex();
        PushConstants_DepthPass constants{};
        constants.jointsCount = static_cast<uint32_t>(scene.GetMaxJointCount());

        Attachment mask{};
        mask.image = m_maskRT;
        mask.loadOp = PE_LOAD_OP_CLEAR;
        mask.storeOp = PE_STORE_OP_STORE;

        cmd->BeginPass(1, &mask, "SelectionOutlineMask");
        cmd->SetViewport(0.f, 0.f, m_maskRT->GetWidth_f(), m_maskRT->GetHeight_f());
        cmd->SetScissor(0, 0, m_maskRT->GetWidth(), m_maskRT->GetHeight());
        cmd->BindPipeline(*m_passInfoMask);
        cmd->BindIndexBuffer(scene.GetBuffer(), 0);
        cmd->BindVertexBuffer(scene.GetBuffer(), scene.GetPositionsOffset());
        scene.BindDrawIdBuffer(cmd);
        cmd->SetConstants(constants);
        cmd->PushConstants();
        scene.DrawBucket(cmd,
                         scene.GetIndirectSelected(frame),
                         scene.GetCullingCountersBuffer(frame),
                         kSelectedBucket,
                         scene.GetMeshCount());
        cmd->EndPass();
    }

    void SelectionOutlinePass::CompositeOutline(CommandBuffer *cmd, const SceneSettings &gs)
    {
        // Widths are in display pixels: scale by the actual rounded extents on each axis.
        const Image *display = RequireActiveSceneRendererHost().GetRenderTarget("display");
        const float maskWidth = m_maskRT->GetWidth_f();
        const float maskHeight = m_maskRT->GetHeight_f();
        const vec3 color(gs.selection_outline_color_r, gs.selection_outline_color_g, gs.selection_outline_color_b);

        PushConstants_SelectionOutline constants{};
        constants.color = vec4(SceneColor(color), gs.selection_outline_color_a);
        constants.params0 = vec4(1.f / maskWidth,
                                 1.f / maskHeight,
                                 gs.selection_outline_thickness,
                                 gs.selection_outline_inner_fade);
        constants.params1 = vec4(gs.selection_outline_outer_fade,
                                 display->GetWidth_f() / maskWidth,
                                 display->GetHeight_f() / maskHeight,
                                 0.f);

        cmd->BeginPass(1, m_attachments.data(), "SelectionOutlineComposite");
        cmd->BindPipeline(*m_passInfo);
        cmd->SetConstants(constants);
        cmd->PushConstants();
        DrawFullscreen(cmd, *m_colorRT);
        cmd->EndPass();
    }

    void SelectionOutlinePass::Resize(uint32_t width, uint32_t height)
    {
        (void)width;
        (void)height;
        Init();
        UpdateDescriptorSets();
    }

    void SelectionOutlinePass::Destroy()
    {
        if (SceneRendererHost *rs = GetActiveSceneRendererHost())
            rs->DestroyRenderTarget("selectionMask");

        m_maskRT = nullptr;
        if (!m_passInfoMask)
            return;

        Shader::Destroy(m_passInfoMask->pVertShader);
        Shader::Destroy(m_passInfoMask->pFragShader);
        m_passInfoMask.reset();
    }
} // namespace pe
