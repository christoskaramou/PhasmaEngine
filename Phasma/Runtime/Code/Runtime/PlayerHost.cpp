#include "Runtime/PlayerHost.h"
#include "API/GraphicsApiSelection.h"
#include "API/Shader.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/RHI.h"
#include "API/Surface.h"
#include "API/Swapchain.h"
#include "Project/ProjectSelection.h"
#include "Base/GamePack.h"
#include "Camera/Camera.h"
#include "Render/RuntimeSceneRenderer.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Scene/SceneHost.h"
#include "Scene/ModelAsset.h"
#include "Scene/SceneRuntimeHooks.h"
#include "Runtime/RuntimeHost.h"
#include "Runtime/RuntimePlaySession.h"
#include "Runtime/RenderDocCaptureShortcut.h"
#include "Runtime/RuntimeStartup.h"
#include "Script/Bindings/Input/InputState.h"
#include "Script/ScriptRuntimeHooks.h"
#include "Script/ScriptSystem.h"
#include "Systems/AnimationSystem.h"
#include "Systems/AudioSystem.h"
#include "Systems/NavigationSystem.h"
#include "Systems/Physics2DSystem.h"
#include "Systems/PhysicsSystem.h"
#include "Terrain/TerrainSystem.h"
#include "Voxel/VoxelSystem.h"
#include "UI/RuntimeUi.h"
#include "Window/WindowEvents.h"
#include "Base/ProfilerStream.h"
#if defined(PE_PLAYER_MCP)
#include "Agent/PlayerMcp.h"
#include <nlohmann/json.hpp>
#endif

#if defined(PE_ANDROID)
#include <SDL_system.h>
#include <jni.h>
#endif

#if defined(PE_WEB)
#include <emscripten.h>

// The browser presents the canvas only once the page yields (WebGPU RHI spec decision 4): suspend through JSPI until
// the next animation frame. The body is JavaScript; clang-format would split its => into "= >".
// clang-format off
EM_ASYNC_JS(void, PeAwaitAnimationFrame, (), { await new Promise((resolve) => requestAnimationFrame(resolve)); });
// clang-format on
#endif

namespace pe
{
    namespace
    {
        struct RuntimeUiSafeArea
        {
            float minX = 0.0f;
            float minY = 0.0f;
            float width = 0.0f;
            float height = 0.0f;
            bool valid = false;
        };

#if defined(PE_ANDROID)
        struct AndroidSafeAreaJni
        {
            jclass activityClass = nullptr;
            jmethodID left = nullptr;
            jmethodID top = nullptr;
            jmethodID right = nullptr;
            jmethodID bottom = nullptr;
        };

        AndroidSafeAreaJni &SafeAreaJni()
        {
            static AndroidSafeAreaJni jni;
            return jni;
        }

        bool EnsureAndroidSafeAreaJni(JNIEnv *env)
        {
            AndroidSafeAreaJni &jni = SafeAreaJni();
            if (jni.activityClass && jni.left && jni.top && jni.right && jni.bottom)
                return true;

            jobject activity = static_cast<jobject>(SDL_AndroidGetActivity());
            if (!activity || env->ExceptionCheck())
            {
                env->ExceptionClear();
                return false;
            }
            jclass localClass = env->GetObjectClass(activity);
            env->DeleteLocalRef(activity);
            if (!localClass || env->ExceptionCheck())
            {
                env->ExceptionClear();
                return false;
            }
            if (!jni.activityClass)
                jni.activityClass = static_cast<jclass>(env->NewGlobalRef(localClass));
            env->DeleteLocalRef(localClass);
            if (!jni.activityClass)
                return false;

            auto lookup = [&](const char *name) -> jmethodID
            {
                jmethodID method = env->GetStaticMethodID(jni.activityClass, name, "()I");
                if (!method || env->ExceptionCheck())
                {
                    env->ExceptionClear();
                    return nullptr;
                }
                return method;
            };
            if (!jni.left)
                jni.left = lookup("getSafeAreaInsetLeft");
            if (!jni.top)
                jni.top = lookup("getSafeAreaInsetTop");
            if (!jni.right)
                jni.right = lookup("getSafeAreaInsetRight");
            if (!jni.bottom)
                jni.bottom = lookup("getSafeAreaInsetBottom");
            return jni.left && jni.top && jni.right && jni.bottom;
        }

        int QueryCachedSafeInset(JNIEnv *env, jmethodID method)
        {
            const jint value = env->CallStaticIntMethod(SafeAreaJni().activityClass, method);
            if (env->ExceptionCheck())
            {
                env->ExceptionClear();
                return 0;
            }
            return static_cast<int>(value);
        }

        RuntimeUiSafeArea QueryAndroidRuntimeUiSafeArea(uint32_t surfaceWidth, uint32_t surfaceHeight)
        {
            RuntimeUiSafeArea area{};
            if (surfaceWidth == 0 || surfaceHeight == 0)
                return area;

            JNIEnv *env = static_cast<JNIEnv *>(SDL_AndroidGetJNIEnv());
            if (!env || !EnsureAndroidSafeAreaJni(env))
                return area;

            AndroidSafeAreaJni &jni = SafeAreaJni();
            const int left = QueryCachedSafeInset(env, jni.left);
            const int top = QueryCachedSafeInset(env, jni.top);
            const int right = QueryCachedSafeInset(env, jni.right);
            const int bottom = QueryCachedSafeInset(env, jni.bottom);

            const float clampedLeft = static_cast<float>(std::clamp(left, 0, static_cast<int>(surfaceWidth)));
            const float clampedTop = static_cast<float>(std::clamp(top, 0, static_cast<int>(surfaceHeight)));
            const float clampedRight = static_cast<float>(std::clamp(right, 0, static_cast<int>(surfaceWidth)));
            const float clampedBottom = static_cast<float>(std::clamp(bottom, 0, static_cast<int>(surfaceHeight)));

            area.minX = clampedLeft;
            area.minY = clampedTop;
            area.width = std::max(0.0f, static_cast<float>(surfaceWidth) - clampedLeft - clampedRight);
            area.height = std::max(0.0f, static_cast<float>(surfaceHeight) - clampedTop - clampedBottom);
            area.valid = area.width > 0.0f && area.height > 0.0f;
            static int s_loggedLeft = -1;
            static int s_loggedTop = -1;
            static int s_loggedRight = -1;
            static int s_loggedBottom = -1;
            if (area.valid &&
                (left != s_loggedLeft || top != s_loggedTop || right != s_loggedRight || bottom != s_loggedBottom))
            {
                PE_INFO("[RuntimeUI] Android safe area insets: left=%d top=%d right=%d bottom=%d", left, top, right,
                        bottom);
                s_loggedLeft = left;
                s_loggedTop = top;
                s_loggedRight = right;
                s_loggedBottom = bottom;
            }
            return area;
        }
#else
        RuntimeUiSafeArea QueryAndroidRuntimeUiSafeArea(uint32_t, uint32_t)
        {
            return {};
        }
#endif

        void LogProjectSelection(const ProjectSelection &selection,
                                 const RuntimeStartupSceneSelection &startupScene)
        {
            if (!selection.warning.empty())
                PE_WARN("[Runtime] %s", selection.warning.c_str());
            if (!startupScene.warning.empty())
                PE_WARN("[Runtime] %s", startupScene.warning.c_str());

            PE_INFO("[Runtime] Active project root: %s (%s)",
                    selection.project.root.generic_string().c_str(),
                    ProjectSelectionSourceName(selection.source));

            if (selection.loadedManifest)
                PE_INFO("[Runtime] Project manifest: %s", selection.project.manifestPath.generic_string().c_str());

            if (startupScene.IsExplicitEmpty())
                PE_INFO("[Runtime] Startup scene: none (runtime settings)");
            else if (!startupScene.scenePath.empty() && AssetFileExists(startupScene.scenePath))
                PE_INFO("[Runtime] Startup scene: %s (%s)",
                        startupScene.scenePath.generic_string().c_str(),
                        RuntimeStartupSceneSourceName(startupScene.source));
            else if (!startupScene.scenePath.empty())
                PE_WARN("[Runtime] Startup scene not found: %s", startupScene.scenePath.generic_string().c_str());
            else
                PE_INFO("[Runtime] Startup scene: none");
        }

        // The runtime-UI HUD is authored at desktop pixel sizes. On high-density surfaces (phones,
        // hi-DPI monitors) those sizes are physically tiny -- the Android HUD rendered as an invisible
        // speck. Scale the UI by real display density, falling back to surface-height scaling when the
        // driver reports no DPI. Clamped so standard ~96 dpi desktops stay at 1.0 (no editor/desktop
        // regression) and pathological DPI reports can't balloon the UI.
        // The page's UI zoom for a phone-sized screen (Module.peUiZoom), 1 everywhere else.
        float CompactUiZoom()
        {
#if defined(PE_WEB)
            static const float zoom = static_cast<float>(EM_ASM_DOUBLE({ return Module.peUiZoom || 1; }));
            return zoom;
#else
            return 1.0f;
#endif
        }

        float ComputeRuntimeUiScale(SDL_Window *window, uint32_t surfaceHeight)
        {
            float scale = 0.0f;

            if (window)
            {
                const int display = SDL_GetWindowDisplayIndex(window);
                float ddpi = 0.0f;
                float hdpi = 0.0f;
                float vdpi = 0.0f;
                if (display >= 0 && SDL_GetDisplayDPI(display, &ddpi, &hdpi, &vdpi) == 0 && ddpi > 0.0f)
                    scale = ddpi / 96.0f;
            }

            if (scale <= 0.0f && surfaceHeight > 0)
                scale = static_cast<float>(surfaceHeight) / 1080.0f;

            if (scale <= 0.0f)
                scale = 1.0f;

            return std::clamp(scale, 1.0f, 4.0f);
        }

        Scene *s_playerScene = nullptr;
        bool s_playerPlayMode = true;
        bool s_playerPaused = false;

        class ScopedFileWatcherState : public NoCopy, public NoMove
        {
        public:
            explicit ScopedFileWatcherState(bool enabled)
                : m_previousEnabled(FileWatcher::IsEnabled())
            {
                FileWatcher::SetEnabled(enabled);
            }

            ~ScopedFileWatcherState()
            {
                FileWatcher::SetEnabled(m_previousEnabled);
            }

        private:
            bool m_previousEnabled = true;
        };

        Scene *GetPlayerActiveScene()
        {
            return s_playerScene;
        }

        bool PlayerScriptPlayMode()
        {
            return s_playerPlayMode;
        }

        void PlayerSetScriptPlayMode(bool enabled)
        {
            s_playerPlayMode = enabled;
            if (!enabled)
                EventSystem::PushEvent(EventType::RequestExit);
        }

        bool PlayerScriptPaused()
        {
            return s_playerPaused;
        }

        void PlayerSetScriptPaused(bool paused)
        {
            s_playerPaused = paused;
            SetRuntimePlaySessionPaused(paused);
        }

        void RegisterPlayerFileWatchers()
        {
            if (!FileWatcher::IsEnabled())
                return;

            auto shaderCallback = [](size_t fileEvent)
            {
                EventSystem::PushEvent(EventType::CompileShaders, fileEvent);
            };
            auto watchShaders = [&](const std::string &root)
            {
                const std::string dir = root + "Shaders";
                if (!std::filesystem::exists(dir))
                    return;
                for (auto &file : std::filesystem::recursive_directory_iterator(dir))
                    FileWatcher::Add(file.path().string(), shaderCallback);
            };
            watchShaders(Path::RuntimeAssets); // engine shaders
            if (Path::Assets != Path::RuntimeAssets)
                watchShaders(Path::Assets); // project shaders (post-carve)

            auto scriptCallback = [](size_t fileEvent)
            {
                EventSystem::PushEvent(fileEvent);
                EventSystem::PushEvent(EventType::CompileScripts);
            };
            if (std::filesystem::exists(Path::Assets + "Scripts"))
            {
                for (auto &file : std::filesystem::recursive_directory_iterator(Path::Assets + "Scripts"))
                {
                    if (file.path().extension() == ".lua" && !ScriptSystem::IsTestScriptPath(file.path().string()))
                        FileWatcher::Add(file.path().string(), scriptCallback);
                }
            }
        }

        void WaitForPlayerSceneMutation()
        {
            RHII.WaitDeviceIdle();
        }

        class PlayerSceneRegistration : public NoCopy, public NoMove
        {
        public:
            PlayerSceneRegistration(Scene &scene)
            {
                s_playerScene = &scene;
                s_playerPlayMode = true;
                s_playerPaused = false;
                SetActiveSceneGetter(GetPlayerActiveScene);
                SetSceneRuntimeHooks(CreateDefaultSceneRuntimeHooks());
                SceneHostCallbacks sceneHost{};
                sceneHost.beforeMutation = WaitForPlayerSceneMutation;
                SetSceneHostCallbacks(sceneHost);
                SetCameraRuntimeCallbacks(CreateDefaultCameraRuntimeCallbacks());
                ScriptRuntimeHooks scriptHooks{};
                scriptHooks.isPlayMode = PlayerScriptPlayMode;
                scriptHooks.setPlayMode = PlayerSetScriptPlayMode;
                scriptHooks.isPaused = PlayerScriptPaused;
                scriptHooks.setPaused = PlayerSetScriptPaused;
                SetScriptRuntimeHooks(scriptHooks);
            }

            ~PlayerSceneRegistration()
            {
                SetScriptRuntimeHooks({});
                SetCameraRuntimeCallbacks({});
                SetSceneHostCallbacks({});
                SetSceneRuntimeHooks({});
                SetActiveSceneGetter(nullptr);
                s_playerPaused = false;
                s_playerPlayMode = true;
                s_playerScene = nullptr;
            }
        };

        class CoreEventSession : public NoCopy, public NoMove
        {
        public:
            CoreEventSession()
            {
                EventSystem::Init();
                m_initialized = true;
            }

            ~CoreEventSession()
            {
                if (m_initialized)
                    EventSystem::Destroy();
            }

        private:
            bool m_initialized = false;
        };

        class PlayerContextCleanup : public NoCopy, public NoMove
        {
        public:
            ~PlayerContextCleanup()
            {
                Context::Remove();
            }
        };

        class PlayerRuntimeCleanup : public NoCopy, public NoMove
        {
        public:
            ~PlayerRuntimeCleanup()
            {
                Cleanup();
            }

            void MarkGlobalSystemsCreated()
            {
                m_globalSystemsCreated = true;
            }

            void Cleanup()
            {
                if (m_cleaned)
                    return;

                StopRuntimePlaySession();
                FileWatcher::StopAndJoin();
                ThreadPool::GUI.WaitIdle();
                ThreadPool::General.WaitIdle();
                FileWatcher::Clear();

                if (m_globalSystemsCreated)
                    DestroyGlobalSystems();

                ModelAsset::DestroyDefaults();
                m_cleaned = true;
            }

        private:
            bool m_globalSystemsCreated = false;
            bool m_cleaned = false;
        };

        // Thread-safe queue of callables to run on the main thread. The player MCP server (PlayerMcp)
        // posts onto it from its httplib worker threads; the frame pump drains it once per frame so
        // execute_lua / get_state / script-tool handlers touch engine state only on the main thread.
        class MainThreadActionQueue
        {
        public:
            void Post(std::function<void()> fn)
            {
                std::lock_guard lock(m_mtx);
                m_actions.push_back(std::move(fn));
            }

            void Drain()
            {
                std::vector<std::function<void()>> local;
                {
                    std::lock_guard lock(m_mtx);
                    local.swap(m_actions);
                }
                for (auto &fn : local)
                    fn();
            }

        private:
            std::mutex m_mtx;
            std::vector<std::function<void()>> m_actions;
        };

#if defined(PE_PLAYER_MCP)
        // Opt-in gate for the player MCP server: read the project's Assets/Agent/agent_config.json "mcp"
        // flag (same mechanism the editor uses). Default false — the server (which exposes execute_lua =
        // arbitrary code execution) starts only when a project explicitly enables it.
        std::optional<int> ReadPlayerMcpPort()
        {
            const std::string configPath = Path::Assets + "Agent/agent_config.json";
            std::ifstream f(configPath);
            if (!f.is_open())
                return std::nullopt;

            try
            {
                nlohmann::json j;
                f >> j;
                if (!j.value("mcp", false))
                    return std::nullopt;

                const auto port = j.find("mcp_port");
                if (port == j.end())
                    return 8765;

                if (!port->is_number_integer() || *port < 1 || *port > 65535)
                {
                    PE_WARN("[MCP] Invalid mcp_port in %s: expected an integer from 1 to 65535; "
                            "player MCP disabled this run",
                            configPath.c_str());
                    return std::nullopt;
                }

                return port->get<int>();
            }
            catch (...)
            {
                PE_WARN("[MCP] Failed to parse %s — player MCP disabled this run", configPath.c_str());
                return std::nullopt;
            }
        }
#endif

        class PlayerFramePump : public NoCopy, public NoMove
        {
        public:
            PlayerFramePump(SDL_Window *window, RuntimeSceneRenderer &renderer, RuntimeUiSystem *runtimeUi,
                            MainThreadActionQueue *mcpActions, ProfilerStreamServer *profilerStream)
                : m_window(window), m_renderer(renderer), m_runtimeUi(runtimeUi), m_mcpActions(mcpActions),
                  m_profilerStream(profilerStream)
            {
            }

            ~PlayerFramePump()
            {
                m_renderer.WaitAllFramesCommands();
            }

            bool Frame()
            {
                RHII.NextFrame();
                FrameTimer::Instance().Tick();
                Profiler::BeginFrame();
                struct ProfilerFrameGuard
                {
                    bool open = true;
                    ~ProfilerFrameGuard()
                    {
                        if (open)
                            Profiler::EndFrame();
                    }
                    void Close()
                    {
                        if (!open)
                            return;
                        Profiler::EndFrame();
                        open = false;
                    }
                } profilerFrame;

                {
                    PE_PROFILE_SCOPE("Runtime Wait Previous Frame");
                    m_renderer.WaitPreviousFrameCommands();
                }

                bool presentationReady = true;
                if (WindowRenderable())
                {
                    try
                    {
                        PE_PROFILE_SCOPE("Runtime Wait Presentation");
                        if (Swapchain *swapchain = RHII.GetSwapchain())
                            presentationReady = swapchain->WaitForNextFrame();
                    }
                    catch (const SwapchainOutOfDateError &)
                    {
                        EventSystem::PushEvent(EventType::Resize);
                        presentationReady = false;
                    }
                }

                if (!presentationReady)
                {
                    bool keepRunning = ProcessEvents();
                    if (keepRunning)
                        keepRunning = ProcessRuntimeEvents();
                    const bool resizeReady = !keepRunning || ApplyPendingResize();
                    FrameTimer::Instance().CountCpuTotalStamp();
                    profilerFrame.Close();
                    if (m_profilerStream)
                        m_profilerStream->Tick(m_renderer.GetScene().GetScenePath(), m_renderer.GetViewportRT());
                    SDL_Delay(resizeReady ? 1 : 16);
                    return keepRunning;
                }

                if (!ProcessEvents())
                    return false;

                if (!ApplyPendingResize())
                {
                    profilerFrame.Close();
                    SDL_Delay(16);
                    return true;
                }

                // Same test as the resize guard: with no drawable area there is nothing to
                // acquire or present into, and skipping here also stops the resize request
                // above from spinning acquire -> OUT_OF_DATE -> resize -> refused every frame.
                if (!WindowRenderable())
                {
                    profilerFrame.Close();
                    if (m_profilerStream)
                        m_profilerStream->Tick(m_renderer.GetScene().GetScenePath(), m_renderer.GetViewportRT());
                    SDL_Delay(16);
                    return true;
                }

                if (m_runtimeUi)
                {
                    if (Image *displayRT = m_renderer.GetDisplayRT())
                    {
                        m_runtimeUi->SetFrameSurfaceSize(RHII.GetWidth(), RHII.GetHeight());
                        m_runtimeUi->SetFrameUiScale(ComputeRuntimeUiScale(m_window, RHII.GetHeight()));
                        m_runtimeUi->SetCompactZoom(CompactUiZoom());
                        const RuntimeUiSafeArea safeArea =
                            QueryAndroidRuntimeUiSafeArea(RHII.GetWidth(), RHII.GetHeight());
                        if (safeArea.valid)
                            m_runtimeUi->SetFrameSafeArea(safeArea.minX, safeArea.minY, safeArea.width, safeArea.height);
                    }
                    m_runtimeUi->BeginFrame();
                }

                // Run agent (MCP) actions queued from worker threads on the main thread, before the
                // frame's systems update — keeps execute_lua / script-tool handlers on the main thread.
                if (m_mcpActions)
                    m_mcpActions->Drain();

                UpdateGlobalSystems();
                const bool keepRunning = ProcessRuntimeEvents();
                if (m_runtimeUi)
                    m_runtimeUi->SyncSceneWidgets(m_renderer.GetScene());
                if (m_runtimeUi)
                    m_runtimeUi->EndFrame();

                if (!keepRunning)
                    return false;

                m_renderer.Update();
                FrameTimer::Instance().CountUpdatesStamp();
                m_renderer.Draw();
                FrameTimer::Instance().CountCpuTotalStamp();
                profilerFrame.Close();
                if (m_profilerStream)
                    m_profilerStream->Tick(m_renderer.GetScene().GetScenePath(), m_renderer.GetViewportRT());
                LogFrameRate();
                return true;
            }

            void Run()
            {
                while (Frame())
                {
                    FrameTimer::Instance().EndFrame();
#if defined(PE_WEB)
                    // ponytail: P1's JSPI-await loop, which paced like the rAF callback loop (5.9 ms median at 170 Hz)
                    // but may present one frame later. To lift it: decision 4's emscripten_set_main_loop_arg host.
                    PeAwaitAnimationFrame();
#endif
                }
            }

        private:
            // Whether the window has a drawable area at all. SDL_WINDOW_MINIMIZED alone is
            // NOT enough: Win+D ("show desktop") hides the window without setting it, which
            // is exactly the case that used to crash — the flag stayed clear, the resize ran,
            // and the surface handed back a 0x0 extent. Ask the surface itself instead.
            bool WindowRenderable() const
            {
                if (IsWindowMinimized(m_window))
                    return false;

                const Surface *surface = RHII.GetSurface();
                return surface && surface->IsPresentable();
            }

            bool WindowDrawableExtentChanged() const
            {
                const WindowDrawableExtent extent = GetWindowDrawableExtent(m_window);
                return extent.IsValid() &&
                       (extent.width != static_cast<int>(RHII.GetWidth()) ||
                        extent.height != static_cast<int>(RHII.GetHeight()));
            }

            // Emit one averaged FPS line per second. The on-screen runtime-UI HUD is unreadable on the
            // packaged player's surface (and device screencaps come back black), so this is the portable
            // way to measure frame rate from PhasmaEngine.log.
            void LogFrameRate()
            {
                m_fpsAccumSeconds += FrameTimer::Instance().GetDelta();
                ++m_fpsAccumFrames;
                if (m_fpsAccumSeconds < 1.0)
                    return;

                const double avgFps = m_fpsAccumFrames / m_fpsAccumSeconds;
                const double avgMs = (m_fpsAccumSeconds * 1000.0) / m_fpsAccumFrames;
                PE_INFO("[Runtime] FPS: %.1f (%.2f ms/frame avg over %u frames)",
                        avgFps,
                        avgMs,
                        m_fpsAccumFrames);
                m_fpsAccumSeconds = 0.0;
                m_fpsAccumFrames = 0;
            }

            bool ProcessEvents()
            {
                SDL_Event event{};
                InputState::BeginFrame();
                while (SDL_PollEvent(&event))
                {
                    if (IsRenderDocCaptureShortcut(event))
                        TriggerRenderDocCaptureShortcut();

                    const bool uiCaptured = m_runtimeUi && m_runtimeUi->ProcessEvent(event);

                    // Window close only — Escape is game-owned (menus / pause).
                    if (event.type == SDL_QUIT)
                    {
                        PE_INFO("[Runtime] Exit requested: window close (SDL_QUIT)");
                        return false;
                    }

                    if (event.type == SDL_APP_WILLENTERBACKGROUND)
                    {
                        if (HasGlobalSystem<ScriptSystem>())
                            GetGlobalSystem<ScriptSystem>()->OnAppBackgrounded();
                        PlayerSetScriptPaused(true);
                        PE_INFO("[Runtime] App backgrounded");
                    }
                    else if (event.type == SDL_APP_DIDENTERFOREGROUND)
                    {
                        m_surfaceRecreatePending = true;
                        PlayerSetScriptPaused(false);
                        PE_INFO("[Runtime] App foregrounded; recreating Android surface");
                    }

                    if (!uiCaptured && event.type == SDL_MOUSEMOTION)
                        InputState::AddMouseMotion(event.motion.xrel, event.motion.yrel);

                    if (!uiCaptured && event.type == SDL_MOUSEWHEEL)
                        InputState::AddMouseWheel(event.wheel.x, event.wheel.y);

                    // Touch (Android). SDL_TouchFingerEvent coords/deltas are normalized [0,1]. A finger landing
                    // on the UI is the UI's; one already tracked keeps moving and always lifts, or a thumb that
                    // slid over a button would stay down.
                    if (!uiCaptured && event.type == SDL_FINGERDOWN)
                        InputState::OnFingerDown(event.tfinger.fingerId, event.tfinger.x, event.tfinger.y);
                    else if (event.type == SDL_FINGERUP)
                        InputState::OnFingerUp(event.tfinger.fingerId, event.tfinger.x, event.tfinger.y);
                    else if (event.type == SDL_FINGERMOTION)
                        InputState::OnFingerMotion(event.tfinger.fingerId, event.tfinger.x, event.tfinger.y,
                                                   event.tfinger.dx, event.tfinger.dy);

                    if (event.type == SDL_CONTROLLERDEVICEADDED)
                        InputState::OnControllerDeviceAdded(event.cdevice.which);
                    else if (event.type == SDL_CONTROLLERDEVICEREMOVED)
                        InputState::OnControllerDeviceRemoved(event.cdevice.which);

                    if (IsRuntimeWindowEventFor(event, m_window) &&
                        (IsRuntimeWindowDisplayChangedEvent(event) || IsRuntimeWindowResizeEvent(event)))
                        m_resizePending = true;
                }

                if (m_runtimeUi)
                {
                    InputState::SetMouseCapturedByUi(m_runtimeUi->WantsMouseCapture());
                    InputState::SetKeyboardCapturedByUi(m_runtimeUi->WantsKeyboardCapture());
                }

                return true;
            }

            bool ProcessRuntimeEvents()
            {
                EventSystem::QueuedEvent event;
                while (EventSystem::PollEvent(event))
                {
                    const EventType *type = std::get_if<EventType>(&event.key);
                    if (!type)
                        continue;

                    switch (*type)
                    {
                    case EventType::Quit:
                        PE_INFO("[Runtime] Exit requested: engine.quit() (EventType::Quit)");
                        return false;
                    case EventType::RequestExit:
                        PE_INFO("[Runtime] Exit requested: script play stopped (EventType::RequestExit)");
                        return false;
                    case EventType::CompileScripts:
                        if (HasGlobalSystem<ScriptSystem>())
                            if (auto *ss = GetGlobalSystem<ScriptSystem>())
                                ss->Reload();
                        break;
                    case EventType::Resize:
                        m_resizePending = true;
                        break;
                    case EventType::PresentMode:
                    {
                        Surface *surface = RHII.GetSurface();
                        const PePresentMode requested = Settings::Get<SceneSettings>().preferred_present_mode;
                        surface->SetPresentMode(requested);
                        const PePresentMode effective = surface->GetPresentMode();
                        Settings::Get<SceneSettings>().preferred_present_mode = effective;
                        if (effective != requested)
                            PE_WARN("Requested present mode %s is not supported; using %s",
                                    RHII.PresentModeToString(requested),
                                    RHII.PresentModeToString(effective));
                        if (!RHII.GetSwapchain() || RHII.GetSwapchain()->GetPresentMode() != effective)
                            m_resizePending = true;
                        break;
                    }
                    case EventType::CompileShaders:
                    {
                        std::optional<size_t> hash = std::nullopt;
                        if (event.payload.has_value() && event.payload.type() == typeid(size_t))
                            hash = std::any_cast<size_t>(event.payload);
                        m_renderer.PollShaders(hash);
                        break;
                    }
                    case EventType::Screenshot:
                    {
                        std::string path;
                        if (event.payload.has_value() && event.payload.type() == typeid(std::string))
                            path = std::any_cast<std::string>(event.payload);
                        m_renderer.RequestScreenshot(std::move(path));
                        break;
                    }
                    default:
                        break;
                    }
                }

                return true;
            }

            bool ApplyPendingResize()
            {
                if (m_surfaceRecreatePending)
                {
                    ResizeSwapchain(true);
                    return !m_surfaceRecreatePending;
                }

                auto *chain = RHII.GetSwapchain();
                if (m_resizePending || WindowDrawableExtentChanged() || (chain && chain->DisplayChanged(m_window)))
                    ResizeSwapchain();
                return true;
            }

            void ResizeSwapchain(bool recreateSurface = false)
            {
                // Never rebuild the swapchain while the window has no drawable area. SDL
                // keeps reporting the restored size, but the Vulkan surface reports
                // currentExtent AND maxImageExtent as 0x0 — so the swapchain and every RT
                // sized from it get built at 0x0 and vmaCreateImage fails with
                // VK_ERROR_INITIALIZATION_FAILED. There is no legal size to fall back to
                // either: max is 0, so even a 1x1 swapchain is invalid; the only correct
                // move is to wait. DX12 never noticed because Dx12SwapchainImpl sizes from
                // the extent passed in rather than querying surface capabilities.
                // Returning early leaves m_resizePending set, so the real resize runs on
                // restore.
                if (!WindowRenderable())
                    return;

                const WindowDrawableExtent extent = GetWindowDrawableExtent(m_window);
                if (!extent.IsValid())
                    return;

                const auto format = m_renderer.GetDisplayRT()->GetFormat();
                m_renderer.Resize(static_cast<uint32_t>(extent.width), static_cast<uint32_t>(extent.height), recreateSurface);
                Image *display = m_renderer.GetDisplayRT();
                if (m_runtimeUi && display->GetFormat() != format)
                    m_runtimeUi->DisplayFormatChanged(display);

                m_resizePending = false;
                m_surfaceRecreatePending = false;
            }

            SDL_Window *m_window = nullptr;
            RuntimeSceneRenderer &m_renderer;
            RuntimeUiSystem *m_runtimeUi = nullptr;
            MainThreadActionQueue *m_mcpActions = nullptr;
            ProfilerStreamServer *m_profilerStream = nullptr;
            bool m_resizePending = false;
            bool m_surfaceRecreatePending = false;
            double m_fpsAccumSeconds = 0.0;
            uint32_t m_fpsAccumFrames = 0;
        };
    } // namespace

    int RunPlayerHost(int argc, char *argv[], PlayerHostDesc desc)
    {
        Path::Init();
        Log::Init();
        ScopedFileWatcherState fileWatcherState(desc.fileWatchersEnabled);

        try
        {
            const GraphicsApiSelection apiSelection = ResolveGraphicsApi(argc, argv);
            if (!apiSelection.Succeeded())
            {
                PE_ERROR("%s", apiSelection.error.c_str());
                return 1;
            }
            Shader::SetCompiler(ResolveShaderCompiler(argc, argv));

            const ProjectSelection projectSelection = ResolveProjectSelection();
            ApplyProjectSelectionAssetsRoot(projectSelection);
            const std::filesystem::path gamePackPath = std::filesystem::path(Path::Executable) / kGamePackFileName;
            if (std::filesystem::exists(gamePackPath))
            {
                std::string packError;
                if (!OpenGamePack(gamePackPath, &packError))
                {
                    PE_ERROR("%s", packError.c_str());
                    return 1;
                }
                FileWatcher::SetEnabled(false);
                PE_INFO("[Runtime] Loaded game pack: %s", gamePackPath.generic_string().c_str());
            }
            RuntimeStartupSceneResolveOptions startupSceneOptions{};
            startupSceneOptions.allowEditorRestore = true;
            const RuntimeStartupSceneSelection startupScene =
                ResolveRuntimeStartupScene(projectSelection, startupSceneOptions);
            LogProjectSelection(projectSelection, startupScene);
            PE_INFO("[Runtime] Active assets root: %s", Path::Assets.c_str());

            const PeGraphicsApi api = apiSelection.api;
            PE_INFO("Selected graphics API: %s (%s)",
                    PeGraphicsApiName(api),
                    GraphicsApiSelectionSourceName(apiSelection.source));

            int displayIndex = 0;
            std::string displayError;
            if (!TryParseRuntimeDisplayIndexArg(argc, argv, displayIndex, &displayError))
                PE_ERROR("%s", displayError.c_str());

            RuntimeSdlSession sdl;
            CoreEventSession events;

            RuntimeWindowDesc windowDesc;
            windowDesc.title = "Phasma Player";
            windowDesc.api = api;
            windowDesc.displayIndex = displayIndex;
            windowDesc.noActivate = RuntimeNoActivateRequested(argc, argv);
#if !defined(PE_WIN32)
            windowDesc.flags |= SDL_WINDOW_MAXIMIZED;
#endif
#if defined(PE_WEB)
            // ponytail: the canvas renders at CSS pixels, the units of input, the runtime UI and the swapchain, so
            // high-DPI screens upscale it. To lift it: size the swapchain from SDL_GetWindowSizeInPixels and map
            // input and UI from points to pixels.
            windowDesc.flags &= ~SDL_WINDOW_ALLOW_HIGHDPI;
#endif

            RuntimeWindow window(windowDesc);
#if defined(PE_WIN32)
            const char *hdr = SDL_getenv("PE_HDR_DISPLAY");
            if (hdr && std::string_view(hdr) == "1")
                SDL_SetWindowData(window.Get(), "pe.hdr", window.Get());
#endif
            RuntimeRhiSession rhi(window.Get(), api, false);

            const std::optional<PePresentMode> forcedPresentMode = ReadStartupPresentModeOverride();
            PePresentMode effectiveStartupMode = PE_PRESENT_MODE_FIFO;
            {
                SceneSettings &settings = Settings::Get<SceneSettings>();
                const RuntimeStartupSceneSettings startupSceneSettings =
                    ReadRuntimeStartupSceneSettings(startupScene);
                // Scene settings win when authored; editor_config / PE_PRESENT_MODE only fill the gap.
                const PePresentMode startupMode =
                    startupSceneSettings.presentMode.value_or(forcedPresentMode.value_or(PE_PRESENT_MODE_FIFO));
                settings.preferred_present_mode = startupMode;
                RHII.GetSurface()->SetPresentMode(startupMode);
                effectiveStartupMode = RHII.GetSurface()->GetPresentMode();
                settings.preferred_present_mode = effectiveStartupMode;
            }
            if (RHII.GetSwapchain())
                RHII.ChangePresentMode(effectiveStartupMode);
            else
                RHII.InitSwapchain();

            {
                // Scene teardown removes its entities, so the context must outlive it.
                PlayerContextCleanup contextCleanup;
                Scene scene;
                PlayerSceneRegistration sceneRegistration(scene);
                PlayerRuntimeCleanup runtimeCleanup;

                runtimeCleanup.MarkGlobalSystemsCreated();
                CreateGlobalSystem<AnimationSystem>()->Init(nullptr);
#ifdef PE_PHYSICS
                CreateGlobalSystem<PhysicsSystem>()->Init(nullptr);
#endif
#ifdef PE_PHYSICS2D
                CreateGlobalSystem<Physics2DSystem>()->Init(nullptr);
#endif
#ifdef PE_AUDIO
                CreateGlobalSystem<AudioSystem>()->Init(nullptr);
#endif
                // Voxel subsystem: created idle; stays a no-op until a world is created via API
                // (voxel.create / VoxelSystem::CreateWorld). Permanent subsystem, no feature guard.
                CreateGlobalSystem<voxel::VoxelSystem>()->Init(nullptr);
                // Terrain subsystem: heightfield terrain node reconcile. Permanent, idle until a Terrain node exists.
                CreateGlobalSystem<terrain::TerrainSystem>()->Init(nullptr);
                // Navigation: idle until a bake (nav.bake).
                CreateGlobalSystem<NavigationSystem>()->Init(nullptr);

                if (!startupScene.IsExplicitEmpty() && !startupScene.scenePath.empty())
                {
                    if (AssetFileExists(startupScene.scenePath))
                    {
                        PE_INFO("[Runtime] Loading startup scene in player: %s",
                                startupScene.scenePath.generic_string().c_str());
                        scene.LoadScene(startupScene.scenePath);
                    }
                    else
                    {
                        PE_WARN("[Runtime] Skipping missing startup scene: %s",
                                startupScene.scenePath.generic_string().c_str());
                    }
                }

                // LoadScene() copies the scene's saved present_mode into SceneSettings and queues a
                // PresentMode event. An explicit env/config preference outranks the scene, so re-assert it
                // before the frame pump applies the queued event.
                if (forcedPresentMode)
                    Settings::Get<SceneSettings>().preferred_present_mode = effectiveStartupMode;

                RuntimeSceneRenderer renderer(scene);
                renderer.Init(nullptr);

                RuntimeUiSystem runtimeUi;
                RuntimeUiSystem *runtimeUiPtr = nullptr;
                if (desc.runtimeUiBackendFactory)
                {
                    if (runtimeUi.Init(desc.runtimeUiBackendFactory(), renderer.GetDisplayRT()))
                    {
                        SetActiveRuntimeUi(&runtimeUi);
                        renderer.SetRuntimeUi(&runtimeUi);
                        runtimeUiPtr = &runtimeUi;
                        PE_INFO("[RuntimeUI] Running with backend: %s", runtimeUi.GetBackendName().c_str());
                    }
                }

                CreateGlobalSystem<ScriptSystem>()->Init(nullptr);
                RegisterPlayerFileWatchers();
                FileWatcher::Start();
                RuntimePlaySessionStartDesc playStart{};
                playStart.callScriptInit = true;
                StartRuntimePlaySession(scene, playStart);

                MainThreadActionQueue mcpActions;
#if defined(PE_PLAYER_MCP)
                // Player MCP server (opt-in, loopback-only). Started after the ScriptSystem + play session
                // are live so execute_lua / get_state have a valid VM and scene to act on.
                std::unique_ptr<PlayerMcp> playerMcp;
                if (const std::optional<int> port = ReadPlayerMcpPort())
                {
                    playerMcp = std::make_unique<PlayerMcp>(
                        [&mcpActions](std::function<void()> fn)
                        { mcpActions.Post(std::move(fn)); },
                        *port);
                    playerMcp->Start();
                    if (playerMcp->IsRunning())
                        PE_INFO("[MCP] Player MCP server listening on 127.0.0.1:%d", playerMcp->GetPort());
                    else
                        PE_WARN("[MCP] Player MCP server failed to start");
                }
#endif

                std::unique_ptr<ProfilerStreamServer> profilerStream;
                if (const std::optional<int> profilerPort = ParseProfilerStreamPortArg(argc, argv))
                {
                    profilerStream = std::make_unique<ProfilerStreamServer>();
                    if (profilerStream->Start(*profilerPort))
                        PE_INFO("[Profiler] Live stream on 127.0.0.1:%d (connect PhasmaProfiler)",
                                profilerStream->GetPort());
                    else
                    {
                        PE_WARN("[Profiler] Failed to start live stream on port %d", *profilerPort);
                        profilerStream.reset();
                    }
                }

                {
                    PlayerFramePump framePump(window.Get(), renderer, runtimeUiPtr, &mcpActions, profilerStream.get());
                    PE_INFO("[Runtime] Player frame pump running (startup scene render)");
                    framePump.Run();
                    PE_INFO("[Runtime] Player frame pump stopped cleanly");
                }

                if (profilerStream)
                {
                    profilerStream->Stop();
                    profilerStream.reset();
                }

#if defined(PE_PLAYER_MCP)
                // Stop the server before tearing down systems so no worker thread touches a half-destroyed
                // ScriptSystem/renderer. (Script-registered tools are dropped by ScriptSystem::Destroy.)
                if (playerMcp)
                {
                    playerMcp->Stop();
                    playerMcp.reset();
                }
#endif

                StopRuntimePlaySession();
                FileWatcher::StopAndJoin();
                ThreadPool::GUI.WaitIdle();
                ThreadPool::General.WaitIdle();
                FileWatcher::Clear();
                // Lua destroy() hooks still call runtime_ui.*; run them while the system is live.
                if (auto *scripts = GetGlobalSystem<ScriptSystem>())
                    scripts->Destroy();
                renderer.SetRuntimeUi(nullptr);
                SetActiveRuntimeUi(nullptr);
                runtimeUi.Shutdown();
                renderer.Destroy();
                runtimeCleanup.Cleanup();
            }
            return 0;
        }
        catch (const std::exception &e)
        {
            Log::Error(std::string("Unhandled exception in player: ") + e.what());
        }
        catch (...)
        {
            Log::Error("Unhandled non-standard exception in player");
        }

        return 1;
    }
} // namespace pe
