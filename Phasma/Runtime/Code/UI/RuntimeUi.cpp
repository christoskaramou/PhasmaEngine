#include "UI/RuntimeUi.h"
#include "UI/RuntimeUiInputEvents.h"
#include "UI/RuntimeUiZoom.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Script/ScriptSystem.h"

#if defined(PE_WEB)
#include <emscripten.h>
#endif

namespace pe
{
    namespace
    {
        RuntimeUiSystem *s_activeRuntimeUi = nullptr;

        // A quad whose rect has changed this often is a marker (a health bar following a unit, a drag-select edge);
        // a new layout changes it once or twice.
        constexpr uint8_t kZoomMarkerMoves = 3;

        // A short pulse when a quad is pressed: on a phone a touch gives no other sign that it landed.
        void PressHaptic()
        {
#if defined(PE_WEB)
            EM_ASM({ if (navigator.vibrate) navigator.vibrate(12); });
#endif
        }

        std::string MakeDefaultTitle(const std::string &screenId)
        {
            return screenId.empty() ? "Runtime UI" : screenId;
        }

        std::filesystem::path U8Path(const std::string &utf8)
        {
            return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
        }

        std::string PathToUtf8(const std::filesystem::path &path)
        {
            const auto utf8 = path.u8string();
            return std::string(reinterpret_cast<const char *>(utf8.c_str()));
        }

        std::filesystem::path ResolveImagePath(const std::string &path)
        {
            std::filesystem::path imagePath = U8Path(path);
            if (imagePath.is_absolute())
                return imagePath;

            std::string relative = path;
            if (relative.rfind("Assets/", 0) == 0 || relative.rfind("Assets\\", 0) == 0)
                relative = relative.substr(7);

            imagePath = U8Path(relative);
            const std::filesystem::path assets = U8Path(Path::Assets);
            std::array<std::filesystem::path, 5> candidates = {
                assets / imagePath,
                assets / "Textures" / imagePath,
                assets / "Images" / imagePath,
                assets / "Objects" / imagePath,
                imagePath};

            for (const std::filesystem::path &candidate : candidates)
            {
                if (AssetFileExists(candidate))
                    return candidate;
            }

            return candidates[0];
        }

        std::string NormalizeImagePathKey(const std::filesystem::path &path)
        {
            std::error_code ec;
            std::filesystem::path normalized = std::filesystem::weakly_canonical(path, ec);
            if (ec)
                normalized = path.lexically_normal();
            return PathToUtf8(normalized);
        }

        RuntimeUiColor ToRuntimeUiColor(const vec4 &value)
        {
            return RuntimeUiColor{value.r, value.g, value.b, value.a};
        }

        RuntimeUiColor TintRgb(RuntimeUiColor color, const RuntimeUiColor &tint)
        {
            color.r *= tint.r;
            color.g *= tint.g;
            color.b *= tint.b;
            return color;
        }

        RuntimeUiColor SanitizeTint(const RuntimeUiColor &tint)
        {
            return RuntimeUiColor{
                std::isfinite(tint.r) ? std::clamp(tint.r, 0.0f, 1.0f) : 1.0f,
                std::isfinite(tint.g) ? std::clamp(tint.g, 0.0f, 1.0f) : 1.0f,
                std::isfinite(tint.b) ? std::clamp(tint.b, 0.0f, 1.0f) : 1.0f,
                1.0f};
        }

        RuntimeUiQuadVisualStyle ToRuntimeUiVisualStyle(NodeRuntimeUiWidgetType type)
        {
            switch (type)
            {
            case NodeRuntimeUiWidgetType::Text:
                return RuntimeUiQuadVisualStyle::Text;
            case NodeRuntimeUiWidgetType::Button:
                return RuntimeUiQuadVisualStyle::Button;
            case NodeRuntimeUiWidgetType::Image:
                return RuntimeUiQuadVisualStyle::Image;
            case NodeRuntimeUiWidgetType::Panel:
            default:
                return RuntimeUiQuadVisualStyle::Panel;
            }
        }

        bool GetRuntimeUiNodeRect(const Scene &scene, const NodeId *node, const NodeRuntimeUiTag &ui,
                                  float surfaceW, float surfaceH, float &x, float &y, float &z, float &w, float &h)
        {
            if (!node)
                return false;

            const mat4 &world = scene.GetWorldMatrix(node);
            const float offsetX = world[3].x;
            const float offsetY = world[3].y;
            z = world[3].z;
            w = glm::length(vec3(world[0]));
            h = glm::length(vec3(world[1]));

            if (!std::isfinite(offsetX) || !std::isfinite(offsetY) || !std::isfinite(z) || !std::isfinite(w) || !std::isfinite(h))
                return false;

            w = std::max(w, 1.0f);
            h = std::max(h, 1.0f);

            // RectTransform layout: the node translation is the offset from the screen
            // anchor (anchor*surface) to the element's pivot; the top-left is then the
            // pivot point minus pivot*size. anchor=(0,0)+pivot=(0,0) reproduces the
            // legacy "translation = top-left" behaviour.
            const float anchorX = ui.anchor.x * surfaceW;
            const float anchorY = ui.anchor.y * surfaceH;
            x = anchorX + offsetX - ui.pivot.x * w;
            y = anchorY + offsetY - ui.pivot.y * h;
            return true;
        }

        std::string MakeSceneWidgetId(const NodeRuntimeUiTag &ui, const NodeId *node)
        {
            if (!ui.widgetId.empty())
                return ui.widgetId;
            if (!node)
                return "node";
            return "node_" + std::to_string(node->index) + "_" + std::to_string(node->revision);
        }

        bool ShouldDispatchRuntimeUiAction(const std::string &actionName,
                                           const RuntimeUiWidgetState &state,
                                           const RuntimeUiWidgetState &previousState)
        {
            const std::string action = actionName.empty() ? "click" : actionName;
            if (action == "click")
                return state.clicked;
            if (action == "hover_enter" || action == "hover")
                return state.hovered && !previousState.hovered;
            if (action == "press")
                return state.down && !previousState.down;
            if (action == "release")
                return !state.down && previousState.down;
            if (action == "drag_start")
                return state.dragStarted;
            if (action == "dragging" || action == "drag")
                return state.dragging;
            if (action == "drag_release")
                return state.dragReleased;

            return state.clicked;
        }

        void DispatchRuntimeUiNodeAction(const std::string &screenId,
                                         const std::string &widgetId,
                                         NodeId *node,
                                         uint32_t nodeIndex,
                                         uint32_t nodeRevision,
                                         const RuntimeUiWidgetState &state,
                                         const RuntimeUiWidgetState &previousState)
        {
            if (!node)
                return;

            Scene *scene = GetActiveScene();
            if (!scene)
                return;
            // The retained widget's node pointer dangles once the node is destroyed (deferred
            // destroy after SyncSceneWidgets, or a whole-scene swap) — IsNodeAlive would read
            // freed memory. Validate through the pool by captured index+revision instead.
            if (nodeIndex >= scene->GetNodeCount())
                return;
            const NodeId *current = scene->GetNodeId(nodeIndex);
            if (current != node || current->revision != nodeRevision)
                return;

            const NodeRuntimeUiTag *ui = scene->GetRuntimeUiComponent(node);
            if (!ui || !ui->authored || ui->actionFunction.empty())
                return;
            if (!ShouldDispatchRuntimeUiAction(ui->actionName, state, previousState))
                return;

            ScriptSystem *scripts = GetGlobalSystem<ScriptSystem>();
            if (!scripts)
                return;

            scripts->InvokeNodeRuntimeUiAction(node,
                                               ui->actionFunction,
                                               ui->actionName,
                                               state,
                                               screenId,
                                               widgetId);
        }
    } // namespace

    RuntimeUiSystem::RuntimeUiSystem() = default;

    RuntimeUiSystem::~RuntimeUiSystem()
    {
        Shutdown();
    }

    bool RuntimeUiSystem::Init(std::unique_ptr<IRuntimeUiBackend> backend, Image *renderTarget)
    {
        Shutdown();

        if (!backend)
            return false;

        m_backendName = backend->GetName() ? backend->GetName() : "unknown";
        if (!backend->IsSupported())
        {
            PE_WARN("[RuntimeUI] Backend is not supported: %s", m_backendName.c_str());
            return false;
        }

        RuntimeUiBackendInitInfo initInfo{};
        initInfo.renderTarget = renderTarget;
        if (!backend->Init(initInfo))
        {
            PE_WARN("[RuntimeUI] Backend failed to initialize: %s", m_backendName.c_str());
            return false;
        }

        m_backend = std::move(backend);
        m_initialized = true;
        return true;
    }

    void RuntimeUiSystem::Shutdown()
    {
        if (s_activeRuntimeUi == this)
            s_activeRuntimeUi = nullptr;

        if (m_initialized || m_backend || !m_imageCache.empty())
            RHII.WaitDeviceIdle();

        if (m_backend)
            m_backend->Shutdown();

        m_backend.reset();
        ClearAllScreens();
        m_imageCache.clear();
        m_styleBackgroundPaths = {};
        m_styleBackgroundImages = {};
        m_backendName = "none";
        m_initialized = false;
        m_frameOpen = false;
        m_frameSurfaceWidth = 0;
        m_frameSurfaceHeight = 0;
        m_frameUiScale = 1.0f;
        m_textScale = 1.0f;
        m_frameInputEnabled = true;
        m_frameInputRectValid = false;
        m_frameInputRectMinX = 0.0f;
        m_frameInputRectMinY = 0.0f;
        m_frameInputRectWidth = 0.0f;
        m_frameInputRectHeight = 0.0f;
        m_frameSafeAreaValid = false;
        m_frameSafeAreaMinX = 0.0f;
        m_frameSafeAreaMinY = 0.0f;
        m_frameSafeAreaWidth = 0.0f;
        m_frameSafeAreaHeight = 0.0f;
    }

    bool RuntimeUiSystem::ProcessEvent(const SDL_Event &event)
    {
        // A script that claimed the keyboard owns every key event: drop it here so it never
        // reaches ImGui (debug binds) and the host sees it as consumed. Gating readers one by
        // one instead leaves every future direct SDL/ImGui key reader stealing input again.
        if (m_keyboardCaptureOverride && IsRuntimeUiKeyboardInputEvent(event))
            return true;

        return m_initialized && m_backend && m_backend->ProcessEvent(event);
    }

    void RuntimeUiSystem::BeginFrame()
    {
        if (!m_initialized || !m_backend || m_frameOpen)
            return;

        const double delta = FrameTimer::Instance().GetDelta();
        RuntimeUiFrameInfo frameInfo{};
        frameInfo.deltaSeconds = static_cast<float>(delta);
        frameInfo.uiScale = m_frameUiScale > 0.0f ? m_frameUiScale : 1.0f;
        frameInfo.width = m_frameSurfaceWidth > 0 ? m_frameSurfaceWidth : RHII.GetWidth();
        frameInfo.height = m_frameSurfaceHeight > 0 ? m_frameSurfaceHeight : RHII.GetHeight();
        frameInfo.inputEnabled = m_frameInputEnabled;
        frameInfo.inputRectValid = m_frameInputRectValid;
        frameInfo.inputRectMinX = m_frameInputRectMinX;
        frameInfo.inputRectMinY = m_frameInputRectMinY;
        frameInfo.inputRectWidth = m_frameInputRectWidth;
        frameInfo.inputRectHeight = m_frameInputRectHeight;
        frameInfo.safeAreaValid = m_frameSafeAreaValid;
        frameInfo.safeAreaMinX = m_frameSafeAreaMinX;
        frameInfo.safeAreaMinY = m_frameSafeAreaMinY;
        frameInfo.safeAreaWidth = m_frameSafeAreaWidth;
        frameInfo.safeAreaHeight = m_frameSafeAreaHeight;
        // SDL reports logical window coordinates even on an unfitted high-DPI canvas.
        int windowW = 0, windowH = 0;
        if (m_frameInputEnabled && !m_frameInputRectValid && RHII.GetWindow())
            SDL_GetWindowSize(RHII.GetWindow(), &windowW, &windowH);
        if (windowW > 0 && windowH > 0)
        {
            frameInfo.inputRectValid = true;
            frameInfo.inputRectMinX = frameInfo.inputRectMinY = 0.0f;
            frameInfo.inputRectWidth = static_cast<float>(windowW);
            frameInfo.inputRectHeight = static_cast<float>(windowH);
        }
        m_backend->BeginFrame(frameInfo);
        m_frameOpen = true;
    }

    void RuntimeUiSystem::EndFrame()
    {
        if (!m_initialized || !m_backend || !m_frameOpen)
            return;

        BuildFrame();
        m_backend->EndFrame();
        m_frameOpen = false;
    }

    void RuntimeUiSystem::Render(CommandBuffer *cmd, Image *renderTarget)
    {
        if (!m_initialized || !m_backend || !cmd || !renderTarget || !m_backend->HasDrawData())
            return;

        RuntimeUiRenderContext context{};
        context.cmd = cmd;
        context.renderTarget = renderTarget;
        m_backend->Render(context);
    }

    void RuntimeUiSystem::SetFrameSurfaceSize(uint32_t width, uint32_t height)
    {
        m_physicalSurfaceWidth = width;
        m_physicalSurfaceHeight = height;
        ApplyReferenceFit();
        m_frameInputEnabled = true;
        m_frameInputRectValid = false;
    }

    void RuntimeUiSystem::SetReferenceSurface(float width, float height)
    {
        m_referenceWidth = std::isfinite(width) && width > 0.0f ? width : 0.0f;
        m_referenceHeight = std::isfinite(height) && height > 0.0f ? height : 0.0f;
        // Applies at once, so a script that sets it then reads the surface size lays out on the canvas.
        ApplyReferenceFit();
    }

    void RuntimeUiSystem::GetReferenceSurface(float &width, float &height) const
    {
        width = m_referenceWidth;
        height = m_referenceHeight;
    }

    void RuntimeUiSystem::ApplyReferenceFit()
    {
        const float w = static_cast<float>(m_physicalSurfaceWidth);
        const float h = static_cast<float>(m_physicalSurfaceHeight);
        m_frameFit = 1.0f;
        if (m_referenceWidth > 0.0f && m_referenceHeight > 0.0f && w > 0.0f && h > 0.0f)
            m_frameFit = std::min({1.0f, w / m_referenceWidth, h / m_referenceHeight});
        m_frameSurfaceWidth = static_cast<uint32_t>(std::lround(w / m_frameFit));
        m_frameSurfaceHeight = static_cast<uint32_t>(std::lround(h / m_frameFit));
    }

    void RuntimeUiSystem::SetFrameUiScale(float scale)
    {
        m_frameUiScale = scale > 0.0f ? scale : 1.0f;
    }

    float RuntimeUiSystem::GetFrameUiScale() const
    {
        return m_frameUiScale;
    }

    void RuntimeUiSystem::SetFrameSafeArea(float minX, float minY, float width, float height)
    {
        // Given in surface pixels; the UI lays out on the fitted canvas.
        m_frameSafeAreaValid = width > 0.0f && height > 0.0f;
        m_frameSafeAreaMinX = minX / m_frameFit;
        m_frameSafeAreaMinY = minY / m_frameFit;
        m_frameSafeAreaWidth = width / m_frameFit;
        m_frameSafeAreaHeight = height / m_frameFit;
    }

    void RuntimeUiSystem::SetFrameInputRect(float minX, float minY, float width, float height)
    {
        m_frameInputRectValid = width > 0.0f && height > 0.0f;
        m_frameInputRectMinX = minX;
        m_frameInputRectMinY = minY;
        m_frameInputRectWidth = width;
        m_frameInputRectHeight = height;
    }

    void RuntimeUiSystem::DisableFrameInput()
    {
        m_frameInputEnabled = false;
        m_frameInputRectValid = false;
    }

    void RuntimeUiSystem::GetFrameSurfaceSize(uint32_t &width, uint32_t &height) const
    {
        width = m_frameSurfaceWidth > 0 ? m_frameSurfaceWidth : RHII.GetWidth();
        height = m_frameSurfaceHeight > 0 ? m_frameSurfaceHeight : RHII.GetHeight();
    }

    bool RuntimeUiSystem::GetFrameSafeArea(float &minX, float &minY, float &width, float &height) const
    {
        uint32_t surfW = 0, surfH = 0;
        GetFrameSurfaceSize(surfW, surfH);
        if (!m_frameSafeAreaValid || m_frameSafeAreaWidth <= 0.0f || m_frameSafeAreaHeight <= 0.0f)
        {
            minX = 0.0f;
            minY = 0.0f;
            width = static_cast<float>(surfW);
            height = static_cast<float>(surfH);
            return false;
        }
        minX = m_frameSafeAreaMinX;
        minY = m_frameSafeAreaMinY;
        width = m_frameSafeAreaWidth;
        height = m_frameSafeAreaHeight;
        return true;
    }

    bool RuntimeUiSystem::WantsMouseCapture() const
    {
        return m_initialized && m_backend && m_backend->WantsMouseCapture();
    }

    float RuntimeUiSystem::MouseWheel() const
    {
        return m_backend ? m_backend->MouseWheel() : 0.0f;
    }

    bool RuntimeUiSystem::WantsKeyboardCapture() const
    {
        if (m_keyboardCaptureOverride)
            return true;

        return m_initialized && m_backend && m_backend->WantsKeyboardCapture();
    }

    // For script-drawn text entry (a dev console, a rename box) that is not an
    // ImGui input widget, so io.WantTextInput never goes true on its own. The host
    // feeds WantsKeyboardCapture() into InputState every frame, and input.is_key_down
    // /is_key_pressed return false while it is set — so ONE flag mutes every Lua key
    // reader at once. Read your own keys with input.is_key_down_raw.
    void RuntimeUiSystem::SetKeyboardCaptureOverride(bool captured)
    {
        m_keyboardCaptureOverride = captured;
    }

    RuntimeUiSystem::Screen &RuntimeUiSystem::GetOrCreateScreen(const std::string &screenId)
    {
        if (Screen *screen = FindScreen(screenId))
            return *screen;

        Screen screen{};
        screen.id = screenId;
        screen.title = MakeDefaultTitle(screenId);
        m_screens.push_back(std::move(screen));
        return m_screens.back();
    }

    const RuntimeUiSystem::Screen *RuntimeUiSystem::FindScreen(const std::string &screenId) const
    {
        for (const Screen &screen : m_screens)
            if (screen.id == screenId)
                return &screen;
        return nullptr;
    }

    RuntimeUiSystem::Screen *RuntimeUiSystem::FindScreen(const std::string &screenId)
    {
        for (Screen &screen : m_screens)
            if (screen.id == screenId)
                return &screen;
        return nullptr;
    }

    RuntimeUiSystem::Widget &RuntimeUiSystem::GetOrCreateWidget(Screen &screen,
                                                                const std::string &widgetId,
                                                                WidgetType type)
    {
        for (Widget &widget : screen.widgets)
        {
            if (widget.id == widgetId)
            {
                widget.type = type;
                return widget;
            }
        }

        Widget widget{};
        widget.id = widgetId;
        widget.label = widgetId;
        widget.type = type;
        screen.widgets.push_back(std::move(widget));
        screen.needsSort = true; // new widget appended out of z-order; sort in BuildFrame
        return screen.widgets.back();
    }

    void RuntimeUiSystem::SetScreenVisible(const std::string &screenId, bool visible)
    {
        GetOrCreateScreen(screenId).visible = visible;
    }

    bool RuntimeUiSystem::IsScreenVisible(const std::string &screenId) const
    {
        const Screen *screen = FindScreen(screenId);
        return screen && screen->visible;
    }

    void RuntimeUiSystem::SetScreenTitle(const std::string &screenId, const std::string &title)
    {
        Screen &screen = GetOrCreateScreen(screenId);
        screen.title = title.empty() ? MakeDefaultTitle(screenId) : title;
    }

    void RuntimeUiSystem::SetScreenOverlay(const std::string &screenId, bool overlay)
    {
        GetOrCreateScreen(screenId).overlay = overlay;
    }

    void RuntimeUiSystem::SetScreenScrollable(const std::string &screenId, bool scrollable)
    {
        GetOrCreateScreen(screenId).scrollable = scrollable;
    }

    void RuntimeUiSystem::SetScreenMaxHeight(const std::string &screenId, float maxHeight)
    {
        GetOrCreateScreen(screenId).maxHeight = std::max(0.0f, maxHeight);
    }

    void RuntimeUiSystem::ClearScreen(const std::string &screenId)
    {
        GetOrCreateScreen(screenId).widgets.clear();
        if (m_backend)
            m_backend->ResetInputState();
    }

    void RuntimeUiSystem::ClearAllScreens()
    {
        m_screens.clear();
        m_sceneAuthoredWidgetIds.clear();
        if (m_backend)
            m_backend->ResetInputState();
    }

    void RuntimeUiSystem::ClearScriptScreens()
    {
        // Drop every screen that isn't scene-authored. Scene-authored screens (tracked in
        // m_sceneAuthoredWidgetIds) are left alone — they are re-synced from the scene each
        // frame anyway. This is the runtime-UI counterpart to restoring scene nodes on play
        // stop: scene nodes (e.g. an authored FPS readout) revert via the snapshot, but a
        // script-built overlay (minimap dots, portrait, command card) has no such restore and
        // would otherwise stay frozen on screen after Stop.
        m_screens.erase(std::remove_if(m_screens.begin(), m_screens.end(),
                                       [this](const Screen &screen)
                                       {
                                           return m_sceneAuthoredWidgetIds.find(screen.id) ==
                                                  m_sceneAuthoredWidgetIds.end();
                                       }),
                        m_screens.end());
        if (m_backend)
            m_backend->ResetInputState();
    }

    void RuntimeUiSystem::RemoveWidget(const std::string &screenId, const std::string &widgetId)
    {
        Screen *screen = FindScreen(screenId);
        if (!screen)
            return;

        std::erase_if(screen->widgets,
                      [&](const Widget &widget)
                      {
                          return widget.id == widgetId;
                      });
    }

    size_t RuntimeUiSystem::RemoveWidgets(const std::string &screenId,
                                          const std::vector<std::string> &widgetIds)
    {
        Screen *screen = FindScreen(screenId);
        if (!screen || widgetIds.empty())
            return 0;

        const std::unordered_set<std::string> ids(widgetIds.begin(), widgetIds.end());
        const size_t before = screen->widgets.size();
        std::erase_if(screen->widgets,
                      [&](const Widget &widget)
                      {
                          return ids.contains(widget.id);
                      });
        return before - screen->widgets.size();
    }

    size_t RuntimeUiSystem::SetWidgetsVisible(const std::string &screenId,
                                              const std::vector<std::string> &widgetIds,
                                              bool visible)
    {
        Screen *screen = FindScreen(screenId);
        if (!screen || widgetIds.empty())
            return 0;

        const std::unordered_set<std::string> ids(widgetIds.begin(), widgetIds.end());
        size_t changed = 0;
        for (Widget &widget : screen->widgets)
        {
            if (ids.contains(widget.id) && widget.visible != visible)
            {
                widget.visible = visible;
                ++changed;
            }
        }
        return changed;
    }

    void RuntimeUiSystem::SetText(const std::string &screenId,
                                  const std::string &widgetId,
                                  const std::string &label,
                                  const std::string &value)
    {
        Screen &screen = GetOrCreateScreen(screenId);
        Widget &widget = GetOrCreateWidget(screen, widgetId, WidgetType::Text);
        widget.label = label.empty() ? widgetId : label;
        widget.textValue = value;
    }

    void RuntimeUiSystem::SetNumber(const std::string &screenId,
                                    const std::string &widgetId,
                                    const std::string &label,
                                    double value)
    {
        Screen &screen = GetOrCreateScreen(screenId);
        Widget &widget = GetOrCreateWidget(screen, widgetId, WidgetType::Number);
        widget.label = label.empty() ? widgetId : label;
        widget.numberValue = value;
    }

    void RuntimeUiSystem::SetBool(const std::string &screenId,
                                  const std::string &widgetId,
                                  const std::string &label,
                                  bool value)
    {
        Screen &screen = GetOrCreateScreen(screenId);
        Widget &widget = GetOrCreateWidget(screen, widgetId, WidgetType::Bool);
        widget.label = label.empty() ? widgetId : label;
        widget.boolValue = value;
    }

    void RuntimeUiSystem::SetButton(const std::string &screenId,
                                    const std::string &widgetId,
                                    const std::string &label)
    {
        Screen &screen = GetOrCreateScreen(screenId);
        Widget &widget = GetOrCreateWidget(screen, widgetId, WidgetType::Button);
        widget.label = label.empty() ? widgetId : label;
    }

    void RuntimeUiSystem::SetImage(const std::string &screenId,
                                   const std::string &widgetId,
                                   const std::string &label,
                                   const std::string &path,
                                   float width,
                                   float height)
    {
        Screen &screen = GetOrCreateScreen(screenId);
        Widget &widget = GetOrCreateWidget(screen, widgetId, WidgetType::Image);
        widget.label = label;
        widget.imagePath = path;
        widget.imageWidth = width;
        widget.imageHeight = height;
        widget.imageWhitenOverride = -1.0f;
        widget.imageWhiten = m_elementWhiten;
        widget.image = path.empty() ? nullptr : LoadImageResource(path, widget.imageWhiten);
    }

    void RuntimeUiSystem::SetStyleBackground(RuntimeUiQuadVisualStyle style, const std::string &path)
    {
        const size_t index = static_cast<size_t>(style);
        if (index >= m_styleBackgroundImages.size() || m_styleBackgroundPaths[index] == path)
            return;

        m_styleBackgroundPaths[index] = path;
        m_styleBackgroundImages[index] = path.empty() ? nullptr : LoadImageResource(path, m_elementWhiten);
    }

    void RuntimeUiSystem::SetTextScale(float scale)
    {
        if (std::isfinite(scale))
            m_textScale = std::clamp(scale, 0.5f, 3.0f);
    }

    void RuntimeUiSystem::SetGlobalTint(const RuntimeUiColor &tint)
    {
        SetElementTint(tint);
        SetBackgroundTint(tint);
    }

    void RuntimeUiSystem::SetElementTint(const RuntimeUiColor &tint)
    {
        m_elementTint = SanitizeTint(tint);
    }

    void RuntimeUiSystem::SetBackgroundTint(const RuntimeUiColor &tint)
    {
        m_backgroundTint = SanitizeTint(tint);
    }

    void RuntimeUiSystem::SetElementWhiten(float amount)
    {
        const float sanitized = std::isfinite(amount) ? std::clamp(amount, 0.0f, 1.0f) : 0.0f;
        if (m_elementWhiten == sanitized)
            return;

        m_elementWhiten = sanitized;
        for (size_t i = 0; i < m_styleBackgroundPaths.size(); ++i)
        {
            const std::string &path = m_styleBackgroundPaths[i];
            m_styleBackgroundImages[i] = path.empty() ? nullptr : LoadImageResource(path, m_elementWhiten);
        }

        for (Screen &screen : m_screens)
        {
            for (Widget &widget : screen.widgets)
            {
                if (widget.imageWhitenOverride < 0.0f && !widget.imagePath.empty() && !widget.imageColorize &&
                    (widget.type != WidgetType::Quad || !widget.useBackgroundTint))
                {
                    widget.imageWhiten = m_elementWhiten;
                    widget.image = LoadImageResource(widget.imagePath, widget.imageWhiten);
                }
                const size_t styleIndex = static_cast<size_t>(widget.visualStyle);
                if (widget.type == WidgetType::Quad && widget.backgroundImage)
                {
                    if (widget.visualStyle == RuntimeUiQuadVisualStyle::Button && widget.image)
                        widget.backgroundImage = widget.image;
                    else if (styleIndex < m_styleBackgroundImages.size())
                        widget.backgroundImage = m_styleBackgroundImages[styleIndex];
                }
            }
        }
    }

    void RuntimeUiSystem::SetQuad(const std::string &screenId,
                                  const std::string &widgetId,
                                  const RuntimeUiQuadDesc &desc,
                                  const std::string &path)
    {
        Screen &screen = GetOrCreateScreen(screenId);
        Widget &widget = GetOrCreateWidget(screen, widgetId, WidgetType::Quad);
        // Sort only when order keys change. Animated HUD (damage floats, etc.) updates x/y/alpha
        // every step with fixed z — re-flagging needsSort each call forced a full screen sort
        // every frame even though order was unchanged. New widgets still dirty via GetOrCreateWidget.
        const bool orderDirty = widget.z != desc.z || widget.bringToFront != desc.bringToFront;
        widget.label = desc.label ? desc.label : "";
        widget.title = desc.title ? desc.title : "";
        widget.subtitle = desc.subtitle ? desc.subtitle : "";
        widget.textValue = desc.body ? desc.body : "";
        widget.footer = desc.footer ? desc.footer : "";
        widget.x = desc.x;
        widget.y = desc.y;
        widget.z = desc.z;
        widget.width = desc.width;
        widget.height = desc.height;
        widget.fillColor = desc.fillColor;
        widget.borderColor = desc.borderColor;
        widget.accentColor = desc.accentColor;
        widget.textColor = desc.textColor;
        widget.imageTint = desc.imageTint;
        widget.backgroundImageTint = desc.backgroundImageTint;
        widget.useBackgroundTint = desc.useBackgroundTint;
        widget.node = desc.node;
        widget.nodeIndex = desc.node ? desc.node->index : 0;
        widget.nodeRevision = desc.node ? desc.node->revision : 0;
        widget.draggable = desc.draggable;
        widget.selected = desc.selected;
        widget.visible = desc.visible;
        widget.bringToFront = desc.bringToFront;
        widget.noInput = desc.noInput;
        widget.cornerRadius = desc.cornerRadius;
        widget.radialSegments = std::min(desc.radialSegments, 64u);
        widget.radialFilled = std::min(desc.radialFilled, widget.radialSegments);
        widget.fontScale = desc.fontScale > 0.0f ? desc.fontScale : 1.0f;
        widget.textAlignH = desc.textAlignH;
        widget.textAlignV = desc.textAlignV;
        widget.textOffsetX = desc.textOffsetX;
        widget.textOffsetY = desc.textOffsetY;
        widget.textInsetRight = std::max(0.0f, desc.textInsetRight);
        widget.visualStyle = desc.visualStyle;
        widget.fit = desc.fit;
        // Resolve the image only when the path or decoded variant actually changes.
        // LoadImageResource stats the filesystem before its cache lookup.
        const float imageWhitenOverride =
            std::isfinite(desc.imageWhiten) ? std::clamp(desc.imageWhiten, -1.0f, 1.0f) : -1.0f;
        const float imageWhiten = !desc.useBackgroundTint && !desc.imageColorize
                                      ? (imageWhitenOverride >= 0.0f ? imageWhitenOverride : m_elementWhiten)
                                      : 0.0f;
        widget.imageWhitenOverride = imageWhitenOverride;
        if (path.empty())
        {
            widget.image = desc.image;
            widget.imageColorize = desc.imageColorize;
            widget.imageWhiten = 0.0f;
        }
        else if (path != widget.imagePath || desc.imageColorize != widget.imageColorize ||
                 imageWhiten != widget.imageWhiten)
        {
            widget.image = desc.imageColorize ? LoadColorizeMask(path) : LoadImageResource(path, imageWhiten);
            widget.imageColorize = desc.imageColorize;
            widget.imageWhiten = imageWhiten;
        }
        widget.imagePath = path;
        // Theme plate follows fill alpha only. Buttons that clear fill (e.g. hero
        // select hit areas over world sprites) must not keep painting the stone
        // panel just because they still have a title caption.
        // Plain textless cards (modal scrims) also skip — default style is Card, and
        // stretching card_surface over the full screen muddies every control under it.
        const bool hasText = (desc.label && desc.label[0]) || (desc.title && desc.title[0]) ||
                             (desc.subtitle && desc.subtitle[0]) || (desc.body && desc.body[0]) ||
                             (desc.footer && desc.footer[0]);
        const bool styleWantsPlate = desc.visualStyle == RuntimeUiQuadVisualStyle::Button ||
                                     desc.visualStyle == RuntimeUiQuadVisualStyle::Panel ||
                                     (desc.visualStyle == RuntimeUiQuadVisualStyle::Card && hasText) ||
                                     (desc.visualStyle == RuntimeUiQuadVisualStyle::Text && hasText);
        const bool wantsBackground = desc.fillColor.a > 0.0f && styleWantsPlate;
        const size_t styleIndex = static_cast<size_t>(desc.visualStyle);
        widget.backgroundImage = wantsBackground && styleIndex < m_styleBackgroundImages.size()
                                     ? m_styleBackgroundImages[styleIndex]
                                     : nullptr;
        // Style plates are global, so a single odd-one-out button (a destructive
        // action, a disabled variant) could not differ from its theme. The Button
        // branch never draws a foreground image, so `image` is its plate override.
        if (wantsBackground && desc.visualStyle == RuntimeUiQuadVisualStyle::Button && widget.image)
            widget.backgroundImage = widget.image;
        if (orderDirty)
            screen.needsSort = true;
    }

    bool RuntimeUiSystem::SetQuadCrop(const std::string &screenId, const std::string &widgetId, const float (&crop)[4])
    {
        Screen *screen = FindScreen(screenId);
        if (!screen)
            return false;

        for (Widget &widget : screen->widgets)
        {
            if (widget.id == widgetId && widget.type == WidgetType::Quad)
            {
                std::copy(std::begin(crop), std::end(crop), widget.imageCrop);
                return true;
            }
        }
        return false;
    }

    void RuntimeUiSystem::SyncSceneWidgets(Scene &scene)
    {
        uint32_t surfW = 0, surfH = 0;
        GetFrameSurfaceSize(surfW, surfH);
        const float fsw = static_cast<float>(surfW);
        const float fsh = static_cast<float>(surfH);
        const float layoutX = m_frameSafeAreaValid ? m_frameSafeAreaMinX : 0.0f;
        const float layoutY = m_frameSafeAreaValid ? m_frameSafeAreaMinY : 0.0f;
        const float layoutW = m_frameSafeAreaValid ? m_frameSafeAreaWidth : fsw;
        const float layoutH = m_frameSafeAreaValid ? m_frameSafeAreaHeight : fsh;

        // Update authored widgets in place this frame (SetQuad -> GetOrCreateWidget reuses the
        // existing widget), then remove only the ones that vanished. The old path removed and
        // reconstructed every authored widget every frame — M string-heavy reallocations plus a
        // full re-sort per node — which is what made per-frame-driven scene UI (HUD pools, any
        // moving authored node) far heavier than the in-place script set_quad path.
        std::unordered_map<std::string, std::unordered_set<std::string>> current;

        // Hidden authored screens (a hub, a pause menu) decode their images with the scene's first frame, not
        // in the frame they first open (a 60 ms backdrop mid-run). The whiten matches SetQuad's, so it hits.
        if (scene.GetScenePath() != m_imagesWarmedScene)
        {
            m_imagesWarmedScene = scene.GetScenePath();
            for (uint32_t i = 0; i < scene.GetNodeCount(); ++i)
                if (const NodeRuntimeUiTag *ui = scene.GetRuntimeUiComponent(scene.GetNodeId(i));
                    ui && ui->authored && !ui->imagePath.empty())
                    LoadImageResource(ui->imagePath,
                                      ui->useBackgroundTint                                       ? 0.0f
                                      : std::isfinite(ui->imageWhiten) && ui->imageWhiten >= 0.0f ? std::min(ui->imageWhiten, 1.0f)
                                                                                                  : m_elementWhiten);
        }

        for (uint32_t i = 0; i < scene.GetNodeCount(); ++i)
        {
            NodeId *node = scene.GetNodeId(i);
            const NodeRuntimeUiTag *ui = scene.GetRuntimeUiComponent(node);
            if (!ui || !ui->authored || !ui->visible || !scene.IsNodeHierarchyEnabled(node))
                continue;

            float x = 0.0f;
            float y = 0.0f;
            float z = 0.0f;
            float w = 0.0f;
            float h = 0.0f;
            if (!GetRuntimeUiNodeRect(scene, node, *ui, layoutW, layoutH, x, y, z, w, h))
                continue;
            x += layoutX;
            y += layoutY;

            const std::string screenId = ui->screenId.empty() ? "__scene_ui" : ui->screenId;
            const std::string widgetId = MakeSceneWidgetId(*ui, node);
            current[screenId].insert(widgetId);

            SetScreenVisible(screenId, true);
            SetScreenOverlay(screenId, true);
            SetScreenTitle(screenId, "Scene UI");

            RuntimeUiQuadDesc desc{};
            desc.id = widgetId.c_str();
            desc.label = ui->label.c_str();
            desc.title = ui->title.c_str();
            desc.subtitle = ui->subtitle.c_str();
            desc.body = ui->body.c_str();
            desc.footer = ui->footer.c_str();
            desc.x = x;
            desc.y = y;
            desc.z = z;
            desc.width = w;
            desc.height = h;
            desc.fillColor = ToRuntimeUiColor(ui->fillColor);
            desc.borderColor = ToRuntimeUiColor(ui->borderColor);
            desc.accentColor = ToRuntimeUiColor(ui->accentColor);
            desc.textColor = ToRuntimeUiColor(ui->textColor);
            desc.imageTint = ToRuntimeUiColor(ui->imageTint);
            desc.backgroundImageTint = ToRuntimeUiColor(ui->backgroundImageTint);
            desc.useBackgroundTint = ui->useBackgroundTint;
            desc.imageWhiten = ui->imageWhiten;
            desc.node = node;
            desc.draggable = ui->draggable;
            desc.visible = ui->visible;
            desc.bringToFront = ui->bringToFront;
            desc.noInput = ui->noInput;
            desc.fontScale = ui->fontScale;
            desc.textAlignH = static_cast<RuntimeUiTextAlignH>(ui->textAlignH);
            desc.textAlignV = static_cast<RuntimeUiTextAlignV>(ui->textAlignV);
            desc.textOffsetX = ui->textOffset.x;
            desc.textOffsetY = ui->textOffset.y;
            desc.visualStyle = ToRuntimeUiVisualStyle(ui->widgetType);
            SetQuad(screenId, widgetId, desc, ui->imagePath);
        }

        // Remove widgets authored last frame but absent this frame (node disabled / hidden /
        // destroyed); everything still present was updated in place above. Hide any screen that
        // ends up empty, matching the previous semantics.
        for (const auto &[screenId, widgetIds] : m_sceneAuthoredWidgetIds)
        {
            const auto curIt = current.find(screenId);
            for (const std::string &widgetId : widgetIds)
            {
                if (curIt == current.end() || curIt->second.find(widgetId) == curIt->second.end())
                    RemoveWidget(screenId, widgetId);
            }

            if (Screen *screen = FindScreen(screenId); screen && screen->widgets.empty())
            {
                screen->visible = false;
                screen->overlay = true;
            }
        }

        m_sceneAuthoredWidgetIds = std::move(current);
    }

    bool RuntimeUiSystem::GetBool(const std::string &screenId,
                                  const std::string &widgetId,
                                  bool fallback) const
    {
        const Screen *screen = FindScreen(screenId);
        if (!screen)
            return fallback;

        for (const Widget &widget : screen->widgets)
            if (widget.id == widgetId && widget.type == WidgetType::Bool)
                return widget.boolValue;

        return fallback;
    }

    bool RuntimeUiSystem::ConsumeButtonClick(const std::string &screenId, const std::string &widgetId)
    {
        Screen *screen = FindScreen(screenId);
        if (!screen)
            return false;

        for (Widget &widget : screen->widgets)
        {
            if (widget.id == widgetId && widget.type == WidgetType::Button)
            {
                const bool clicked = widget.clicked;
                widget.clicked = false;
                return clicked;
            }
        }

        return false;
    }

    bool RuntimeUiSystem::GetWidgetState(const std::string &screenId,
                                         const std::string &widgetId,
                                         RuntimeUiWidgetState &state) const
    {
        const Screen *screen = FindScreen(screenId);
        if (!screen)
            return false;

        for (const Widget &widget : screen->widgets)
        {
            if (widget.id == widgetId)
            {
                state = widget.state;
                return true;
            }
        }

        return false;
    }

    bool RuntimeUiSystem::GetNodeRect(NodeId *node, float &x, float &y, float &w, float &h) const
    {
        if (!node)
            return false;

        bool found = false;
        float minX = 0.0f;
        float minY = 0.0f;
        float maxX = 0.0f;
        float maxY = 0.0f;

        for (const Screen &screen : m_screens)
        {
            if (!screen.visible || !screen.overlay)
                continue;

            for (const Widget &widget : screen.widgets)
            {
                if (widget.type != WidgetType::Quad || !widget.visible || widget.node != node)
                    continue;
                if (widget.width <= 0.0f || widget.height <= 0.0f)
                    continue;

                const float widgetMinX = widget.x;
                const float widgetMinY = widget.y;
                const float widgetMaxX = widget.x + widget.width;
                const float widgetMaxY = widget.y + widget.height;
                if (!found)
                {
                    minX = widgetMinX;
                    minY = widgetMinY;
                    maxX = widgetMaxX;
                    maxY = widgetMaxY;
                    found = true;
                }
                else
                {
                    minX = std::min(minX, widgetMinX);
                    minY = std::min(minY, widgetMinY);
                    maxX = std::max(maxX, widgetMaxX);
                    maxY = std::max(maxY, widgetMaxY);
                }
            }
        }

        if (!found)
            return false;

        x = minX;
        y = minY;
        w = maxX - minX;
        h = maxY - minY;
        return true;
    }

    NodeId *RuntimeUiSystem::PickNode(float x, float y) const
    {
        for (auto screenIt = m_screens.rbegin(); screenIt != m_screens.rend(); ++screenIt)
        {
            const Screen &screen = *screenIt;
            if (!screen.visible || !screen.overlay)
                continue;

            for (auto widgetIt = screen.widgets.rbegin(); widgetIt != screen.widgets.rend(); ++widgetIt)
            {
                const Widget &widget = *widgetIt;
                if (widget.type != WidgetType::Quad || !widget.visible || !widget.node)
                    continue;
                if (widget.width <= 0.0f || widget.height <= 0.0f)
                    continue;
                if (x >= widget.x && y >= widget.y && x <= widget.x + widget.width && y <= widget.y + widget.height)
                    return widget.node;
            }
        }
        return nullptr;
    }

    void RuntimeUiSystem::SortQuadWidgets(Screen &screen)
    {
        std::stable_sort(screen.widgets.begin(),
                         screen.widgets.end(),
                         [](const Widget &a, const Widget &b)
                         {
                             const bool aQuad = a.type == WidgetType::Quad;
                             const bool bQuad = b.type == WidgetType::Quad;
                             if (aQuad != bQuad)
                                 return !aQuad && bQuad;
                             if (!aQuad)
                                 return false;
                             if (a.bringToFront != b.bringToFront)
                                 return !a.bringToFront && b.bringToFront;
                             return a.z < b.z;
                         });
    }

    Image *RuntimeUiSystem::LoadImageResource(const std::string &path, float whitenAmount)
    {
        whitenAmount = std::isfinite(whitenAmount) ? std::clamp(whitenAmount, 0.0f, 1.0f) : 0.0f;
        const int whitenKey = static_cast<int>(std::lround(whitenAmount * 1000.0f));
        const std::string variantPrefix = whitenKey > 0 ? "whiten:" + std::to_string(whitenKey) + ":" : "";
        const std::string aliasKey = variantPrefix + path;
        if (const auto alias = m_imageCache.find(aliasKey); alias != m_imageCache.end())
            return alias->second.get();

        const std::filesystem::path resolvedPath = ResolveImagePath(path);
        const std::string normalizedPath = NormalizeImagePathKey(resolvedPath);
        const std::string cacheKey = variantPrefix + normalizedPath;

        auto cacheIt = m_imageCache.find(cacheKey);
        if (cacheIt != m_imageCache.end())
            return cacheIt->second.get();

        if (!AssetFileExists(resolvedPath))
        {
            PE_WARN("[RuntimeUI] image file not found: %s", path.c_str());
            m_imageCache.emplace(cacheKey, nullptr);
            m_imageCache.emplace(aliasKey, nullptr);
            return nullptr;
        }

        if (ResourceHandle<Image> cached = ResourceManager::Get().Find<Image>(cacheKey))
        {
            m_imageCache.emplace(cacheKey, cached.GetShared());
            m_imageCache.emplace(aliasKey, cached.GetShared());
            return cached.get();
        }

        Queue *queue = RHII.GetMainQueue();
        if (!queue)
        {
            PE_WARN("[RuntimeUI] cannot load image without a main queue: %s", path.c_str());
            m_imageCache.emplace(cacheKey, nullptr);
            m_imageCache.emplace(aliasKey, nullptr);
            return nullptr;
        }

        CommandBuffer *cmd = queue->AcquireCommandBuffer();
        cmd->Begin();
        Image *rawImage = whitenKey > 0 ? Image::LoadWhitenedRGBA8(cmd, normalizedPath, whitenAmount)
                                        : Image::LoadRGBA8(cmd, normalizedPath);
        cmd->End();

        if (!rawImage)
        {
            cmd->Return();
            m_imageCache.emplace(cacheKey, nullptr);
            m_imageCache.emplace(aliasKey, nullptr);
            return nullptr;
        }

        queue->Submit(1, &cmd, nullptr, nullptr);
        cmd->Wait();
        cmd->Return();

        std::shared_ptr<Image> image(rawImage, [](Image *p)
                                     { Image::Destroy(p); });
        ResourceManager::Get().Register<Image>(cacheKey, image);
        m_imageCache.emplace(cacheKey, image);
        m_imageCache.emplace(aliasKey, image);
        return image.get();
    }

    Image *RuntimeUiSystem::LoadColorizeMask(const std::string &path)
    {
        const std::string aliasKey = "colorize:" + path;
        if (const auto alias = m_colorizeMaskCache.find(aliasKey); alias != m_colorizeMaskCache.end())
            return alias->second.get();

        const std::filesystem::path resolvedPath = ResolveImagePath(path);
        const std::string cacheKey = "colorize:" + NormalizeImagePathKey(resolvedPath);

        auto cacheIt = m_colorizeMaskCache.find(cacheKey);
        if (cacheIt != m_colorizeMaskCache.end())
            return cacheIt->second.get();

        if (!AssetFileExists(resolvedPath))
        {
            PE_WARN("[RuntimeUI] colorize mask file not found: %s", path.c_str());
            m_colorizeMaskCache.emplace(cacheKey, nullptr);
            m_colorizeMaskCache.emplace(aliasKey, nullptr);
            return nullptr;
        }

        if (ResourceHandle<Image> cached = ResourceManager::Get().Find<Image>(cacheKey))
        {
            m_colorizeMaskCache.emplace(cacheKey, cached.GetShared());
            m_colorizeMaskCache.emplace(aliasKey, cached.GetShared());
            return cached.get();
        }

        Queue *queue = RHII.GetMainQueue();
        if (!queue)
        {
            PE_WARN("[RuntimeUI] cannot load colorize mask without a main queue: %s", path.c_str());
            m_colorizeMaskCache.emplace(cacheKey, nullptr);
            m_colorizeMaskCache.emplace(aliasKey, nullptr);
            return nullptr;
        }

        CommandBuffer *cmd = queue->AcquireCommandBuffer();
        cmd->Begin();
        Image *rawImage = Image::LoadColorizeMaskRGBA8(cmd, NormalizeImagePathKey(resolvedPath));
        cmd->End();

        if (!rawImage)
        {
            cmd->Return();
            m_colorizeMaskCache.emplace(cacheKey, nullptr);
            m_colorizeMaskCache.emplace(aliasKey, nullptr);
            return nullptr;
        }

        queue->Submit(1, &cmd, nullptr, nullptr);
        cmd->Wait();
        cmd->Return();

        std::shared_ptr<Image> image(rawImage, [](Image *p)
                                     { Image::Destroy(p); });
        ResourceManager::Get().Register<Image>(cacheKey, image);
        m_colorizeMaskCache.emplace(cacheKey, image);
        m_colorizeMaskCache.emplace(aliasKey, image);
        return image.get();
    }

    int RuntimeUiSystem::PreloadImages(const std::vector<std::string> &paths, bool colorize)
    {
        struct PendingImage
        {
            std::string cacheKey;
            std::string aliasKey;
            std::string resolvedPath;
        };

        auto &cache = colorize ? m_colorizeMaskCache : m_imageCache;
        const int whitenKey = colorize ? 0 : static_cast<int>(std::lround(m_elementWhiten * 1000.0f));
        const std::string variantPrefix = whitenKey > 0 ? "whiten:" + std::to_string(whitenKey) + ":" : "";
        std::vector<PendingImage> pending;
        std::unordered_set<std::string> seen;
        int added = 0;
        for (const std::string &path : paths)
        {
            const std::string aliasKey = colorize ? "colorize:" + path : variantPrefix + path;
            if (cache.find(aliasKey) != cache.end())
                continue;

            const std::filesystem::path resolved = ResolveImagePath(path);
            const std::string resolvedPath = NormalizeImagePathKey(resolved);
            const std::string cacheKey = colorize ? "colorize:" + resolvedPath : variantPrefix + resolvedPath;
            if (const auto resident = cache.find(cacheKey); resident != cache.end())
            {
                cache.emplace(aliasKey, resident->second);
                continue;
            }
            if (!seen.insert(cacheKey).second)
                continue;

            if (!AssetFileExists(resolved))
            {
                PE_WARN("[RuntimeUI] image file not found: %s", path.c_str());
                cache.emplace(cacheKey, nullptr);
                cache.emplace(aliasKey, nullptr);
                continue;
            }

            if (ResourceHandle<Image> resident = ResourceManager::Get().Find<Image>(cacheKey))
            {
                cache.emplace(cacheKey, resident.GetShared());
                cache.emplace(aliasKey, resident.GetShared());
                ++added;
                continue;
            }
            pending.push_back({cacheKey, aliasKey, resolvedPath});
        }

        Queue *queue = RHII.GetMainQueue();
        if (pending.empty() || !queue)
            return added;

        PE_PROFILE_SCOPE("RuntimeUI Preload Images");
        CommandBuffer *cmd = queue->AcquireCommandBuffer();
        cmd->Begin();
        for (const PendingImage &item : pending)
        {
            Image *rawImage = colorize
                                  ? Image::LoadColorizeMaskRGBA8(cmd, item.resolvedPath)
                              : whitenKey > 0
                                  ? Image::LoadWhitenedRGBA8(cmd, item.resolvedPath, m_elementWhiten)
                                  : Image::LoadRGBA8(cmd, item.resolvedPath);
            if (!rawImage)
            {
                cache.emplace(item.cacheKey, nullptr);
                cache.emplace(item.aliasKey, nullptr);
                continue;
            }

            std::shared_ptr<Image> image(rawImage, [](Image *p)
                                         { Image::Destroy(p); });
            ResourceManager::Get().Register<Image>(item.cacheKey, image);
            cache.emplace(item.cacheKey, image);
            cache.emplace(item.aliasKey, std::move(image));
            ++added;
        }
        cmd->End();
        queue->Submit(1, &cmd, nullptr, nullptr);
        cmd->Wait();
        cmd->Return();
        return added;
    }

    void RuntimeUiSystem::BuildFrame()
    {
        PE_PROFILE_SCOPE("RuntimeUI BuildFrame");
        uint32_t quadCount = 0;
        uint32_t overlayQuadCount = 0;
        uint32_t textQuadCount = 0;

        // The authored scene-UI screen is base HUD chrome; draw it first so script-created
        // overlay screens (dynamic HUD content) always render on top. Overlay quads are all
        // brought to the display front in draw order, so the last screen drawn wins z-order.
        // Screen creation order differs between the editor and player frame pumps (the player
        // updates scripts before SyncSceneWidgets, the editor after), which otherwise lets
        // authored panels occlude script overlays in the player only. Pinning the scene-UI
        // screen to the back makes the layering host-independent.
        std::stable_partition(m_screens.begin(), m_screens.end(),
                              [](const Screen &screen)
                              { return screen.id == "__scene_ui"; });

        // Node actions run Lua that may mutate screens/widgets (set_ui, set_quad, remove), which
        // would invalidate the containers being iterated below — collect now, dispatch after.
        struct PendingAction
        {
            std::string screenId;
            std::string widgetId;
            NodeId *node;
            uint32_t nodeIndex;
            uint32_t nodeRevision;
            RuntimeUiWidgetState state;
            RuntimeUiWidgetState previousState;
        };
        std::vector<PendingAction> pendingActions;

        // A resize moves every quad once; that is a new layout, not markers following the world.
        const bool zoomSurfaceChanged =
            m_frameSurfaceWidth != m_zoomSurfaceWidth || m_frameSurfaceHeight != m_zoomSurfaceHeight;
        m_zoomSurfaceWidth = m_frameSurfaceWidth;
        m_zoomSurfaceHeight = m_frameSurfaceHeight;

        // Scene-authored panels keep their place; script quads drawn on them, from any screen, stay with them.
        std::vector<RuntimeUiZoomRect> zoomPanels;
        for (const Screen &screen : m_screens)
        {
            for (const Widget &widget : screen.widgets)
            {
                const bool panel = m_compactZoom > 1.0f &&
                                   screen.visible &&
                                   widget.visible &&
                                   widget.type == WidgetType::Quad &&
                                   widget.node;
                if (panel)
                    zoomPanels.push_back({widget.x, widget.y, widget.width, widget.height, false, true, true});
            }
        }

        for (Screen &screen : m_screens)
        {
            if (!screen.visible)
                continue;

            // Resolve quad z-order once per frame (SetQuad / new-widget creation only flag it).
            if (screen.needsSort)
            {
                SortQuadWidgets(screen);
                screen.needsSort = false;
            }

            RuntimeUiScreenDesc desc{};
            desc.id = screen.id;
            desc.title = screen.title.empty() ? MakeDefaultTitle(screen.id) : screen.title;
            desc.overlay = screen.overlay;
            desc.scrollable = screen.scrollable;
            desc.maxHeight = screen.maxHeight;

            std::vector<RuntimeUiZoomPlacement> zoomed;
            if (m_compactZoom > 1.0f)
            {
                std::vector<RuntimeUiZoomRect> rects;
                rects.reserve(screen.widgets.size());
                for (Widget &widget : screen.widgets)
                {
                    const bool quad = widget.visible && widget.type == WidgetType::Quad;
                    if (zoomSurfaceChanged)
                        widget.zoomMoves = 0;

                    if (quad)
                    {
                        const bool changed = widget.x != widget.zoomX ||
                                             widget.y != widget.zoomY ||
                                             widget.width != widget.zoomWidth ||
                                             widget.height != widget.zoomHeight;
                        if (widget.zoomSeen && changed && widget.zoomMoves < kZoomMarkerMoves)
                            ++widget.zoomMoves;

                        widget.zoomSeen = true;
                        widget.zoomX = widget.x;
                        widget.zoomY = widget.y;
                        widget.zoomWidth = widget.width;
                        widget.zoomHeight = widget.height;
                    }

                    const bool scriptQuad = screen.overlay && quad && !widget.node;
                    const bool hasText = !widget.label.empty() ||
                                         !widget.title.empty() ||
                                         !widget.subtitle.empty() ||
                                         !widget.textValue.empty() ||
                                         !widget.footer.empty();
                    const bool content = hasText || !widget.noInput || widget.zoomMoves < kZoomMarkerMoves;
                    rects.push_back({widget.x, widget.y, widget.width, widget.height, scriptQuad, false, content});
                }

                rects.insert(rects.end(), zoomPanels.begin(), zoomPanels.end());

                zoomed = ZoomRuntimeUiQuads(rects,
                                            static_cast<float>(m_frameSurfaceWidth),
                                            static_cast<float>(m_frameSurfaceHeight),
                                            m_compactZoom);
            }

            const bool open = m_backend->BeginScreen(desc);
            if (open)
            {
                size_t widgetIndex = 0;
                for (Widget &widget : screen.widgets)
                {
                    const RuntimeUiZoomPlacement zoom = widgetIndex < zoomed.size() ? zoomed[widgetIndex]
                                                                                    : RuntimeUiZoomPlacement{};
                    ++widgetIndex;
                    if (!widget.visible)
                    {
                        widget.state = {};
                        continue;
                    }

                    switch (widget.type)
                    {
                    case WidgetType::Text:
                        m_backend->Text(widget.label.c_str(), widget.textValue.c_str());
                        break;
                    case WidgetType::Number:
                        m_backend->Number(widget.label.c_str(), widget.numberValue);
                        break;
                    case WidgetType::Bool:
                        m_backend->Checkbox(widget.label.c_str(), widget.boolValue);
                        break;
                    case WidgetType::Button:
                        if (m_backend->Button(widget.label.c_str()))
                            widget.clicked = true;
                        break;
                    case WidgetType::Image:
                        if (widget.image)
                        {
                            RuntimeUiImageDesc imageDesc{};
                            imageDesc.image = widget.image;
                            imageDesc.label = widget.label.c_str();
                            imageDesc.width = widget.imageWidth;
                            imageDesc.height = widget.imageHeight;
                            imageDesc.tint = m_elementTint;

                            const float nativeWidth = widget.image->GetWidth_f();
                            const float nativeHeight = widget.image->GetHeight_f();
                            if (imageDesc.width <= 0.0f && imageDesc.height <= 0.0f)
                            {
                                imageDesc.width = nativeWidth;
                                imageDesc.height = nativeHeight;
                            }
                            else if (imageDesc.width <= 0.0f && imageDesc.height > 0.0f && nativeHeight > 0.0f)
                            {
                                imageDesc.width = imageDesc.height * nativeWidth / nativeHeight;
                            }
                            else if (imageDesc.height <= 0.0f && imageDesc.width > 0.0f && nativeWidth > 0.0f)
                            {
                                imageDesc.height = imageDesc.width * nativeHeight / nativeWidth;
                            }

                            m_backend->DrawImage(imageDesc);
                        }
                        break;
                    case WidgetType::Quad:
                    {
                        ++quadCount;
                        if (screen.overlay)
                            ++overlayQuadCount;
                        if (!widget.label.empty() || !widget.title.empty() || !widget.subtitle.empty() ||
                            !widget.textValue.empty() || !widget.footer.empty())
                            ++textQuadCount;
                        RuntimeUiQuadDesc quadDesc{};
                        quadDesc.id = widget.id.c_str();
                        quadDesc.label = widget.label.c_str();
                        quadDesc.title = widget.title.c_str();
                        quadDesc.subtitle = widget.subtitle.c_str();
                        quadDesc.body = widget.textValue.c_str();
                        quadDesc.footer = widget.footer.c_str();
                        quadDesc.image = widget.image;
                        quadDesc.backgroundImage = widget.backgroundImage;
                        quadDesc.x = widget.x * zoom.scale + zoom.offsetX;
                        quadDesc.y = widget.y * zoom.scale + zoom.offsetY;
                        quadDesc.z = widget.z;
                        quadDesc.width = widget.width * zoom.scale;
                        quadDesc.height = widget.height * zoom.scale;
                        quadDesc.fillColor = widget.fillColor;
                        quadDesc.borderColor = widget.borderColor;
                        quadDesc.accentColor = widget.accentColor;
                        quadDesc.textColor = widget.textColor;
                        const RuntimeUiColor &globalTint = widget.useBackgroundTint ? m_backgroundTint : m_elementTint;
                        quadDesc.imageTint = TintRgb(widget.imageTint, globalTint);
                        quadDesc.backgroundImageTint = TintRgb(widget.backgroundImageTint, globalTint);
                        quadDesc.node = widget.node;
                        quadDesc.draggable = widget.draggable;
                        quadDesc.selected = widget.selected;
                        quadDesc.visible = widget.visible;
                        quadDesc.bringToFront = widget.bringToFront;
                        quadDesc.noInput = widget.noInput;
                        // Same text proportions on desktop and Android: DPI is cancelled
                        // here, so do not reintroduce a platform readability bump.
                        quadDesc.cornerRadius = widget.cornerRadius * zoom.scale;
                        std::copy(std::begin(widget.imageCrop), std::end(widget.imageCrop), quadDesc.imageCrop);
                        quadDesc.radialSegments = widget.radialSegments;
                        quadDesc.radialFilled = widget.radialFilled;
                        quadDesc.fontScale = widget.fontScale * zoom.scale * zoom.textScale / m_frameUiScale;
                        quadDesc.textScale = m_textScale;
                        quadDesc.textFit = zoom.textFit;
                        quadDesc.textAlignH = widget.textAlignH;
                        quadDesc.textAlignV = widget.textAlignV;
                        quadDesc.textOffsetX = widget.textOffsetX * zoom.scale;
                        quadDesc.textOffsetY = widget.textOffsetY * zoom.scale;
                        quadDesc.textInsetRight = widget.textInsetRight * zoom.scale;
                        quadDesc.visualStyle = widget.visualStyle;
                        quadDesc.fit = widget.fit;
                        const RuntimeUiWidgetState previousState = widget.state;
                        widget.state = m_backend->Quad(quadDesc);
                        const RuntimeUiWidgetState &s = widget.state;
                        if (s.clicked && !widget.noInput)
                            PressHaptic();

                        const bool actionable = s.clicked || s.dragStarted || s.dragging || s.dragReleased ||
                                                s.hovered != previousState.hovered || s.down != previousState.down;
                        if (widget.node && actionable)
                        {
                            pendingActions.push_back({screen.id, widget.id, widget.node,
                                                      widget.nodeIndex, widget.nodeRevision,
                                                      widget.state, previousState});
                        }
                        break;
                    }
                    }
                }
            }
            m_backend->EndScreen();
        }

        PE_PROFILE_COUNTER("RuntimeUI.Quads", quadCount);
        PE_PROFILE_COUNTER("RuntimeUI.OverlayQuads", overlayQuadCount);
        PE_PROFILE_COUNTER("RuntimeUI.TextQuads", textQuadCount);

        for (const PendingAction &action : pendingActions)
        {
            DispatchRuntimeUiNodeAction(action.screenId, action.widgetId, action.node,
                                        action.nodeIndex, action.nodeRevision,
                                        action.state, action.previousState);
        }
    }

    void SetActiveRuntimeUi(RuntimeUiSystem *runtimeUi)
    {
        s_activeRuntimeUi = runtimeUi;
    }

    RuntimeUiSystem *GetActiveRuntimeUi()
    {
        return s_activeRuntimeUi;
    }
} // namespace pe
