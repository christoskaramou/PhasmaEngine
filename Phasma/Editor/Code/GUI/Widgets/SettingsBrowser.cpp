#include "SettingsBrowser.h"
#include "API/GraphicsApiSelection.h"
#include "API/RHI.h"
#include "Base/Process.h"
#include "ECS/Context.h"
#include "GUI/GUI.h"
#include "GUI/GUIState.h"
#include "GUI/Helpers.h"
#include "GUI/Widgets/PipelineControls.h"
#include "Scene/Scene.h"
#include "Systems/RendererSystem.h"
#ifdef PE_AUDIO
#include "Systems/AudioSystem.h"
#endif
#include "imgui/imgui.h"

namespace pe
{
    namespace
    {
        std::string Lower(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c)
                           {
                               return static_cast<char>(std::tolower(c));
                           });
            return s;
        }

        Scene *CurrentScene()
        {
            auto *renderer = GetGlobalSystem<RendererSystem>();
            return renderer ? &renderer->GetScene() : nullptr;
        }

        void DrawOwnerBanner(const char *ownerText,
                             const char *statusText = nullptr,
                             ui::StatusTone statusTone = ui::StatusTone::Success)
        {
            ImGui::TextDisabled("%s", ownerText);
            if (statusText && statusText[0])
            {
                ImGui::SameLine();
                ImGui::TextColored(ui::StatusColor(statusTone), "[%s]", statusText);
            }
            ImGui::Separator();
            ImGui::Spacing();
        }

        void DrawReadOnlyRow(const char *label, const std::string &value)
        {
            ImGui::TextDisabled("%s:", label);
            ImGui::SameLine();
            ImGui::TextWrapped("%s", value.empty() ? "(None)" : value.c_str());
        }

        void FocusItemIfMatching(const SettingsFocusRequest &focus, const char *key)
        {
            if (focus.active && focus.key == key)
                ImGui::SetScrollHereY(0.25f);
        }

        const char *StyleDisplayName(GUIStyle style)
        {
            switch (style)
            {
            case GUIStyle::Classic:
                return "Classic";
            case GUIStyle::Dark:
                return "Dark";
            case GUIStyle::Light:
                return "Light";
            case GUIStyle::Modern:
                return "Modern";
            case GUIStyle::Unity:
                return "Unity";
            case GUIStyle::Unreal:
                return "Unreal";
            default:
                return "Unknown";
            }
        }

        const char *AspectDisplayName(SceneViewAspectMode mode)
        {
            switch (mode)
            {
            case SceneViewAspectMode::Free:
                return "Free Aspect";
            case SceneViewAspectMode::Landscape16x9:
                return "16:9";
            case SceneViewAspectMode::Portrait9x16:
                return "9:16";
            case SceneViewAspectMode::Landscape19_5x9:
                return "19.5:9";
            case SceneViewAspectMode::Portrait9x19_5:
                return "9:19.5";
            case SceneViewAspectMode::Square1x1:
                return "1:1";
            default:
                return "Unknown";
            }
        }
    } // namespace

    void SettingsBrowser::OpenTo(const std::string &group, const std::string &section, const std::string &key)
    {
        m_open = true;
        m_focusWindow = true;

        const std::string normalizedGroup = Lower(group);
        if (normalizedGroup == "editor")
            m_activeGroup = Group::Editor;
        else if (normalizedGroup == "project")
            m_activeGroup = Group::Project;
        else if (normalizedGroup == "scene")
            m_activeGroup = Group::Scene;
        else if (normalizedGroup == "developer")
            m_activeGroup = Group::Developer;

        m_focus.section = section;
        m_focus.key = key;
        m_focus.active = !section.empty() || !key.empty();

        if (m_focus.active)
            m_filter[0] = '\0';
    }

    bool SettingsBrowser::MatchesFilter(const char *text) const
    {
        if (m_filter[0] == '\0')
            return true;

        const std::string query = Lower(m_filter);
        const std::string haystack = Lower(text ? text : "");
        return haystack.find(query) != std::string::npos;
    }

    void SettingsBrowser::RefreshProjectInfo()
    {
        m_projectSelection = ResolveProjectSelection();
        m_runtimeStartupScene = ReadRuntimeStartupScene();
        m_runtimeAudioMuted = ReadRuntimeAudioMuted();
        m_projectInfoLoaded = true;
    }

    void SettingsBrowser::DrawCategoryList(bool horizontal)
    {
        static constexpr const char *kLabels[] = {"Editor", "Project", "Scene", "Developer"};
        for (int i = 0; i < 4; ++i)
        {
            const Group group = static_cast<Group>(i);
            const bool selected = m_activeGroup == group;

            if (horizontal)
            {
                if (i > 0)
                    ImGui::SameLine();

                if (ImGui::Selectable(kLabels[i], selected, 0, ImVec2(ImGui::CalcTextSize(kLabels[i]).x + 16.0f, 0.0f)))
                    m_activeGroup = group;
            }
            else
            {
                if (ImGui::Selectable(kLabels[i], selected))
                    m_activeGroup = group;
            }
        }
    }

    void SettingsBrowser::DrawEditorPane()
    {
        DrawOwnerBanner("Owner: Editor preference (editor_config.json)");

        if (!m_gui)
            return;

        const bool focusAppearance = m_focus.active && m_focus.section == "Appearance";
        if (focusAppearance || MatchesFilter("Appearance Theme Style Density Font Scale"))
        {
            if (focusAppearance)
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);

            if (ImGui::CollapsingHeader("Appearance", ImGuiTreeNodeFlags_DefaultOpen))
            {
                static constexpr GUIStyle kStyles[] = {
                    GUIStyle::Modern,
                    GUIStyle::Dark,
                    GUIStyle::Light,
                    GUIStyle::Classic,
                    GUIStyle::Unity,
                    GUIStyle::Unreal,
                };

                FocusItemIfMatching(m_focus, "theme");
                if (ImGui::BeginCombo("Theme", StyleDisplayName(GUIState::s_guiStyle)))
                {
                    for (GUIStyle style : kStyles)
                    {
                        const bool selected = GUIState::s_guiStyle == style;
                        if (ImGui::Selectable(StyleDisplayName(style), selected))
                            m_gui->SetEditorStyle(style);

                        if (selected)
                            ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }

                FocusItemIfMatching(m_focus, "density");
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted("Density");
                ImGui::SameLine();
                if (ImGui::RadioButton("Comfortable", !GUIState::s_compactDensity))
                    m_gui->SetCompactDensity(false);

                ImGui::SameLine();
                if (ImGui::RadioButton("Compact", GUIState::s_compactDensity))
                    m_gui->SetCompactDensity(true);

                FocusItemIfMatching(m_focus, "font_scale");
                float fontScale = ImGui::GetIO().FontGlobalScale;
                if (ImGui::SliderFloat("Font Scale", &fontScale, 0.75f, 1.6f, "%.2fx"))
                    m_gui->SetEditorFontScale(fontScale);

                if (ImGui::SmallButton("Small (85%)"))
                    m_gui->SetEditorFontScale(0.85f);
                ImGui::SameLine();
                if (ImGui::SmallButton("Medium (100%)"))
                    m_gui->SetEditorFontScale(1.0f);
                ImGui::SameLine();
                if (ImGui::SmallButton("Large (125%)"))
                    m_gui->SetEditorFontScale(1.25f);
                ImGui::SameLine();
                if (ImGui::SmallButton("XL (150%)"))
                    m_gui->SetEditorFontScale(1.5f);
            }
        }

        const bool focusViewport = m_focus.active && m_focus.section == "Viewport & Overlays";
        if (focusViewport || MatchesFilter("Viewport Overlays Grid Gizmos Aspect Ratio"))
        {
            if (focusViewport)
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);

            if (ImGui::CollapsingHeader("Viewport & Overlays", ImGuiTreeNodeFlags_DefaultOpen))
            {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextDisabled("Grid and viewport aspect save with the scene; gizmo toggles are session-only.");
                ImGui::PopTextWrapPos();
                ImGui::Spacing();

                auto &settings = Settings::Get<SceneSettings>();
                ImGui::Checkbox("Grid", &settings.draw_grid);
                ImGui::Checkbox("Transform Gizmo", &GUIState::s_useTransformGizmo);
                ImGui::Checkbox("Light Gizmos", &GUIState::s_useLightGizmos);
                ImGui::Checkbox("Camera Gizmos", &GUIState::s_useCameraGizmos);
                ImGui::Checkbox("Collider Gizmos", &GUIState::s_useColliderGizmos);
                ImGui::Checkbox("NavMesh Gizmos", &GUIState::s_useNavMeshGizmos);
#if !defined(PE_WEB)
                ImGui::Checkbox("GI Probe Grid Gizmos", &GUIState::s_useProbeGridGizmos);
#endif
                ImGui::Checkbox("Audio Gizmos", &GUIState::s_useAudioGizmos);
                ImGui::Checkbox("Emitter Gizmos", &GUIState::s_useEmitterGizmos);
                ImGui::Checkbox("2D Physics Gizmos", &GUIState::s_usePhysics2DGizmos);
                ImGui::Checkbox("Orientation Gizmo", &GUIState::s_useOrientationGizmo);

                static constexpr SceneViewAspectMode kAspects[] = {
                    SceneViewAspectMode::Free,
                    SceneViewAspectMode::Landscape16x9,
                    SceneViewAspectMode::Portrait9x16,
                    SceneViewAspectMode::Landscape19_5x9,
                    SceneViewAspectMode::Portrait9x19_5,
                    SceneViewAspectMode::Square1x1,
                };

                if (ImGui::BeginCombo("Viewport Aspect", AspectDisplayName(settings.scene_view_aspect_mode)))
                {
                    for (SceneViewAspectMode mode : kAspects)
                    {
                        const bool selected = settings.scene_view_aspect_mode == mode;
                        if (ImGui::Selectable(AspectDisplayName(mode), selected))
                            m_gui->SetSceneViewAspectMode(mode);

                        if (selected)
                            ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }
            }
        }

        const bool focusLayout = m_focus.active && m_focus.section == "Layout";
        if (focusLayout || MatchesFilter("Layout Reset Dock"))
        {
            if (focusLayout)
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);

            if (ImGui::CollapsingHeader("Layout", ImGuiTreeNodeFlags_DefaultOpen))
            {
                if (ImGui::Button("Reset to Default Layout"))
                    m_gui->RequestDockReset();
                ui::ItemTooltip("Reset all editor panels to the default dock layout.");
            }
        }

        m_focus.active = false;
    }

    void SettingsBrowser::DrawProjectPane()
    {
        DrawOwnerBanner("Owner: Project (phasma_project.json)");

        if (!m_projectInfoLoaded)
            RefreshProjectInfo();

        const bool focusProject =
            m_focus.active &&
            (m_focus.section == "Project Paths" || m_focus.section == "Project Paths (Read-Only)");
        if (focusProject || MatchesFilter("Project Metadata Paths Assets Startup Scene"))
        {
            if (focusProject)
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);

            if (ImGui::CollapsingHeader("Project Paths (Read-Only)", ImGuiTreeNodeFlags_DefaultOpen))
            {
                FocusItemIfMatching(m_focus, "project_paths");
                DrawReadOnlyRow("Project Name", m_projectSelection.project.name);
                DrawReadOnlyRow("Source", ProjectSelectionSourceName(m_projectSelection.source));
                DrawReadOnlyRow("Manifest", m_projectSelection.loadedManifest
                                                ? PathUtf8(m_projectSelection.project.manifestPath)
                                                : "None (built-in assets root)");
                DrawReadOnlyRow("Project Root", PathUtf8(m_projectSelection.project.root));
                DrawReadOnlyRow("Assets Root", Path::Assets);

                FocusItemIfMatching(m_focus, "startup_scene");
                const std::string startup = !m_runtimeStartupScene.empty()
                                                ? m_runtimeStartupScene
                                                : PathUtf8(m_projectSelection.project.startupScene);
                DrawReadOnlyRow("Startup Scene", startup);

                if (!m_projectSelection.warning.empty())
                    ImGui::TextColored(ui::StatusColor(ui::StatusTone::Warning), "%s", m_projectSelection.warning.c_str());

                if (ImGui::Button("Refresh Project Info"))
                    RefreshProjectInfo();
            }
        }

#ifdef PE_AUDIO
        const bool focusAudio = m_focus.active && m_focus.section == "Audio";
        if (focusAudio || MatchesFilter("Audio Volume Mute Master Music SFX Ambient"))
        {
            if (focusAudio)
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);

            if (ImGui::CollapsingHeader("Audio", ImGuiTreeNodeFlags_DefaultOpen))
            {
                FocusItemIfMatching(m_focus, "audio_mute");
                DrawReadOnlyRow("Runtime Mute (phasma_settings.json)", m_runtimeAudioMuted ? "Muted" : "Unmuted");

                if (auto *audio = GetGlobalSystem<AudioSystem>())
                {
                    FocusItemIfMatching(m_focus, "master_volume");
                    float master = audio->GetMasterVolume();
                    if (ImGui::SliderFloat("Master Volume", &master, 0.0f, 1.0f, "%.2f"))
                        audio->SetMasterVolume(master);

                    FocusItemIfMatching(m_focus, "music_volume");
                    float music = audio->GetMusicVolume();
                    if (ImGui::SliderFloat("Music Volume", &music, 0.0f, 1.0f, "%.2f"))
                        audio->SetMusicVolume(music);

                    FocusItemIfMatching(m_focus, "sfx_volume");
                    float sfx = audio->GetSFXVolume();
                    if (ImGui::SliderFloat("SFX Volume", &sfx, 0.0f, 1.0f, "%.2f"))
                        audio->SetSFXVolume(sfx);

                    FocusItemIfMatching(m_focus, "ambient_volume");
                    float ambient = audio->GetAmbientVolume();
                    if (ImGui::SliderFloat("Ambient Volume", &ambient, 0.0f, 1.0f, "%.2f"))
                        audio->SetAmbientVolume(ambient);
                }
                else
                {
                    ImGui::TextDisabled("AudioSystem not initialized.");
                }
            }
        }
#endif

        m_focus.active = false;
    }

    void SettingsBrowser::DrawScenePane()
    {
        Scene *scene = CurrentScene();
        if (!scene)
        {
            DrawOwnerBanner("Owner: Active scene (saved with .pescene)", "No scene", ui::StatusTone::Warning);
            ImGui::TextDisabled("No active scene is loaded.");
            m_focus.active = false;
            return;
        }

        const bool dirty = scene->IsDirty();
        const bool hasPath = !scene->GetScenePath().empty();
        const char *saveStatus = dirty ? "Unsaved changes" : (hasPath ? "Saved" : "Not saved yet");
        const ui::StatusTone saveTone = (dirty || !hasPath) ? ui::StatusTone::Warning : ui::StatusTone::Success;
        DrawOwnerBanner("Owner: Active scene (saved with .pescene)", saveStatus, saveTone);

        bool anySceneVisible = false;
        bool changed = DrawSceneSettingsControls(&m_focus, m_filter, &anySceneVisible);

        const bool focusPipeline = m_focus.active && m_focus.section == "Pipeline";
        const bool showPipeline =
            focusPipeline ||
            MatchesFilter("Pipeline Render Mode Exposure HDR Linear Color Dynamic Rendering Script Graphics Preset "
                          "Shadows Virtual Shadow Maps Global Illumination GI RT Reflections SSAO GTAO SSR TAA FXAA "
                          "Bloom Depth of Field DOF Motion Blur Color Grading Auto Exposure Cluster Geometry LOD");
        if (showPipeline)
        {
            if (focusPipeline)
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);

            if (ImGui::CollapsingHeader("Pipeline", ImGuiTreeNodeFlags_DefaultOpen))
            {
                if (DrawPipelineControls(&m_focus))
                    changed = true;
            }
        }

        if (!anySceneVisible && !showPipeline)
            ImGui::TextDisabled("No matching scene settings.");

        if (changed)
        {
            scene->MarkDirty();
            if (m_gui)
                m_gui->NotifyChange();
        }

        m_focus.active = false;
    }

    void SettingsBrowser::DrawDeveloperPane()
    {
        DrawOwnerBanner("Owner: Session / Developer tools");

        if (!m_gui)
            return;

        const bool focusGraphics = m_focus.active && m_focus.section == "Graphics";
        if (focusGraphics || MatchesFilter("Graphics RHI API GPU Device Capabilities Ray Tracing Dynamic Rendering"))
        {
            if (focusGraphics)
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);

            if (ImGui::CollapsingHeader("Graphics", ImGuiTreeNodeFlags_DefaultOpen))
            {
                FocusItemIfMatching(m_focus, "graphics_diagnostics");
                const RHI::Caps &caps = RHII.GetCaps();
                DrawReadOnlyRow("Graphics API", GraphicsApiConfigName(RHII.GetApi()));
                DrawReadOnlyRow("GPU Device", RHII.GetGpuName());
                DrawReadOnlyRow("Ray Tracing", caps.rayTracing ? "Supported" : "Not supported");
                DrawReadOnlyRow("Dynamic Rendering", caps.dynamicRendering ? "Supported" : "Not supported");
                DrawReadOnlyRow("Mesh Shaders", caps.meshShaders ? "Supported" : "Not supported");
                DrawReadOnlyRow("Buffer Device Address", caps.bufferDeviceAddress ? "Supported" : "Not supported");
            }
        }

#if !defined(PE_WEB)
        const bool focusServices = m_focus.active && m_focus.section == "Services";
        if (focusServices || MatchesFilter("Services MCP Server Codebase Index"))
        {
            if (focusServices)
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);

            if (ImGui::CollapsingHeader("Services", ImGuiTreeNodeFlags_DefaultOpen))
            {
                FocusItemIfMatching(m_focus, "mcp_server");
                bool mcpRunning = m_gui->IsMcpServerRunning();
                if (ImGui::Checkbox("MCP Server", &mcpRunning))
                    m_gui->SetMcpServerEnabled(mcpRunning);

                ImGui::SameLine();
                ImGui::TextColored(ui::StatusColor(mcpRunning ? ui::StatusTone::Success : ui::StatusTone::Warning),
                                   "[%s]",
                                   mcpRunning ? "Running" : "Stopped");

                ImGui::Spacing();
                const bool indexing = m_gui->IsIndexing();
                if (indexing)
                {
                    ImGui::Text("Codebase Index: Indexing (%d / %d)",
                                m_gui->GetIndexProgress(),
                                m_gui->GetIndexTotal());
                    if (ImGui::Button("Cancel Indexing"))
                        m_gui->CancelCodebaseIndexing();
                }
                else
                {
                    if (m_gui->HasCodebaseIndex())
                        ImGui::Text("Codebase Index: Ready (%zu entries)", m_gui->GetCodebaseEntryCount());
                    else
                        ImGui::TextDisabled("Codebase Index: Not built");

                    if (ImGui::Button("Index Codebase"))
                        m_gui->StartCodebaseIndexing(false);
                    ImGui::SameLine();
                    if (ImGui::Button("Rebuild Index"))
                        m_gui->StartCodebaseIndexing(true);
                }
            }
        }
#endif

        if (MatchesFilter("Debug UI ImGui Demo Window"))
        {
            if (ImGui::CollapsingHeader("Debug UI", ImGuiTreeNodeFlags_DefaultOpen))
                ImGui::Checkbox("Dear ImGui Demo Window", &m_gui->ShowDemoWindowRef());
        }

        m_focus.active = false;
    }

    void SettingsBrowser::Update()
    {
        if (!m_open)
            return;

        ImGui::SetNextWindowSize(ImVec2(760.0f, 540.0f), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSizeConstraints(ImVec2(420.0f, 320.0f), ImVec2(FLT_MAX, FLT_MAX));
        if (m_focusWindow)
        {
            ImGui::SetNextWindowFocus();
            m_focusWindow = false;
        }

        if (!ImGui::Begin(m_name.c_str(), &m_open))
        {
            ImGui::End();
            return;
        }

        const bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
        if (focused && !ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        {
            m_open = false;
            ImGui::End();
            return;
        }

        const bool hasFilter = m_filter[0] != '\0';
        const float clearWidth = hasFilter ? (ImGui::CalcTextSize("Clear").x + ImGui::GetStyle().FramePadding.x * 2.0f + ImGui::GetStyle().ItemSpacing.x) : 0.0f;
        ImGui::SetNextItemWidth(-clearWidth - FLT_MIN);
        ImGui::InputTextWithHint("##SettingsFilter", "Filter settings sections...", m_filter, sizeof(m_filter));
        if (hasFilter)
        {
            ImGui::SameLine();
            if (ImGui::Button("Clear"))
                m_filter[0] = '\0';
        }

        ImGui::Separator();

        const bool twoPane = ImGui::GetContentRegionAvail().x >= 560.0f;
        if (twoPane)
        {
            if (ImGui::BeginChild("##SettingsSidebar", ImVec2(150.0f, 0.0f), true))
                DrawCategoryList(false);
            ImGui::EndChild();

            ImGui::SameLine();
        }
        else
        {
            DrawCategoryList(true);
            ImGui::Separator();
        }

        if (ImGui::BeginChild("##SettingsContent", ImVec2(0.0f, 0.0f), false))
        {
            switch (m_activeGroup)
            {
            case Group::Editor:
                DrawEditorPane();
                break;
            case Group::Project:
                DrawProjectPane();
                break;
            case Group::Scene:
                DrawScenePane();
                break;
            case Group::Developer:
                DrawDeveloperPane();
                break;
            }
        }
        ImGui::EndChild();

        ImGui::End();
    }
} // namespace pe
