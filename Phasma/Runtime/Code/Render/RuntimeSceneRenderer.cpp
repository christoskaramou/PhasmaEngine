#include "Render/RuntimeSceneRenderer.h"
#include "RenderPasses/TAAPass.h"
#include "RenderPasses/TonemapPass.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "API/Surface.h"
#include "API/Swapchain.h"
#include "Render/SceneRenderGraph.h"
#include "Render/ScriptRenderPasses.h"
#include "UI/RuntimeUi.h"

namespace pe
{
    namespace
    {
        bool UsesDx12RenderOrchestration()
        {
            return RHII.GetApi() == PE_GRAPHICS_API_DX12;
        }

        bool SupportsRayTracingPass()
        {
            return RHII.GetCaps().rayTracing;
        }

        // Post that needs STORAGE/UAV or samples display can't target the swapchain
        // (COLOR_ATTACHMENT|TRANSFER_DST only). Tonemap+particles+UI are attachment-only, and their
        // pipelines are built for the display format, so a swapchain of another format needs the blit.
        bool CanDirectPresentToSwapchain(const SceneRendererCore &core)
        {
            Image *display = core.GetDisplayRT();
            if (!display || display->GetWidth() != RHII.GetWidth() || display->GetHeight() != RHII.GetHeight() ||
                display->GetFormat() != RHII.GetSwapchainFormat())
                return false;

            const auto &pp = ActivePostProcessProfile();
            if (pp.taa || pp.bloom || pp.tonemapping || pp.dof || pp.motion_blur || pp.color_grading ||
                pp.fxaa || pp.ssr || pp.cas_sharpening)
                return false;
            return core.IsPassEnabled(SceneRenderGraphPassId::Upsample);
        }

    } // namespace

    RuntimeSceneRenderer::RuntimeSceneRenderer(Scene &scene) : m_scene(scene)
    {
    }

    RuntimeSceneRenderer::~RuntimeSceneRenderer()
    {
        Destroy();
    }

    void RuntimeSceneRenderer::ApplyRuntimeRenderSettings()
    {
        if (!m_forceRuntimeSettings)
            return;
        auto &settings = Settings::Get<SceneSettings>();

        // Editor overlays, not standalone player output. selection_outline is deliberately NOT
        // forced off: the default runtime hooks feed it (selection.select_node from Lua), so a
        // game can outline nodes; with nothing selected the pass early-outs to zero work.
        settings.draw_grid = false;
        settings.draw_aabbs = false;
        settings.draw_gi_probes = false;
        settings.draw_screen_probes = false;
        settings.draw_nav_agents = false;
    }

    void RuntimeSceneRenderer::Init(CommandBuffer *cmd)
    {
        if (m_initialized)
            return;

        ApplyRuntimeRenderSettings();
        m_initialized = true;
        SetActiveSceneRendererHost(this);

        try
        {
            Queue *queue = RHII.GetMainQueue();
            CommandBuffer *initCmd = cmd;
            const bool ownsInitCmd = initCmd == nullptr;
            if (ownsInitCmd)
            {
                initCmd = queue->AcquireCommandBuffer();
                initCmd->Begin();
            }

            m_sceneRenderer.CreateRenderTargets();
            m_sceneRenderer.LoadSky(initCmd);

            m_sceneRenderer.CreateRenderPassComponents(SupportsRayTracingPass(), initCmd);

            // Colour grading covers the UI; LDR bloom keeps the legacy HUD composition order.
            m_sceneRenderer.SetPassDeferred(SceneRenderGraphPassId::ColorGrading, true);

            const uint32_t imageCount = RHII.GetSwapchainImageCount();
            const bool isDx12 = UsesDx12RenderOrchestration();
            const PeBarrierSync semaphoreStageFlags = isDx12 ? PE_STAGE_NONE : PE_STAGE_ALL_COMMANDS;
            m_sceneRenderer.CreateFrameResources(imageCount,
                                                 "RuntimeAcquireSemaphore_",
                                                 "RuntimeSubmitSemaphore_",
                                                 semaphoreStageFlags,
                                                 semaphoreStageFlags);

            m_scene.UploadBuffers(initCmd);
            m_sceneRenderer.CacheGlobalComponents();
            m_sceneRenderer.UpdateRenderGraphPassStates(SupportsRayTracingPass() && m_scene.GetTLAS() != nullptr, initCmd);
            BuildRenderGraph();
            if (ownsInitCmd)
            {
                initCmd->End();
                queue->Submit(1, &initCmd, nullptr, nullptr);
                initCmd->Wait();
                initCmd->Return();
            }
        }
        catch (...)
        {
            Destroy();
            throw;
        }
    }

    void RuntimeSceneRenderer::Update()
    {
        ApplyRuntimeRenderSettings();

        // Scripts added/removed render passes (render_graph.add_pass): rebuild the
        // graph before this frame records. Pure CPU pass-list rebuild, no GPU wait.
        if (m_scriptRenderPassesRevision != GetScriptRenderPassesRevision() || m_sceneRenderer.NeedsRenderGraphOrderRebuild())
            BuildRenderGraph();
        ApplyPendingRenderScaleResize();

        if (m_scene.IsGeometryDirty())
            WaitAllFramesCommands();
        m_scene.FlushPendingGpuWork();

        {
            PE_PROFILE_SCOPE("Runtime Scene");
            m_scene.Update();
        }
        ApplyPendingOptionalRTSync();

        {
            PE_PROFILE_SCOPE("Runtime Render Graph Pass States");
            UpdateRenderGraphPassStates();
        }

        m_sceneRenderer.UpdateRenderPassComponents();
    }

    void RuntimeSceneRenderer::UpdateRenderGraphPassStates()
    {
        const bool hasRTGeom = SupportsRayTracingPass() && m_scene.GetTLAS() != nullptr;
        m_sceneRenderer.UpdateRenderGraphPassStates(hasRTGeom);
    }

    void RuntimeSceneRenderer::WaitPreviousFrameCommands()
    {
        if (!m_initialized)
            return;

        m_sceneRenderer.WaitPreviousFrameCommands();
    }

    void RuntimeSceneRenderer::WaitAllFramesCommands()
    {
        m_sceneRenderer.WaitAllFrameCommands();
    }

    void RuntimeSceneRenderer::ResetTAAHistory()
    {
        if (auto *taaPass = static_cast<TAAPass *>(m_sceneRenderer.GetSceneRenderGraphPassComponents().taa))
            taaPass->RequestHistoryReset();
    }

    void RuntimeSceneRenderer::RequestScreenshot(std::string path)
    {
        m_sceneRenderer.SetScreenshotPath(std::move(path));
        m_screenshotRequested = true;
    }

    void RuntimeSceneRenderer::PollShaders(std::optional<size_t> hash)
    {
        m_sceneRenderer.PollShaders(hash);
    }

    void RuntimeSceneRenderer::BuildRenderGraph()
    {
        const bool ldr = !SceneUsesHDR();
        m_sceneRenderer.SetPassDeferred(SceneRenderGraphPassId::BloomBF, ldr);
        m_sceneRenderer.SetPassDeferred(SceneRenderGraphPassId::BloomDown2, ldr);
        m_sceneRenderer.SetPassDeferred(SceneRenderGraphPassId::BloomDown3, ldr);
        m_sceneRenderer.SetPassDeferred(SceneRenderGraphPassId::BloomDown4, ldr);
        m_sceneRenderer.SetPassDeferred(SceneRenderGraphPassId::BloomH, ldr);
        m_sceneRenderer.SetPassDeferred(SceneRenderGraphPassId::BloomV, ldr);
        m_scriptRenderPassesRevision = GetScriptRenderPassesRevision();

        // The swapchain isn't sampleable. In LDR, "hdrDisplay" aliases the offscreen display
        // in the target map, outside the per-frame "display" override.
        const auto needsOffscreenDisplay = [ldr](const ScriptRenderPass &pass)
        {
            if (std::ranges::find(pass.reads, "display") != pass.reads.end())
                return true;

            return ldr &&
                   (std::ranges::find(pass.reads, "hdrDisplay") != pass.reads.end() ||
                    std::ranges::find(pass.writes, "hdrDisplay") != pass.writes.end());
        };
        m_scriptsNeedOffscreenDisplay = std::ranges::any_of(GetScriptRenderPasses(), needsOffscreenDisplay);

        RenderGraph &renderGraph = m_sceneRenderer.GetRenderGraph();
        renderGraph.Clear();

        UpdateRenderGraphPassStates();

        m_sceneRenderer.AddScenePassesToRenderGraph();
        renderGraph.Compile();
    }

    CommandBuffer *RuntimeSceneRenderer::RecordPasses(uint32_t imageIndex)
    {
        CommandBuffer *cmd = RHII.GetMainQueue()->AcquireCommandBuffer();

        {
            PE_PROFILE_SCOPE("Runtime Record Set Pass Scenes");
            m_sceneRenderer.SetRenderPassScene(m_scene);
        }

        // Screenshot frames read the offscreen display: the swapchain may lack TRANSFER_SRC and must reach Present in PRESENT.
        const float peakNits = RHII.GetSwapchain()->GetHdrPeakNits();
        const bool directPresent = peakNits == 0.f && !m_overlay && !m_screenshotRequested && !m_scriptsNeedOffscreenDisplay &&
                                   CanDirectPresentToSwapchain(m_sceneRenderer);
        if (directPresent)
            m_sceneRenderer.SetFrameDisplayOverride(RHII.GetSwapchain()->GetImage(imageIndex));

        cmd->Begin();
        m_scene.RecordPendingInstanceUploads(cmd);
        m_scene.RecordPendingTextureUploads(cmd);
        m_scene.RecordPendingUvUploads(cmd);
        m_sceneRenderer.ExecuteRenderGraph(cmd);
        Image *displayRT = m_sceneRenderer.GetDisplayRT();
        if (m_runtimeUi)
            m_runtimeUi->Render(cmd, displayRT);
        m_sceneRenderer.ExecuteDeferredRenderGraph(cmd);
        if (m_overlay)
            m_overlay(cmd, displayRT);
        Image *present = displayRT;
        if (peakNits > 0.f)
        {
            present = RHII.GetSwapchain()->GetImage(imageIndex);
            DrawDisplayOutput(m_hdrOutput, cmd, displayRT, present, peakNits);
            if (m_screenshotRequested)
            {
                Image *capture = m_sceneRenderer.GetScreenshotRT();
                DrawDisplayOutput(m_sdrCapture, cmd, displayRT, capture, 0.f);
                displayRT = capture;
            }
        }

        if (directPresent || peakNits > 0.f)
        {
            ImageBarrierInfo barrier{};
            barrier.image = present;
            barrier.layout = PE_IMAGE_LAYOUT_PRESENT_SRC;
            barrier.stageFlags = PE_STAGE_ALL_COMMANDS;
            barrier.accessMask = PE_ACCESS_NONE;
            cmd->ImageBarrier(barrier);
        }
        else
        {
            m_sceneRenderer.BlitToSwapchain(cmd, displayRT, imageIndex);
        }
        QueueScreenshotReadback(cmd, displayRT);
        Debug::CollectGpuTrace(cmd);
        cmd->End();

        if (directPresent)
            m_sceneRenderer.SetFrameDisplayOverride(nullptr);

        return cmd;
    }

    void RuntimeSceneRenderer::Draw()
    {
        if (!m_initialized)
            return;

        m_sceneRenderer.SubmitAndPresent([this](uint32_t imageIndex)
                                         { return RecordPasses(imageIndex); },
                                         [this]()
                                         { (void)m_sceneRenderer.SaveScreenshot(); },
                                         {"Runtime Acquire Image",
                                          "Runtime Record Passes",
                                          "Runtime Queue Submit",
                                          "Runtime Present"});
    }

    void RuntimeSceneRenderer::Destroy()
    {
        if (!m_initialized)
            return;

        RHII.WaitDeviceIdle();
        m_hdrOutput.reset();
        m_sdrCapture.reset();
        m_sceneRenderer.DestroyFrameResources();

        m_sceneRenderer.DestroyRenderPassComponents();

        m_sceneRenderer.DestroySky();
        m_sceneRenderer.DestroyScreenshotBuffer();

        m_sceneRenderer.DestroyRenderTargets();

        if (GetActiveSceneRendererHost() == this)
            SetActiveSceneRendererHost(nullptr);

        m_initialized = false;
    }

    Image *RuntimeSceneRenderer::CreateRenderTarget(const std::string &name,
                                                    ::PeFormat format,
                                                    PeImageUsageFlags usage,
                                                    bool useRenderTergetScale,
                                                    bool useMips,
                                                    vec4 clearColor)
    {
        return m_sceneRenderer.CreateRenderTarget(name, format, usage, useRenderTergetScale, useMips, clearColor);
    }

    Image *RuntimeSceneRenderer::CreateDepthStencilTarget(const std::string &name,
                                                          ::PeFormat format,
                                                          PeImageUsageFlags usage,
                                                          bool useRenderTergetScale,
                                                          float clearDepth,
                                                          uint32_t clearStencil)
    {
        return m_sceneRenderer.CreateDepthStencilTarget(name, format, usage, useRenderTergetScale, clearDepth, clearStencil);
    }

    Image *RuntimeSceneRenderer::GetRenderTarget(const std::string &name)
    {
        return m_sceneRenderer.GetRenderTarget(name);
    }

    Image *RuntimeSceneRenderer::GetRenderTarget(size_t hash)
    {
        return m_sceneRenderer.GetRenderTarget(hash);
    }

    bool RuntimeSceneRenderer::DestroyRenderTarget(const std::string &name)
    {
        return m_sceneRenderer.DestroyRenderTarget(name);
    }

    Image *RuntimeSceneRenderer::GetDepthStencilTarget(const std::string &name)
    {
        return m_sceneRenderer.GetDepthStencilTarget(name);
    }

    Image *RuntimeSceneRenderer::GetDepthStencilTarget(size_t hash)
    {
        return m_sceneRenderer.GetDepthStencilTarget(hash);
    }

    Image *RuntimeSceneRenderer::CreateFSSampledImage(Image *source)
    {
        return m_sceneRenderer.CreateFSSampledImage("RuntimeFSSampledImage", source);
    }

    void RuntimeSceneRenderer::Resize(uint32_t width, uint32_t height, bool recreateSurface)
    {
        if (!m_initialized)
            return;

        RHII.WaitDeviceIdle();
        const bool hasRTGeom = SupportsRayTracingPass() && m_scene.GetTLAS() != nullptr;
        m_hdrOutput.reset();
        m_sdrCapture.reset();
        m_sceneRenderer.DestroyFrameResources();

        if (recreateSurface)
            RHII.RecreateSurface();
        else
        {
            Swapchain *swapchain = RHII.GetSwapchain();
            Swapchain::Destroy(swapchain);
        }

        Surface *surface = RHII.GetSurface();
        surface->SetActualExtent({0, 0, width, height});
        surface->SetPresentMode(Settings::Get<SceneSettings>().preferred_present_mode);
        Settings::Get<SceneSettings>().preferred_present_mode = surface->GetPresentMode();
        RHII.CreateSwapchain(surface);

        m_sceneRenderer.CreateRenderTargets(hasRTGeom);
        const bool isDx12 = UsesDx12RenderOrchestration();
        const PeBarrierSync semaphoreStageFlags = isDx12 ? PE_STAGE_NONE : PE_STAGE_ALL_COMMANDS;
        m_sceneRenderer.CreateFrameResources(RHII.GetSwapchainImageCount(),
                                             "RuntimeAcquireSemaphore_",
                                             "RuntimeSubmitSemaphore_",
                                             semaphoreStageFlags,
                                             semaphoreStageFlags);

        m_sceneRenderer.ResizeRenderPassComponents(width, height, hasRTGeom);

        BuildRenderGraph();
    }

    void RuntimeSceneRenderer::ApplyPendingRenderScaleResize()
    {
        if (!m_sceneRenderer.NeedsRenderScaleResize())
            return;

        RHII.WaitDeviceIdle();
        WaitAllFramesCommands();
        const bool hasRTGeom = SupportsRayTracingPass() && m_scene.GetTLAS() != nullptr;
        m_sceneRenderer.CreateRenderTargets(hasRTGeom);
        m_sceneRenderer.ResizeRenderPassComponents(RHII.GetWidth(), RHII.GetHeight(), hasRTGeom);
        BuildRenderGraph();
    }

    void RuntimeSceneRenderer::ApplyPendingOptionalRTSync()
    {
        if (!m_initialized)
            return;

        const bool hasRTGeom = SupportsRayTracingPass() && m_scene.GetTLAS() != nullptr;
        if (!m_sceneRenderer.SyncOptionalRenderTargets(hasRTGeom))
            return;

        m_sceneRenderer.ResizeRenderPassComponents(RHII.GetWidth(), RHII.GetHeight(), hasRTGeom);
        BuildRenderGraph();
    }

    void RuntimeSceneRenderer::QueueScreenshotReadback(CommandBuffer *cmd, Image *sourceImage)
    {
        if (!m_screenshotRequested || !sourceImage)
            return;

        m_screenshotRequested = false;
        m_sceneRenderer.QueueScreenshotReadback(cmd, sourceImage, "RuntimeScreenshotStaging");
    }

} // namespace pe
