#include "GUI.h"
#include "Agent/EditorMcp.h"
#include "Agent/EditorToolCatalog.h"
#include "Agent/EditorToolRuntime.h"
#include "API/Command.h"
#include "API/GraphicsApiSelection.h"
#include "API/Image.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "GUI/Backends/GUIBackend.h"
#include "GUIState.h"
#include "Helpers.h"
#include "Particles/ParticleManager.h"
#include "Runtime/RuntimePlaySession.h"
#include "Runtime/RuntimeStartup.h"
#include "Script/Bindings/Input/InputState.h"
#include "Script/ScriptRuntimeHooks.h"
#include "Script/ScriptSystem.h"
#include "Scene/SelectionManager.h"
#include "Scene/SceneHost.h"
#include "UI/RuntimeUi.h"
#include "IconsFontAwesome.h"
#include "Scene/ModelAsset.h"
#include "Scene/ModelAssetCooked.h"
#include "Scene/SceneAccess.h"
#include "Scene/Scene.h"
#include "Systems/RendererSystem.h"
#include "Widgets/AskPhasma.h"
#include "Widgets/BuildGameDialog.h"
#include "Widgets/CameraWidget.h"
#include "Widgets/Console.h"
#include "Widgets/FileBrowser.h"
#include "Widgets/FileSelector.h"
#include "Widgets/Hierarchy.h"
#include "Widgets/LightWidget.h"
#include "Widgets/Loading.h"
#include "Widgets/MapPainter.h"
#include "Widgets/TerrainBrush.h"
#include "Widgets/MeshWidget.h"
#include "Widgets/ProfilerWidget.h"
#include "Widgets/Particles.h"
#include "Widgets/Properties.h"
#include "Widgets/PrefabViewer.h"
#include "Widgets/CommandPalette.h"
#include "Widgets/RuntimeUiPalette.h"
#include "Widgets/SceneScripts.h"
#include "Widgets/SceneView.h"
#include "Widgets/ScriptEditor.h"
#include "Widgets/SettingsBrowser.h"
#include "Widgets/ShaderEditor.h"
#include "Widgets/SpriteEditor.h"
#include "Phasma/MCP/Codebase/CodebaseIndexer.h"
#include "Widgets/TransformWidget.h"
#ifdef PE_PHYSICS
#include "Widgets/PhysicsWidget.h"
#endif
#ifdef PE_PHYSICS2D
#include "Widgets/Physics2DWidget.h"
#endif
#ifdef PE_AUDIO
#include "Widgets/AudioWidget.h"
#endif
#include "UndoRedo.h"
#include <nlohmann/json.hpp>
#include "imgui/ImGuizmo.h"
#include "imgui/imgui_internal.h"
#include "Base/Process.h"

#if defined(PE_WEB)
#include "Render/SceneScreenshot.h"
#endif

namespace pe
{
    namespace
    {
#if defined(PE_WEB)
        // Downloads the scene as it is now, unsaved edits included, through the browser. Not a save: the scene stays
        // dirty, and its project file and the browser storage are not touched.
        bool ExportScene()
        {
            Scene *scene = GetActiveScene();
            if (!scene)
            {
                Log::Error("Scene export failed: no scene");
                return false;
            }

            // A scene stores its file paths relative to its own folder, so they are written as a save there would.
            const std::string name = scene->GetSceneName() + ".pescene";
            const std::filesystem::path file = std::filesystem::path("/tmp") / name;
            std::filesystem::path sceneDir = scene->GetScenePath().parent_path();
            if (scene->GetScenePath().empty())
                sceneDir = std::filesystem::path(Path::Assets) / "Scenes";

            const bool written = scene->WriteSceneFile(file, sceneDir);
            if (written)
            {
                PeWebDownloadFile(file.c_str(), "application/json");
                Log::Info("Scene exported: " + name);
            }
            else
            {
                Log::Error("Scene export failed: " + name);
            }

            std::error_code ec;
            std::filesystem::remove(file, ec);
            return written;
        }

        void ShowExportSceneMenuItem()
        {
            if (ImGui::MenuItem("Download Scene (.pescene)"))
                ExportScene();

            ui::ItemTooltip("Download the current scene as a .pescene file. This does not save it.");
        }
#endif

        // The launcher copies PhasmaEditorModule.dll to a versioned name at start, so a rebuilt DLL is
        // picked up by Tools > Reload Module (or a restart): the status bar shows which build runs and
        // flags a newer one.
        struct ModuleBuildInfo
        {
            std::filesystem::file_time_type loaded{};
            std::filesystem::file_time_type onDisk{};
            bool valid = false;
            bool stale = false;
            bool warned = false;
            double nextCheck = 0.0;
        };
        ModuleBuildInfo s_moduleBuild;

        std::filesystem::path EditorModulePath()
        {
#if defined(PE_WIN32)
            const char *name = "PhasmaEditorModule.dll";
#else
            const char *name = "libPhasmaEditorModule.so";
#endif
            return std::filesystem::path(reinterpret_cast<const char8_t *>(Path::Executable.c_str())) / name;
        }

        std::string FormatFileTime(std::filesystem::file_time_type t)
        {
            const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                t - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
            const std::time_t tt = std::chrono::system_clock::to_time_t(sys);
            std::tm tm{};
#if defined(PE_WIN32)
            localtime_s(&tm, &tt);
#else
            localtime_r(&tt, &tm);
#endif
            char buf[32];
            std::strftime(buf, sizeof(buf), "%H:%M:%S", &tm);
            return buf;
        }

        // Clip hot reload: a .pemesh the Animator re-saved swaps its clips into the live model when the skeleton on
        // disk still matches (bone names and parents), so new actions play without a scene reload. Geometry,
        // materials and a changed skeleton still need the scene reloaded.
        std::unordered_map<ModelAsset *, std::filesystem::file_time_type> s_modelStamps;
        double s_modelStampsNext = 0.0;

        void RefreshModelClips(double now)
        {
            if (now < s_modelStampsNext)
                return;
            s_modelStampsNext = now + 2.0;
            Scene *scene = GetActiveScene();
            if (!scene)
                return;
            std::unordered_map<ModelAsset *, std::filesystem::file_time_type> alive;
            for (ModelAsset *model : scene->GetModels())
            {
                if (!model || !ModelAssetCooked::IsCookedPath(model->GetFilePath()))
                    continue;
                std::error_code ec;
                const auto stamp = std::filesystem::last_write_time(model->GetFilePath(), ec);
                if (ec)
                    continue;
                const auto seen = s_modelStamps.find(model);
                alive[model] = stamp;
                if (seen == s_modelStamps.end() || seen->second == stamp)
                    continue;
                const std::string path = model->GetFilePath().generic_string();
                Skeleton skeleton;
                std::vector<AnimationClip> clips;
                if (!ModelAssetCooked::ReadAnimations(model->GetFilePath(), skeleton, clips))
                {
                    PE_WARN("[Editor] %s changed on disk but could not be read; clips kept", path.c_str());
                    continue;
                }
                const Skeleton &live = model->GetSkeleton();
                bool same = skeleton.GetBoneCount() == live.GetBoneCount();
                for (int i = 0; same && i < live.GetBoneCount(); i++)
                    same = skeleton.bones[i].name == live.bones[i].name &&
                           skeleton.bones[i].parentIndex == live.bones[i].parentIndex;
                if (!same)
                {
                    PE_WARN("[Editor] %s changed its skeleton on disk; reload the scene to pick it up", path.c_str());
                    continue;
                }
                model->GetMutableAnimations() = std::move(clips);
                PE_INFO("[Editor] Reloaded %zu clip(s) from %s", model->GetAnimations().size(), path.c_str());
            }
            s_modelStamps.swap(alive);
        }

        void RefreshModuleBuild(double now)
        {
            if (now < s_moduleBuild.nextCheck)
                return;
            s_moduleBuild.nextCheck = now + 2.0;
            std::error_code ec;
            const auto stamp = std::filesystem::last_write_time(EditorModulePath(), ec);
            if (ec)
                return;
            if (!s_moduleBuild.valid)
            {
                s_moduleBuild.loaded = stamp;
                s_moduleBuild.valid = true;
                PE_INFO("[Module] running the PhasmaEditorModule build of %s", FormatFileTime(stamp).c_str());
            }
            s_moduleBuild.onDisk = stamp;
            s_moduleBuild.stale = stamp != s_moduleBuild.loaded;
            if (s_moduleBuild.stale && !s_moduleBuild.warned)
            {
                s_moduleBuild.warned = true;
                PE_WARN("[Module] PhasmaEditorModule rebuilt at %s but this editor still runs the %s build - use Reload Module",
                        FormatFileTime(stamp).c_str(), FormatFileTime(s_moduleBuild.loaded).c_str());
            }
        }
    } // namespace

    namespace
    {
        constexpr float kToolbarHeight = 35.0f;
        constexpr const char *kEditorGuiStyleKey = "gui_style";
        constexpr const char *kEditorCompactDensityKey = "compact_density";
        constexpr const char *kEditorFontScaleKey = "font_scale";
        constexpr const char *kEditorModeKey = "editor_mode";
        constexpr float kMinEditorFontScale = 0.5f;
        constexpr float kMaxEditorFontScale = 2.5f;

        // Agent mode: viewport + console only, a three-menu bar, no toolbar or status bar.
        // Each mode keeps its own dock layout (.ini) and open-panel set (.json).
        bool s_agentMode = false;

        // Startup mode follows the launcher: coding-agent CLIs export these to their child processes.
        bool LaunchedByAgent()
        {
            for (const char *var : {"AI_AGENT", "CLAUDECODE", "CODEX_THREAD_ID", "CODEX_SANDBOX", "GEMINI_CLI"})
            {
                const char *value = std::getenv(var);
                if (value && *value)
                    return true;
            }

            return false;
        }

        float ToolbarHeight()
        {
            return s_agentMode ? 0.0f : kToolbarHeight;
        }

        std::string LayoutIniPath()
        {
            return Path::Assets + (s_agentMode ? "imgui_agent.ini" : "imgui.ini");
        }

        std::string WindowStatePath()
        {
            return Path::Assets + (s_agentMode ? "editor_windows_agent.json" : "editor_windows.json");
        }

        bool IsScriptTestFailureLine(const std::string &line)
        {
            return line.find("[FAIL]") != std::string::npos ||
                   line.find("FAIL:") != std::string::npos ||
                   line.find("[ERROR]") != std::string::npos ||
                   line.rfind("error:", 0) == 0;
        }

        bool IsScriptTestWarningLine(const std::string &line)
        {
            return line.find("[WARN]") != std::string::npos;
        }

        std::string StripScriptTestSeverityPrefix(const std::string &line)
        {
            if (line.rfind("[ERROR] ", 0) == 0)
                return line.substr(8);
            if (line.rfind("[WARN] ", 0) == 0)
                return line.substr(7);
            return line;
        }

        bool IsPortableRelativePath(const std::filesystem::path &path)
        {
            if (path.empty() || path.is_absolute())
                return false;

            auto it = path.begin();
            return it == path.end() || *it != "..";
        }

        std::string MakePortableStartupScenePath(const std::filesystem::path &scenePath)
        {
            if (scenePath.empty())
                return {};

            std::error_code ec;
            std::filesystem::path normalizedScene = std::filesystem::weakly_canonical(scenePath, ec);
            if (ec)
                normalizedScene = scenePath.lexically_normal();

            ec.clear();
            std::filesystem::path assetsRoot = std::filesystem::weakly_canonical(Path::Assets, ec);
            if (ec)
                assetsRoot = std::filesystem::path(Path::Assets).lexically_normal();

            ec.clear();
            const std::filesystem::path fromAssets = std::filesystem::relative(normalizedScene, assetsRoot, ec);
            if (!ec && IsPortableRelativePath(fromAssets))
                return (std::filesystem::path("Assets") / fromAssets).generic_string();

            return scenePath.generic_string();
        }

        std::string SlugifyEditorToken(const std::string &value)
        {
            std::string out;
            out.reserve(value.size());
            bool separator = false;
            for (unsigned char c : value)
            {
                if (std::isalnum(c) || c == '_')
                {
                    out.push_back(static_cast<char>(std::tolower(c)));
                    separator = false;
                }
                else if (!out.empty() && !separator)
                {
                    out.push_back('_');
                    separator = true;
                }
            }
            while (!out.empty() && out.back() == '_')
                out.pop_back();
            return out;
        }

        std::string NormalizeEditorActionId(const std::string &value)
        {
            std::string out;
            out.reserve(value.size());
            bool separator = false;
            for (unsigned char c : value)
            {
                if (std::isalnum(c) || c == '_')
                {
                    out.push_back(static_cast<char>(std::tolower(c)));
                    separator = false;
                }
                else if (!out.empty() && !separator)
                {
                    out.push_back('.');
                    separator = true;
                }
            }
            while (!out.empty() && out.back() == '.')
                out.pop_back();
            return out;
        }

        std::string NormalizeWindowSelector(const std::string &value)
        {
            std::string id = NormalizeEditorActionId(value);
            if (id.rfind("window.", 0) == 0)
                id = id.substr(7);
            std::replace(id.begin(), id.end(), '.', '_');
            return id;
        }

        nlohmann::json ParseEditorActionArgs(const std::string &argsJson)
        {
            if (argsJson.empty())
                return nlohmann::json::object();

            nlohmann::json args = nlohmann::json::parse(argsJson, nullptr, false);
            return args.is_object() ? args : nlohmann::json::object();
        }

        bool ResolveRequestedBool(bool current, const nlohmann::json &args, bool &value, std::string &error)
        {
            if (args.contains("open"))
            {
                if (!args["open"].is_boolean())
                {
                    error = "open must be a boolean";
                    return false;
                }
                value = args["open"].get<bool>();
                return true;
            }

            std::string state = args.value("state", "toggle");
            std::transform(state.begin(), state.end(), state.begin(),
                           [](unsigned char c)
                           { return static_cast<char>(std::tolower(c)); });

            if (state == "toggle")
                value = !current;
            else if (state == "open" || state == "show" || state == "shown" || state == "on" || state == "true")
                value = true;
            else if (state == "closed" || state == "close" || state == "hide" || state == "hidden" || state == "off" || state == "false")
                value = false;
            else
            {
                error = "state must be toggle, open, or closed";
                return false;
            }
            return true;
        }

        const char *StyleId(GUIStyle style)
        {
            switch (style)
            {
            case GUIStyle::Classic:
                return "classic";
            case GUIStyle::Dark:
                return "dark";
            case GUIStyle::Light:
                return "light";
            case GUIStyle::Modern:
                return "modern";
            case GUIStyle::Unity:
                return "unity";
            case GUIStyle::Unreal:
                return "unreal";
            default:
                return "unknown";
            }
        }

        const char *StyleLabel(GUIStyle style)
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

        const char *SceneViewAspectId(SceneViewAspectMode mode)
        {
            switch (mode)
            {
            case SceneViewAspectMode::Free:
                return "free";
            case SceneViewAspectMode::Landscape16x9:
                return "16_9";
            case SceneViewAspectMode::Portrait9x16:
                return "9_16";
            case SceneViewAspectMode::Landscape19_5x9:
                return "19_5_9";
            case SceneViewAspectMode::Portrait9x19_5:
                return "9_19_5";
            case SceneViewAspectMode::Square1x1:
                return "1_1";
            default:
                return "unknown";
            }
        }

        const char *SceneViewAspectLabel(SceneViewAspectMode mode)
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

        std::optional<SceneViewAspectMode> SceneViewAspectFromId(std::string id)
        {
            std::transform(id.begin(), id.end(), id.begin(),
                           [](unsigned char c)
                           { return static_cast<char>(std::tolower(c)); });
            std::replace(id.begin(), id.end(), ':', '_');
            std::replace(id.begin(), id.end(), '.', '_');
            std::replace(id.begin(), id.end(), 'x', '_');

            if (id == "free" || id == "default")
                return SceneViewAspectMode::Free;
            if (id == "16_9" || id == "landscape_16_9")
                return SceneViewAspectMode::Landscape16x9;
            if (id == "9_16" || id == "portrait_9_16" || id == "phone")
                return SceneViewAspectMode::Portrait9x16;
            if (id == "19_5_9" || id == "landscape_19_5_9")
                return SceneViewAspectMode::Landscape19_5x9;
            if (id == "9_19_5" || id == "portrait_9_19_5" || id == "android")
                return SceneViewAspectMode::Portrait9x19_5;
            if (id == "1_1" || id == "square")
                return SceneViewAspectMode::Square1x1;
            return std::nullopt;
        }

        void SetSceneViewAspectMode(SceneViewAspectMode mode)
        {
            auto &settings = Settings::Get<SceneSettings>();
            if (settings.scene_view_aspect_mode == mode)
                return;

            settings.scene_view_aspect_mode = mode;
            if (RendererSystem *rs = GetGlobalSystem<RendererSystem>())
            {
                rs->ResetTAAHistory();
                rs->GetScene().MarkDirty();
                rs->GetGUI().NotifyChange();
            }
        }

        void PersistEditorLayoutSettings();

        bool ApplyEditorStyle(const std::string &styleId, std::string &error, bool persist = true)
        {
            std::string style = NormalizeEditorActionId(styleId);
            if (style.rfind("layout.style.", 0) == 0)
                style = style.substr(13);

            if (style == "classic")
            {
                GUIState::s_guiStyle = GUIStyle::Classic;
                ui::ApplyTheme(GUIState::s_guiStyle, GUIState::s_compactDensity);
            }
            else if (style == "dark")
            {
                GUIState::s_guiStyle = GUIStyle::Dark;
                ui::ApplyTheme(GUIState::s_guiStyle, GUIState::s_compactDensity);
            }
            else if (style == "light")
            {
                GUIState::s_guiStyle = GUIStyle::Light;
                ui::ApplyTheme(GUIState::s_guiStyle, GUIState::s_compactDensity);
            }
            else if (style == "modern")
            {
                GUIState::s_guiStyle = GUIStyle::Modern;
                ui::ApplyTheme(GUIState::s_guiStyle, GUIState::s_compactDensity);
            }
            else if (style == "unity")
            {
                GUIState::s_guiStyle = GUIStyle::Unity;
                ui::ApplyTheme(GUIState::s_guiStyle, GUIState::s_compactDensity);
            }
            else if (style == "unreal")
            {
                GUIState::s_guiStyle = GUIStyle::Unreal;
                ui::ApplyTheme(GUIState::s_guiStyle, GUIState::s_compactDensity);
            }
            else
            {
                error = "unknown style: " + styleId;
                return false;
            }
            if (persist)
                PersistEditorLayoutSettings();
            return true;
        }

        void SetCompactDensityInternal(bool compact, bool persist = true)
        {
            GUIState::s_compactDensity = compact;
            if (ImGui::GetCurrentContext())
                ui::ApplyTheme(GUIState::s_guiStyle, GUIState::s_compactDensity);
            if (persist)
                PersistEditorLayoutSettings();
        }

        void SetEditorFontScale(float scale, bool persist = true)
        {
            if (!ImGui::GetCurrentContext())
                return;
            ImGui::GetIO().FontGlobalScale = std::clamp(scale, kMinEditorFontScale, kMaxEditorFontScale);
            if (persist)
                PersistEditorLayoutSettings();
        }

        nlohmann::ordered_json LoadEditorConfigObject(const std::filesystem::path &path)
        {
            std::ifstream in(path);
            if (!in)
                return nlohmann::ordered_json::object();
            nlohmann::ordered_json j = nlohmann::ordered_json::parse(in, nullptr, false);
            return j.is_object() ? j : nlohmann::ordered_json::object();
        }

        void PersistEditorLayoutSettings()
        {
            if (!ImGui::GetCurrentContext())
                return;

            const std::filesystem::path path = RuntimeEditorConfigWritePath({});
            nlohmann::ordered_json j = LoadEditorConfigObject(path);
            j[kEditorGuiStyleKey] = StyleId(GUIState::s_guiStyle);
            j[kEditorCompactDensityKey] = GUIState::s_compactDensity;
            j[kEditorFontScaleKey] = ImGui::GetIO().FontGlobalScale;
            j.erase(kEditorModeKey);

            std::error_code ec;
            std::filesystem::create_directories(path.parent_path(), ec);
            std::ofstream out(path);
            if (!out)
            {
                PE_WARN("[editor_config] Could not write layout settings: %s", path.generic_string().c_str());
                return;
            }
            out << j.dump(2) << '\n';
        }

        void ApplyPersistedEditorLayoutSettings()
        {
            const nlohmann::ordered_json j = LoadEditorConfigObject(RuntimeEditorConfigPath({}));
            if (j.contains(kEditorCompactDensityKey) && j[kEditorCompactDensityKey].is_boolean())
                GUIState::s_compactDensity = j[kEditorCompactDensityKey].get<bool>();
            if (j.contains(kEditorGuiStyleKey) && j[kEditorGuiStyleKey].is_string())
            {
                std::string error;
                ApplyEditorStyle(j[kEditorGuiStyleKey].get<std::string>(), error, false);
            }
            if (j.contains(kEditorFontScaleKey) && j[kEditorFontScaleKey].is_number())
                SetEditorFontScale(j[kEditorFontScaleKey].get<float>(), false);
            s_agentMode = LaunchedByAgent();
            ui::ApplyTheme(GUIState::s_guiStyle, GUIState::s_compactDensity);
        }

        float FontScaleForPreset(const std::string &preset, bool &ok)
        {
            std::string value = NormalizeEditorActionId(preset);
            if (value.rfind("layout.font.", 0) == 0)
                value = value.substr(12);

            ok = true;
            if (value == "small")
                return 0.85f;
            if (value == "medium")
                return 1.0f;
            if (value == "large")
                return 1.25f;
            if (value == "extra.large" || value == "extra_large" || value == "extra")
                return 1.5f;

            ok = false;
            return 1.0f;
        }

        const char *RenderModeDisplayName(RenderMode mode)
        {
            switch (mode)
            {
            case RenderMode::Raster:
                return "Raster";
            case RenderMode::Hybrid:
                return "Hybrid";
            case RenderMode::RayTracing:
                return "Ray Tracing";
            case RenderMode::PathTracing:
                return "Path Tracing";
            case RenderMode::LivePathTracing:
                return "Live Path Tracing";
            default:
                return "Unknown";
            }
        }

        std::string FormatDetail(const char *fmt, float value)
        {
            char buf[64];
            snprintf(buf, sizeof(buf), fmt, value);
            return buf;
        }

        nlohmann::json BuildSettingsSearchEntries(const SceneSettings &s, const GUI &gui)
        {
            nlohmann::json list = nlohmann::json::array();

            auto add = [&](const char *label,
                           const char *group,
                           const char *section,
                           const char *key,
                           const std::string &detail,
                           const char *aliases)
            {
                list.push_back({
                    {"id", "window.settings"},
                    {"label", label},
                    {"category", std::string("Settings / ") + group},
                    {"detail", detail},
                    {"aliases", aliases},
                    {"args", {{"group", group}, {"section", section}, {"key", key}}},
                });
            };

            auto onOff = [](bool v) -> std::string
            {
                return v ? "On" : "Off";
            };

            const std::string scalePct = std::to_string(static_cast<int>(std::lround(s.render_scale * 100.0f))) + "%";
            const std::string fontPct =
                std::to_string(static_cast<int>(std::lround(ImGui::GetIO().FontGlobalScale * 100.0f))) + "%";

            add("Exposure (EV)", "Scene", "Pipeline", "exposure_ev",
                FormatDetail("%+.2f EV", s.exposure_ev),
                "brightness exposure ev dark bright tonemap");
            add("Present Mode / Frame Sync", "Scene", "Rendering", "preferred_present_mode",
                RHII.PresentModeToString(s.preferred_present_mode),
                "vsync v-sync sync fifo mailbox immediate tearing fps");
            add("Render Resolution / Scale", "Scene", "Rendering", "render_scale",
                scalePct,
                "quality scale resolution sharpening pixels");
            add("Render Mode", "Scene", "Pipeline", "render_mode",
                RenderModeDisplayName(s.render_mode),
                "raster hybrid ray tracing path tracing rt");
            add("HDR Scene Color", "Scene", "Pipeline", "hdr",
                onOff(s.hdr),
                "hdr high dynamic range color");
            add("Linear Color", "Scene", "Pipeline", "linear_color",
                onOff(s.linear_color),
                "linear srgb color space gamma");
            add("Dynamic Rendering", "Scene", "Pipeline", "dynamic_rendering",
                onOff(s.dynamic_rendering),
                "render pass dynamic rendering");
            add("Pipeline Script", "Scene", "Pipeline", "pipeline_script",
                s.pipeline_script.empty() ? "Default" : s.pipeline_script,
                "pipeline lua render graph script");
            add("Graphics Preset", "Scene", "Pipeline", "graphics_preset",
                "",
                "quality preset low medium high ultra custom performance");

            add("Shadows", "Scene", "Pipeline", "shadows", onOff(s.shadows), "shadow map cascade csm");
            add("Virtual Shadow Maps", "Scene", "Pipeline", "virtual_shadow_maps",
                onOff(s.virtual_shadow_maps), "vsm virtual shadow map clipmap");
            add("Global Illumination", "Scene", "Pipeline", "global_illumination",
                onOff(s.global_illumination), "gi indirect lighting probes bounce");
            add("RT Reflections", "Scene", "Pipeline", "rt_reflections",
                onOff(s.rt_reflections), "ray traced reflections mirror glossy");
            add("SSAO", "Scene", "Pipeline", "ssao", onOff(s.ssao), "ambient occlusion screen space ao");
            add("GTAO", "Scene", "Pipeline", "gtao", onOff(s.gtao), "ground truth ambient occlusion ao");
            add("SSR", "Scene", "Pipeline", "ssr", onOff(s.ssr), "screen space reflections");
            add("TAA", "Scene", "Pipeline", "taa", onOff(s.taa), "temporal anti aliasing antialiasing aa");
            add("FXAA", "Scene", "Pipeline", "fxaa", onOff(s.fxaa), "fast approximate anti aliasing antialiasing aa");
            add("Bloom", "Scene", "Pipeline", "bloom", onOff(s.bloom), "glow glare lens bloom");
            add("Depth of Field", "Scene", "Pipeline", "dof", onOff(s.dof), "dof bokeh focus blur");
            add("Motion Blur", "Scene", "Pipeline", "motion_blur", onOff(s.motion_blur), "camera velocity blur");
            add("Color Grading", "Scene", "Pipeline", "color_grading",
                onOff(s.color_grading), "lut saturation contrast lift gamma gain");
            add("Auto Exposure", "Scene", "Pipeline", "auto_exposure",
                onOff(s.auto_exposure), "eye adaptation histogram exposure");
            add("Cluster Geometry", "Scene", "Pipeline", "cluster_geometry",
                onOff(s.cluster_geometry), "meshlet nanite cluster streaming");
            add("LOD", "Scene", "Pipeline", "lod_enabled",
                onOff(s.lod_enabled), "level of detail mesh simplify distance");

            add("Atmosphere", "Scene", "Atmosphere", "atmosphere",
                onOff(s.atmosphere), "sky aerial perspective scattering");
            add("Clouds", "Scene", "Atmosphere", "clouds",
                onOff(s.clouds), "volumetric clouds sky weather");
            add("Shafts", "Scene", "Atmosphere", "shafts",
                onOff(s.shafts), "god rays light shafts crepuscular");
            add("Distance Haze / Fog", "Scene", "Atmosphere", "fog",
                onOff(s.fog), "fog haze mist distance visibility");

            add("Selection Outline", "Scene", "Debug & Overlays", "selection_outline",
                onOff(s.selection_outline), "highlight outline selected");
            add("Draw AABBs", "Scene", "Debug & Overlays", "draw_aabbs",
                onOff(s.draw_aabbs), "bounding box bounds wireframe debug");
            add("Freeze Culling", "Scene", "Debug & Overlays", "freeze_frustum_culling",
                onOff(s.freeze_frustum_culling), "frustum culling debug freeze");

            add("Time Scale", "Scene", "Simulation & Physics", "time_scale",
                FormatDetail("%.2fx", s.time_scale), "speed slow motion pause delta time");
            add("Physics Rate", "Scene", "Simulation & Physics", "physics_rate",
                std::to_string(s.physics_rate) + " Hz", "jolt hz timestep fixed step");
            add("Physics Layers", "Scene", "Simulation & Physics", "physics_layers",
                "", "collision matrix layer filter");
            add("Navigation Bake", "Scene", "Navigation", "nav_bake",
                "", "navmesh recast pathfinding agent");

            add("Theme / Appearance", "Editor", "Appearance", "theme",
                StyleLabel(GUIState::s_guiStyle), "style color dark light modern unity unreal");
            add("Font Scale", "Editor", "Appearance", "font_scale",
                fontPct, "text size zoom ui scale");
            add("Density (Compact / Comfortable)", "Editor", "Appearance", "density",
                GUIState::s_compactDensity ? "Compact" : "Comfortable",
                "spacing padding compact comfortable density");

#if !defined(PE_WEB)
            add("MCP Server", "Developer", "Services", "mcp_server",
                gui.IsMcpServerRunning() ? "Running" : "Stopped",
                "agent model context protocol server port");
#else
            (void)gui;
#endif
            add("Graphics Diagnostics", "Developer", "Graphics", "graphics_diagnostics",
                GraphicsApiConfigName(RHII.GetApi()),
                "rhi gpu vulkan dx12 device capabilities ray tracing");

            return list;
        }

        bool ShouldSkipAssetDir(const std::string &name)
        {
            if (name.empty() || name[0] == '.')
                return true;

            return name == "build" || name == "cache" || name == "__pycache__" || name == "node_modules";
        }

        bool ShouldSkipAssetExt(const std::string &ext)
        {
            return ext == ".spv" || ext == ".dxil" || ext == ".pso" || ext == ".tmp" || ext == ".bak";
        }

        const char *AssetCategoryForExt(const std::string &ext)
        {
            if (ext == ".lua")
                return "Script";
            if (ext == ".pescene")
                return "Scene";
            if (ext == ".hlsl" || ext == ".slang" || ext == ".glsl")
                return "Shader";
            return "Asset";
        }

        nlohmann::json BuildAssetSearchEntries()
        {
            nlohmann::json list = nlohmann::json::array();
            constexpr size_t kMaxAssets = 500;

            std::error_code ec;
            const std::filesystem::path root(Path::Assets);
            if (root.empty() || !std::filesystem::is_directory(root, ec))
                return list;

            std::filesystem::recursive_directory_iterator it(
                root, std::filesystem::directory_options::skip_permission_denied, ec);
            const std::filesystem::recursive_directory_iterator end;

            for (; it != end && list.size() < kMaxAssets; it.increment(ec))
            {
                if (ec)
                {
                    ec.clear();
                    continue;
                }

                const std::filesystem::path &entryPath = it->path();
                const std::string filename = PathUtf8(entryPath.filename());

                if (it->is_directory(ec))
                {
                    if (ShouldSkipAssetDir(filename))
                        it.disable_recursion_pending();
                    continue;
                }

                if (!it->is_regular_file(ec) || filename.empty() || filename[0] == '.')
                    continue;

                std::string ext = PathUtf8(entryPath.extension());
                std::transform(ext.begin(), ext.end(), ext.begin(),
                               [](unsigned char c)
                               {
                                   return static_cast<char>(std::tolower(c));
                               });
                if (ShouldSkipAssetExt(ext))
                    continue;

                const std::filesystem::path rel = std::filesystem::relative(entryPath, root, ec);
                if (ec)
                {
                    ec.clear();
                    continue;
                }

                std::string relStr = PathUtf8(rel);
                std::replace(relStr.begin(), relStr.end(), '\\', '/');
                list.push_back({
                    {"id", "file.reveal_asset"},
                    {"label", filename},
                    {"category", AssetCategoryForExt(ext)},
                    {"detail", relStr},
                    {"aliases", relStr},
                    {"args", {{"path", relStr}}},
                });
            }

            return list;
        }

        void WriteAgentConfigFile(const std::string &path, const nlohmann::json &j)
        {
            std::filesystem::create_directories(std::filesystem::path(path).parent_path());

            nlohmann::ordered_json ordered = nlohmann::ordered_json::object();
            if (j.is_object())
            {
                if (j.contains("mcp"))
                    ordered["mcp"] = j["mcp"];
                if (j.contains("indexing"))
                    ordered["indexing"] = j["indexing"];
                for (auto it = j.begin(); it != j.end(); ++it)
                {
                    if (it.key() == "mcp" || it.key() == "indexing")
                        continue;
                    ordered[it.key()] = it.value();
                }
            }
            else
            {
                ordered = j;
            }

            std::ofstream out(path);
            if (out)
                out << ordered.dump(2) << "\n";
        }

        void ApplyDefaultCodebaseIndexingConfig(const std::filesystem::path &repoRoot,
                                                pmcp::CodebaseIndexingConfig &config)
        {
            auto makePath = [&](const std::string &relative)
            { return (repoRoot / relative).string(); };

            auto addIfExists = [&](std::vector<std::string> &values, const std::string &path)
            {
                if (std::filesystem::exists(path))
                    values.push_back(path);
            };

            addIfExists(config.directories, makePath("Phasma/MCP"));
            addIfExists(config.directories, makePath("Phasma/Core"));
            addIfExists(config.directories, makePath("Phasma/Editor"));
            addIfExists(config.directories, makePath("Phasma/Runtime"));
            addIfExists(config.directories, makePath("Phasma/WebGPU"));

            addIfExists(config.skip_directories, makePath("Phasma/MCP/third_party"));
            addIfExists(config.skip_directories, makePath("Phasma/Core/third_party"));
            addIfExists(config.skip_directories, makePath("Phasma/Runtime/third_party"));
            addIfExists(config.skip_directories, makePath("Phasma/WebGPU/WgslBridge/target"));
            addIfExists(config.skip_directories, makePath("Phasma/Editor/Agent"));
            config.skip_files.clear();
            config.skip_regex.clear();
            config.skip_extensions = {
                ".png",
                ".jpg",
                ".jpeg",
                ".bmp",
                ".tga",
                ".hdr",
                ".exr",
                ".ktx",
                ".ktx2",
                ".dds",
                ".obj",
                ".fbx",
                ".gltf",
                ".glb",
                ".stl",
                ".ply",
                ".dae",
                ".ttf",
                ".otf",
                ".woff",
                ".woff2",
                ".wav",
                ".mp3",
                ".ogg",
                ".flac",
                ".zip",
                ".tar",
                ".gz",
                ".7z",
                ".rar",
                ".exe",
                ".dll",
                ".so",
                ".dylib",
                ".lib",
                ".a",
                ".o",
                ".pdb",
                ".spv",
                ".dxo",
                ".cso",
            };
        }

        nlohmann::json BuildDefaultAgentConfig(const std::filesystem::path &repoRoot)
        {
            pmcp::CodebaseIndexingConfig config;
            ApplyDefaultCodebaseIndexingConfig(repoRoot, config);

            return nlohmann::json{
                {"mcp", false},
                {"indexing",
                 {
                     {"directories", config.directories},
                     {"include_files", config.include_files},
                     {"skip_directories", config.skip_directories},
                     {"skip_files", config.skip_files},
                     {"skip_extensions", config.skip_extensions},
                     {"skip_regex", config.skip_regex},
                 }},
            };
        }

        bool MergeJsonDefaults(nlohmann::json &target, const nlohmann::json &defaults)
        {
            bool changed = false;

            if (!defaults.is_object())
                return changed;

            if (!target.is_object())
            {
                target = defaults;
                return true;
            }

            for (auto it = defaults.begin(); it != defaults.end(); ++it)
            {
                const std::string key = it.key();
                const auto &defaultValue = it.value();

                if (!target.contains(key))
                {
                    target[key] = defaultValue;
                    changed = true;
                    continue;
                }

                if (defaultValue.is_object() && target[key].is_object())
                {
                    if (MergeJsonDefaults(target[key], defaultValue))
                        changed = true;
                }
            }

            return changed;
        }

        bool AddJsonStringArrayItem(nlohmann::json &object, const char *key, const std::string &value)
        {
            if (value.empty())
                return false;

            if (!object.is_object())
                object = nlohmann::json::object();

            auto &array = object[key];
            if (!array.is_array())
                array = nlohmann::json::array();

            for (const auto &item : array)
                if (item.is_string() && item.get<std::string>() == value)
                    return false;

            array.push_back(value);
            return true;
        }

        bool AddDefaultJsonStringArrayItems(nlohmann::json &object, const nlohmann::json &defaults, const char *key)
        {
            if (!defaults.is_object() || !defaults.contains(key) || !defaults[key].is_array())
                return false;

            bool changed = false;
            for (const auto &item : defaults[key])
                if (item.is_string())
                    changed |= AddJsonStringArrayItem(object, key, item.get<std::string>());
            return changed;
        }

        void ApplyEditorDockedWindowClass()
        {
            ImGuiWindowClass windowClass;
            windowClass.TabItemFlagsOverrideSet = ImGuiTabItemFlags_NoCloseWithMiddleMouseButton;
            ImGui::SetNextWindowClass(&windowClass);
        }

        void CloseWidgetOnHovered(const char *windowName, bool &open)
        {
            if (!open || !ImGui::IsMouseClicked(ImGuiMouseButton_Middle))
                return;

            ImGuiWindow *window = ImGui::FindWindowByName(windowName);
            if (!window || !window->DockIsActive)
                return;

            const ImGuiItemStatusFlags tabStatusFlags = window->DC.DockTabItemStatusFlags;
            const bool tabHovered = (tabStatusFlags & ImGuiItemStatusFlags_HoveredRect) != 0 &&
                                    (tabStatusFlags & ImGuiItemStatusFlags_HoveredWindow) != 0;
            if (tabHovered)
                open = false;
        }
    } // namespace

    GUI::GUI()
        : m_render(true),
          m_attachment(std::make_unique<Attachment>()),
          m_show_demo_window(false),
          m_dockspaceId(0),
          m_dockspaceInitialized(false),
          m_requestDockReset(false)
    {
    }

    GUI::~GUI()
    {
        EventSystem::UnregisterCallback(EventType::AfterCommandWait, m_afterCommandWaitToken);
        *m_codebaseAlive = false;
        CancelCodebaseIndexing();
        if (m_indexThread.joinable())
            m_indexThread.join();

        if (GUIState::s_viewportTextureId)
            ReleaseImageTexture(GUIState::s_viewportTextureId);

        if (m_initialized)
        {
            SaveWindowState();
            PersistEditorLayoutSettings();

            if (!m_iniFilePath.empty() && ImGui::GetCurrentContext())
                ImGui::SaveIniSettingsToDisk(m_iniFilePath.c_str());
        }

        m_menuWindowWidgets.clear();
        m_widgets.clear();
        m_editorMcp.reset();
        m_editorToolRuntime.reset();

        Image::Destroy(GUIState::s_sceneViewImage);
        if (m_initialized)
        {
            GUIBackend::Shutdown();
            ImGui::DestroyContext(); // ImGui is compiled into this module: the context must die with it (hot reload)
        }
    }

    void *GUI::RegisterImageTexture(Image *image)
    {
        return GUIBackend::RegisterImageTexture(image);
    }

    void GUI::ReleaseImageTexture(void *&textureID)
    {
        GUIBackend::ReleaseImageTexture(textureID);
    }

    void GUI::QueuePreviewImageTransition(Image *image)
    {
        if (!image)
            return;
        for (Image *queued : m_previewImageTransitions)
            if (queued == image)
                return;
        m_previewImageTransitions.push_back(image);
    }

    void *GUI::GetSceneViewPreviewTextureId() const
    {
        return GUIState::s_viewportTextureId;
    }

    std::string GUI::TakeUISnapshot() const
    {
        nlohmann::json ui;
        for (const auto &w : m_menuWindowWidgets)
            ui[w->GetName()] = *w->GetOpen();
        return ui.dump();
    }

    void GUI::RestoreUISnapshot(const std::string &jsonStr)
    {
        nlohmann::json ui = nlohmann::json::parse(jsonStr, nullptr, false);
        if (ui.is_discarded())
        {
            PE_WARN("[HotReload] Failed to parse UI snapshot — skipping widget restore");
            return;
        }
        for (auto &w : m_widgets)
        {
            auto it = ui.find(w->GetName());
            if (it != ui.end() && it->is_boolean())
                *w->GetOpen() = it->get<bool>();
        }
    }

    bool GUI::IsMcpServerRunning() const
    {
        return m_editorMcp && m_editorMcp->IsRunning();
    }

    void GUI::SetMcpServerEnabled(bool enabled)
    {
        const bool running = IsMcpServerRunning();
        if (enabled == running || !m_editorMcp)
            return;

        if (enabled)
        {
            m_editorMcp->Start();
            return;
        }

        CancelCodebaseIndexing();
        m_editorMcp->Stop();
    }

    void GUI::SetEditorStyle(GUIStyle style, bool persist)
    {
        std::string error;
        ApplyEditorStyle(StyleId(style), error, persist);
    }

    void GUI::SetEditorFontScale(float scale, bool persist)
    {
        pe::SetEditorFontScale(scale, persist);
    }

    void GUI::SetCompactDensity(bool compact, bool persist)
    {
        SetCompactDensityInternal(compact, persist);
    }

    void GUI::SetSceneViewAspectMode(SceneViewAspectMode mode)
    {
        pe::SetSceneViewAspectMode(mode);
    }

    std::string GUI::QueryEditorActions()
    {
        auto &globalSettings = Settings::Get<SceneSettings>();
        nlohmann::json result;
        result["windows"] = nlohmann::json::array();
        result["actions"] = nlohmann::json::array();
        result["state"] = {
#if !defined(PE_WEB)
            {"mcp_running", IsMcpServerRunning()},
#endif
            {"play_mode", GUIState::s_playMode},
            {"paused", GUIState::s_isPaused},
            {"viewport_floating", GUIState::s_sceneViewFloating},
            {"viewport_aspect", SceneViewAspectId(globalSettings.scene_view_aspect_mode)},
            {"style", StyleId(GUIState::s_guiStyle)},
            {"compact_density", GUIState::s_compactDensity},
            {"font_scale", ImGui::GetIO().FontGlobalScale},
            {"render_enabled", m_render},
            {"editor_mode", s_agentMode ? "agent" : "normal"},
        };

        // Lets an agent resolve "this object" / "the selected one" without screenshots.
        auto &selection = SelectionManager::Instance();
        RendererSystem *selectionRenderer = GetGlobalSystem<RendererSystem>();
        NodeId *selectedNode = selection.HasSelection() ? selection.GetSelectedNode() : nullptr;
        if (selectedNode && selectionRenderer)
        {
            result["state"]["selected_node"] = {
                {"id", "node:" + std::to_string(selectedNode->index) + ":" + std::to_string(selectedNode->revision)},
                {"name", selectionRenderer->GetScene().GetNodeName(selectedNode)},
            };
        }

        auto addAction = [&](const std::string &id, const std::string &label, const std::string &category,
                             const std::string &kind, bool enabled, bool checked, bool hasChecked)
        {
            nlohmann::json action = {
                {"id", id},
                {"label", label},
                {"category", category},
                {"kind", kind},
                {"enabled", enabled},
            };
            if (hasChecked)
                action["checked"] = checked;
            result["actions"].push_back(std::move(action));
        };

        auto addWindow = [&](const std::string &name, bool open, bool floating)
        {
            const std::string id = "window." + SlugifyEditorToken(name);
            nlohmann::json window = {
                {"id", id},
                {"name", name},
                {"open", open},
            };
            if (name == "Viewport")
                window["floating"] = floating;
            result["windows"].push_back(std::move(window));
            addAction(id, name, "Window", "toggle", true, open, true);
        };

        for (auto &widget : m_menuWindowWidgets)
            addWindow(widget->GetName(), *widget->GetOpen(), false);

        if (auto *sceneView = GetWidget<SceneView>())
            addWindow(sceneView->GetName(), *sceneView->GetOpen(), GUIState::s_sceneViewFloating);

        addWindow("Dear ImGui Demo", m_show_demo_window, false);

        auto &undoRedo = UndoRedo::Instance();
        addAction("file.load_model", "Add Model to Scene", "File", "command", !GUIState::s_modelLoading.load(), false, false);
        addAction("file.new_scene", "New Scene", "File", "command", true, false, false);
        addAction("file.load_scene", "Load Scene", "File", "command", true, false, false);
        addAction("file.save_scene", "Save Scene", "File", "command", true, false, false);
        addAction("file.save_scene_as", "Save Scene As", "File", "command", true, false, false);
        addAction("file.build_game", "Build Game...", "File", "command", GetWidget<BuildGameDialog>() != nullptr, false, false);
#if defined(PE_WEB)
        addAction("file.export_scene", "Download Scene (.pescene)", "File", "command", true, false, false);
#endif
#if !defined(PE_WEB)
        addAction("file.reload_module", "Reload Module", "Tools", "command", true, false, false);
        addAction("editor.module_info", "Editor Module Build (loaded vs on disk)", "Editor", "query", true, false, false);
#endif
        addAction("file.exit", "Exit", "File", "command", true, false, false);

        addAction("edit.undo", "Undo", "Edit", "command", undoRedo.CanUndo(), false, false);
        addAction("edit.redo", "Redo", "Edit", "command", undoRedo.CanRedo(), false, false);

#if !defined(PE_WEB)
        addAction("connection.mcp.toggle", "MCP Server", "Connection", "toggle", true, IsMcpServerRunning(), true);
        addAction("connection.mcp.start", "Start MCP Server", "Connection", "command", !IsMcpServerRunning(), false, false);
        addAction("connection.mcp.stop", "Stop MCP Server", "Connection", "command", IsMcpServerRunning(), false, false);
        addAction("connection.index_codebase", "Index Codebase", "Connection", "command", !m_isIndexing.load(), false, false);
        addAction("connection.rebuild_codebase_index", "Rebuild Codebase Index", "Connection", "command", !m_isIndexing.load(), false, false);
#endif

        addAction("viewport.floating", "Viewport Floating", "Window", "toggle", true, GUIState::s_sceneViewFloating, true);
        addAction("viewport.redock", "Redock Viewport", "Window", "command", GUIState::s_sceneViewFloating, false, false);
        for (SceneViewAspectMode mode : {SceneViewAspectMode::Free,
                                         SceneViewAspectMode::Landscape16x9,
                                         SceneViewAspectMode::Portrait9x16,
                                         SceneViewAspectMode::Landscape19_5x9,
                                         SceneViewAspectMode::Portrait9x19_5,
                                         SceneViewAspectMode::Square1x1})
        {
            const std::string id = std::string("viewport.aspect.") + SceneViewAspectId(mode);
            addAction(id, SceneViewAspectLabel(mode), "Window", "choice", true, globalSettings.scene_view_aspect_mode == mode, true);
        }

        addAction("gizmo.transform", "Transform Gizmo", "Gizmos", "toggle", true, GUIState::s_useTransformGizmo, true);
        addAction("gizmo.lights", "Light Gizmos", "Gizmos", "toggle", true, GUIState::s_useLightGizmos, true);
        addAction("gizmo.cameras", "Camera Gizmos", "Gizmos", "toggle", true, GUIState::s_useCameraGizmos, true);
        addAction("gizmo.colliders", "Collider Gizmos", "Gizmos", "toggle", true, GUIState::s_useColliderGizmos, true);
        addAction("gizmo.navmesh", "NavMesh Gizmos", "Gizmos", "toggle", true, GUIState::s_useNavMeshGizmos, true);
        addAction("gizmo.orientation", "Orientation Gizmo", "Gizmos", "toggle", true, GUIState::s_useOrientationGizmo, true);
        addAction("gizmo.grid", "Grid", "Gizmos", "toggle", true, globalSettings.draw_grid, true);
#if !defined(PE_WEB) // the web traces no probes
        addAction("gizmo.gi_probes", "GI Probes", "Gizmos", "toggle", true, globalSettings.draw_gi_probes, true);
        addAction("gizmo.probe_grid", "GI Probe Grid", "Gizmos", "toggle", true, GUIState::s_useProbeGridGizmos, true);
        addAction("gizmo.screen_probes", "Screen Probes", "Gizmos", "toggle", true, globalSettings.draw_screen_probes, true);
#endif
        addAction("gizmo.audio", "Audio Sources", "Gizmos", "toggle", true, GUIState::s_useAudioGizmos, true);
        addAction("gizmo.emitters", "Particle Emitters", "Gizmos", "toggle", true, GUIState::s_useEmitterGizmos, true);
        addAction("gizmo.colliders2d", "2D Colliders", "Gizmos", "toggle", true, GUIState::s_usePhysics2DGizmos, true);
        addAction("gizmo.nav_agents", "Nav Agents", "Gizmos", "toggle", true, globalSettings.draw_nav_agents, true);

        for (GUIStyle style : {GUIStyle::Classic, GUIStyle::Dark, GUIStyle::Light, GUIStyle::Modern, GUIStyle::Unity, GUIStyle::Unreal})
        {
            const std::string id = std::string("layout.style.") + StyleId(style);
            addAction(id, StyleLabel(style), "Layout", "choice", true, GUIState::s_guiStyle == style, true);
        }
        addAction("layout.font.small", "Small Font", "Layout", "choice", true, ImGui::GetIO().FontGlobalScale < 0.95f, true);
        addAction("layout.font.medium", "Medium Font", "Layout", "choice", true,
                  ImGui::GetIO().FontGlobalScale >= 0.95f && ImGui::GetIO().FontGlobalScale < 1.15f, true);
        addAction("layout.font.large", "Large Font", "Layout", "choice", true,
                  ImGui::GetIO().FontGlobalScale >= 1.15f && ImGui::GetIO().FontGlobalScale < 1.35f, true);
        addAction("layout.font.extra_large", "Extra Large Font", "Layout", "choice", true, ImGui::GetIO().FontGlobalScale >= 1.35f, true);
        addAction("layout.reset", "Reset to Default Layout", "Layout", "command", true, false, false);
        addAction("layout.mode.normal", "Normal Mode", "Layout", "choice", true, !s_agentMode, true);
        addAction("layout.mode.agent", "Agent Mode", "Layout", "choice", true, s_agentMode, true);
        addAction("layout.mode.toggle", "Toggle Agent Mode", "Layout", "command", true, false, false);
        const bool hasPalette = GetWidget<CommandPalette>() != nullptr;
        addAction("edit.command_palette", "Command Palette", "Edit", "command", hasPalette, false, false);

        addAction("play.start", "Play", "Toolbar", "command", !GUIState::s_playMode, false, false);
        addAction("play.stop", "Stop", "Toolbar", "command", GUIState::s_playMode, false, false);
        addAction("play.pause", "Pause", "Toolbar", "toggle", GUIState::s_playMode, GUIState::s_isPaused, true);

        const bool hasMapPainter = GetWidget<MapPainter>() != nullptr;
        addAction("voxelpainter.layer",
                  "Voxel Map Painter: Select Layer (args: layer 0=surface 1=strata1 2=strata2 3=features "
                  "4=caves 5=scatter 6=splat - 4/5/6 Terrain node)",
                  "VoxelPainter", "command", hasMapPainter, false, false);
        addAction("voxelpainter.stroke",
                  "Voxel Map Painter: Brush Stroke (args: u, v 0..1; optional radius px, strength, lower, "
                  "brush raise|smooth|flatten|set on gray layers or tree|rock|olive|cypress|block|erase on the "
                  "features layer, value = target for set / block id for block; scatter layer: brush = numeric "
                  "kind id 1..N, 0 erases; splat layer: brush = layer index 1=grass 2=rock 3=sand 4=snow, "
                  "0 erases to auto; scatter/splat strokes apply live)",
                  "VoxelPainter", "command", hasMapPainter, false, false);
        addAction("voxelpainter.save", "Voxel Map Painter: Save PNG + Rebuild World (scatter/splat: persists "
                                       "only, already applied live)",
                  "VoxelPainter", "command", hasMapPainter, false, false);

        addAction("status.console_errors", "Show Console Errors", "Status", "command", GetWidget<Console>() != nullptr, false, false);
        addAction("status.console_warnings", "Show Console Warnings", "Status", "command", GetWidget<Console>() != nullptr, false, false);
        addAction("help.imgui_demo", "Dear ImGui Demo", "Tools", "toggle", true, m_show_demo_window, true);

        auto *scriptSystem = GetGlobalSystem<ScriptSystem>();
        const bool hasScriptTests = scriptSystem && !scriptSystem->GetTestScriptPaths().empty();
        addAction("help.run_script_tests_all", "Run All Script Tests", "Tools", "command", hasScriptTests, false, false);
        addAction("editor.render.toggle", "Toggle Editor Rendering", "Editor", "toggle", true, m_render, true);

        const bool hasAskPhasma = GetWidget<AskPhasma>() != nullptr;

        auto addAskPhasmaAction = [&](const std::string &id, const std::string &label, bool requiresArgs)
        {
            nlohmann::json action = {
                {"id", id},
                {"label", label},
                {"category", "Tools"},
                {"kind", "query"},
                {"enabled", hasAskPhasma},
            };
            if (requiresArgs)
                action["requires_args"] = true;

            result["actions"].push_back(std::move(action));
        };

        addAskPhasmaAction("ask_phasma.diagnostics", "Ask Phasma: Run Diagnostics", false);
        addAskPhasmaAction("ask_phasma.ask", "Ask Phasma: Ask Prompt", true);
        addAskPhasmaAction("ask_phasma.apply", "Ask Phasma: Apply Previewed Plan", false);
        addAskPhasmaAction("ask_phasma.cancel", "Ask Phasma: Cancel Previewed Plan", false);

        result["settings"] = BuildSettingsSearchEntries(globalSettings, *this);
        result["assets"] = BuildAssetSearchEntries();
        result["help"] = nlohmann::json::array({
            {
                {"id", "help.editor"},
                {"label", "Editor Help & Shortcuts"},
                {"category", "Help"},
                {"aliases", "getting started keyboard hotkeys controls guide manual"},
                {"args", nlohmann::json::object()},
            },
            {
                {"id", "window.ask_phasma"},
                {"label", "Ask Phasma: Diagnose Scene & Selection"},
                {"category", "Tools"},
                {"enabled", hasAskPhasma},
                {"aliases", "ask phasma assistant diagnose why dark explain selection camera setup"},
                {"args", nlohmann::json::object()},
            },
        });

        return result.dump();
    }

    std::string GUI::SetEditorWindowOpen(const std::string &windowName, const std::string &argsJson)
    {
        const nlohmann::json args = ParseEditorActionArgs(argsJson);
        const std::string target = NormalizeWindowSelector(windowName);

        auto setOpen = [&](const std::string &name, bool &open, bool focusWhenOpened) -> std::string
        {
            bool newOpen = open;
            std::string error;
            if (!ResolveRequestedBool(open, args, newOpen, error))
                return nlohmann::json{{"error", error}}.dump();

            open = newOpen;
            if (open && focusWhenOpened)
                ImGui::SetWindowFocus(name.c_str());

            return nlohmann::json{
                {"ok", true},
                {"id", "window." + SlugifyEditorToken(name)},
                {"name", name},
                {"open", open},
            }
                .dump();
        };

        for (auto &widget : m_menuWindowWidgets)
        {
            if (SlugifyEditorToken(widget->GetName()) == target)
                return setOpen(widget->GetName(), *widget->GetOpen(), true);
        }

        if (auto *sceneView = GetWidget<SceneView>())
        {
            if (SlugifyEditorToken(sceneView->GetName()) == target || target == "scene_view")
                return setOpen(sceneView->GetName(), *sceneView->GetOpen(), true);
        }

        if (target == "dear_imgui_demo" || target == "imgui_demo" || target == "demo")
            return setOpen("Dear ImGui Demo", m_show_demo_window, false);

        nlohmann::json known = nlohmann::json::array();
        for (auto &widget : m_menuWindowWidgets)
            known.push_back(widget->GetName());
        known.push_back("Viewport");
        known.push_back("Dear ImGui Demo");
        return nlohmann::json{{"error", "unknown editor window: " + windowName}, {"known_windows", known}}.dump();
    }

    // Agent arguments are untrusted: a wrong JSON type must come back as an error, never unwind the host.
    std::string GUI::InvokeEditorAction(const std::string &actionId, const std::string &argsJson)
    {
        try
        {
            return InvokeEditorActionChecked(actionId, argsJson);
        }
        catch (const std::exception &e)
        {
            return nlohmann::json{{"error", std::string("invalid action arguments: ") + e.what()}}.dump();
        }
        catch (...)
        {
            return R"({"error":"invalid action arguments"})";
        }
    }

    std::string GUI::InvokeEditorActionChecked(const std::string &actionId, const std::string &argsJson)
    {
        const std::string action = NormalizeEditorActionId(actionId);
        const nlohmann::json args = ParseEditorActionArgs(argsJson);

        auto ok = [&](nlohmann::json extra = nlohmann::json::object())
        {
            extra["ok"] = true;
            extra["action"] = action;
            return extra.dump();
        };

        if (action == "window.settings" &&
            (args.contains("group") || args.contains("section") || args.contains("key")))
        {
            auto *settingsBrowser = GetWidget<SettingsBrowser>();
            if (!settingsBrowser)
                return R"({"error":"Settings not available"})";

            const std::string group = args.value("group", "");
            const std::string section = args.value("section", "");
            const std::string key = args.value("key", "");
            settingsBrowser->OpenTo(group, section, key);
            return ok({{"open", true}, {"group", group}, {"section", section}, {"key", key}});
        }

        if (action == "file.reveal_asset")
        {
            auto *browser = GetWidget<FileBrowser>();
            if (!browser)
                return R"({"error":"File Browser not available"})";

            const std::string relPath = args.value("path", "");
            const std::filesystem::path rel(reinterpret_cast<const char8_t *>(relPath.c_str()));
            if (relPath.empty() || rel.is_absolute() || rel.has_root_name() || rel.has_root_directory())
                return R"({"error":"invalid asset path"})";

            std::filesystem::path root = std::filesystem::path(Path::Assets).lexically_normal();
            if (root.filename().empty() && root.has_parent_path())
                root = root.parent_path();

            const std::filesystem::path target = (root / rel).lexically_normal();
            const std::filesystem::path relative = target.lexically_relative(root);
            if (relative.empty() || *relative.begin() == "..")
                return R"({"error":"invalid asset path"})";

            std::error_code ec;
            if (!std::filesystem::exists(target, ec))
                return nlohmann::json{{"error", "asset not found: " + relPath}}.dump();

            *browser->GetOpen() = true;
            browser->RevealPath(target);
            ImGui::SetWindowFocus(browser->GetName().c_str());
            return ok({{"path", relPath}});
        }

        if (action == "help.editor")
        {
            m_showEditorHelp = true;
            return ok({{"open", true}});
        }

        if (action == "window.ask_phasma")
        {
            auto *ask = GetWidget<AskPhasma>();
            if (!ask)
                return R"({"error":"Ask Phasma not available"})";

            bool shouldOpen = true;
            if (args.contains("open") || args.contains("state"))
            {
                std::string error;
                if (!ResolveRequestedBool(*ask->GetOpen(), args, shouldOpen, error))
                    return nlohmann::json{{"error", error}}.dump();
            }

            if (!shouldOpen)
            {
                *ask->GetOpen() = false;
                return ok({{"status", "ok"}, {"open", false}});
            }

            ask->Open();

            if (args.contains("prompt") && args["prompt"].is_string() && !args["prompt"].get<std::string>().empty())
                return ask->HandleAction("ask_phasma.ask", argsJson);

            return ok({{"status", "ok"}, {"open", true}});
        }

        if (action == "ask_phasma.diagnostics" ||
            action == "ask_phasma.ask" ||
            action == "ask_phasma.apply" ||
            action == "ask_phasma.cancel")
        {
            auto *ask = GetWidget<AskPhasma>();
            if (!ask)
                return R"({"error":"Ask Phasma not available"})";

            return ask->HandleAction(action, argsJson);
        }

        if (action.rfind("window.", 0) == 0)
            return SetEditorWindowOpen(action, argsJson);

        // Map Painter programmatic route: lets agents paint voxel terrain maps without mouse input.
        if (action.rfind("voxelpainter.", 0) == 0)
        {
            auto *painter = GetWidget<MapPainter>();
            if (!painter)
                return R"({"error":"Map Painter not available"})";
            if (action == "voxelpainter.layer")
            {
                painter->SetLayer(args.value("layer", 0));
                return ok();
            }
            if (action == "voxelpainter.stroke")
            {
                int brush = -1; // -1 = widget's current brush
                if (args.contains("brush"))
                {
                    if (args["brush"].is_string())
                    {
                        // Gray-layer brushes and Features-layer stamps share the arg; the painter
                        // interprets the index by the active layer.
                        static const std::map<std::string, int> kBrushNames = {
                            {"raise", 0}, {"smooth", 1}, {"flatten", 2}, {"set", 3}, {"tree", 0}, {"rock", 1}, {"olive", 2}, {"cypress", 3}, {"block", 4}, {"erase", 5}};
                        const auto it = kBrushNames.find(args["brush"]);
                        if (it == kBrushNames.end())
                            return R"({"error":"unknown brush - gray: raise|smooth|flatten|set; features: tree|rock|olive|cypress|block|erase; block uses value as the block id"})";
                        brush = it->second;
                    }
                    else
                    {
                        brush = args.value("brush", -1);
                    }
                }
                if (!painter->Stroke(args.value("u", 0.5f), args.value("v", 0.5f), args.value("radius", 0.0f),
                                     args.value("strength", 0.0f), args.value("lower", false), brush,
                                     args.value("value", -1)))
                    return R"({"error":"no map loaded for this layer - set or create it on the Voxel World node"})";
                return ok();
            }
            if (action == "voxelpainter.save")
            {
                if (!painter->Save())
                    return R"({"error":"nothing to save - no Voxel World node or no map loaded"})";
                return ok();
            }
        }

        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();

        if (action == "file.load_model")
        {
            if (GUIState::s_modelLoading.load())
                return R"({"error":"model load already in progress"})";

            std::string path = args.value("path", "");
            if (!path.empty())
            {
                std::filesystem::path modelPath(path);
                if (modelPath.is_relative())
                {
                    std::filesystem::path fromAssets = std::filesystem::path(Path::Assets) / modelPath;
                    std::filesystem::path fromObjects = std::filesystem::path(Path::Assets) / "Objects" / modelPath;
                    modelPath = std::filesystem::exists(fromAssets) ? fromAssets : fromObjects;
                }
                if (!std::filesystem::exists(modelPath))
                    return nlohmann::json{{"error", "model file not found: " + modelPath.string()}}.dump();
#if defined(PE_WEB)
                if (!ModelAssetCooked::IsCookedPath(modelPath))
                    return R"({"error":"expected a cooked .pemesh model"})";
#endif
                GUIState::s_modelLoading = true;
                const std::string loadPath = modelPath.string();
                ThreadPool::GUI.Enqueue([loadPath]()
                                        {
                    try
                    {
                        if (ModelAsset *m = ModelAsset::Load(loadPath))
                            EventSystem::PushEvent(EventType::ModelLoaded, m);
                    }
                    catch (const std::exception &e)
                    {
                        PE_WARN("[Scene] Failed to load model: %s", e.what());
                    }
                    GUIState::s_modelLoading = false; });
                return ok({{"status", "loading"}, {"path", loadPath}});
            }

            auto *fs = GetWidget<FileSelector>();
            if (!fs)
                return R"({"error":"FileSelector not available"})";

#if defined(PE_WEB)
            std::vector<std::string> exts = {ModelAssetCooked::kExtension};
#else
            std::vector<std::string> exts;
            for (const char *ext : FileBrowser::s_modelExtensionsVec)
                exts.push_back(ext);
#endif
            fs->OpenSelection([](const std::string &selectedPath)
                              {
#if defined(PE_WEB)
                if (!ModelAssetCooked::IsCookedPath(selectedPath))
                    return false;
#endif
                GUIState::s_modelLoading = true;
                ThreadPool::GUI.Enqueue([selectedPath]()
                {
                    try
                    {
                        if (ModelAsset *m = ModelAsset::Load(selectedPath))
                            EventSystem::PushEvent(EventType::ModelLoaded, m);
                    }
                    catch (const std::exception &e)
                    {
                        PE_WARN("[Scene] Failed to load model: %s", e.what());
                    }
                    GUIState::s_modelLoading = false;
                });
                return true; },
                              exts);
            return ok({{"status", "dialog_opened"}});
        }

        if (action == "file.new_scene")
        {
            if (renderer && args.value("discard_unsaved", false))
            {
                pe::NewScene();
                SaveEditorConfig();
                UndoRedo::Instance().Clear();
                return ok();
            }
            NewScene();
            return ok();
        }

        if (action == "file.load_scene")
        {
            std::string path = args.value("path", "");
            if (path.empty())
            {
                if (renderer && renderer->GetScene().IsDirty())
                    m_showSaveBeforeLoad = true;
                else
                    OpenLoadSceneDialog();
                return ok({{"status", "dialog_opened"}});
            }

            if (!renderer)
                return R"({"error":"renderer not available"})";
            if (renderer->GetScene().IsDirty() && !args.value("discard_unsaved", false))
                return R"({"error":"scene has unsaved changes; pass discard_unsaved=true to load anyway"})";

            std::filesystem::path scenePath(path);
            if (scenePath.is_relative())
            {
                std::filesystem::path fromAssets = std::filesystem::path(Path::Assets) / scenePath;
                std::filesystem::path fromScenes = std::filesystem::path(Path::Assets) / "Scenes" / scenePath;
                scenePath = std::filesystem::exists(fromAssets) ? fromAssets : fromScenes;
            }
            if (!std::filesystem::exists(scenePath))
                return nlohmann::json{{"error", "scene file not found: " + scenePath.string()}}.dump();

            auto preload = pe::PreloadScene(scenePath);
            if (!preload.IsValid())
                return nlohmann::json{{"error", "could not load scene: " + scenePath.string()}}.dump();

            pe::LoadSceneApply(std::move(preload));
            SaveEditorConfig();
            UndoRedo::Instance().Clear();
            return ok({{"path", scenePath.string()}});
        }

        if (action == "file.save_scene")
        {
            if (!renderer)
                return R"({"error":"renderer not available"})";

            std::string path = args.value("path", "");
            if (!path.empty())
            {
                std::filesystem::path savePath(path);
                if (savePath.is_relative())
                    savePath = std::filesystem::path(Path::Assets) / "Scenes" / savePath;
                if (savePath.extension() != ".pescene")
                    savePath += ".pescene";
                if (std::filesystem::exists(savePath) && !args.value("overwrite", false))
                    return nlohmann::json{{"error", "file exists; pass overwrite=true to replace: " + savePath.string()}}.dump();

                if (!pe::SaveScene(savePath))
                    return R"({"error":"scene save failed"})";
                return ok({{"path", savePath.string()}});
            }

            Scene &scene = renderer->GetScene();
            if (!scene.GetScenePath().empty())
            {
                if (!pe::SaveScene(scene.GetScenePath()))
                    return R"({"error":"scene save failed"})";
                return ok({{"path", scene.GetScenePath().string()}});
            }

            ShowSaveSceneMenuItem_Action();
            return ok({{"status", "dialog_opened"}});
        }

        if (action == "file.save_scene_as")
        {
            ShowSaveSceneMenuItem_Action();
            return ok({{"status", "dialog_opened"}});
        }

        if (action == "file.build_game")
        {
            auto *dialog = GetWidget<BuildGameDialog>();
            if (!dialog)
                return R"({"error":"Build Game dialog not available"})";

            const std::string output = args.value("output", "");
            const bool run = args.value("run", false);
            const bool started = dialog->OpenAndConfigure(output, run);
            nlohmann::json result = {{"open", true}, {"output", output}, {"run", run}, {"started", started}};
            if (run && !started)
                result["blocking_errors"] = dialog->GetBlockingErrors();

            return ok(result);
        }

#if defined(PE_WEB)
        if (action == "file.export_scene")
        {
            if (!ExportScene())
                return R"({"error":"scene export failed"})";

            return ok({{"status", "exported"}});
        }
#endif

#if !defined(PE_WEB)
        if (action == "file.reload_module")
        {
            EventSystem::PushEvent(EventType::ReloadModule);
            return ok();
        }

        if (action == "editor.module_info")
        {
            s_moduleBuild.nextCheck = 0.0;
            RefreshModuleBuild(ImGui::GetTime());
            return ok({{"loaded", FormatFileTime(s_moduleBuild.loaded)},
                       {"on_disk", FormatFileTime(s_moduleBuild.onDisk)},
                       {"stale", s_moduleBuild.stale},
                       {"module", EditorModulePath().generic_string()}});
        }
#endif

        if (action == "file.exit")
        {
            if (args.value("discard_unsaved", false))
            {
                SaveEditorConfig();
                EventSystem::PushEvent(EventType::Quit);
            }
            else
            {
                TriggerExitConfirmation();
            }
            return ok();
        }

        if (action == "edit.undo" || action == "edit.redo")
        {
            if (!renderer)
                return R"({"error":"renderer not available"})";

            auto &undoRedo = UndoRedo::Instance();
            int steps = std::max(1, args.value("steps", 1));
            if (action == "edit.undo")
            {
                if (!undoRedo.CanUndo())
                    return R"({"error":"nothing to undo"})";
                undoRedo.UndoTo(renderer->GetScene(), static_cast<size_t>(steps));
            }
            else
            {
                if (!undoRedo.CanRedo())
                    return R"({"error":"nothing to redo"})";
                undoRedo.RedoTo(renderer->GetScene(), static_cast<size_t>(steps));
            }
            return ok({{"steps", steps}});
        }

#if !defined(PE_WEB)
        if (action == "connection.mcp.toggle" || action == "connection.mcp.start" || action == "connection.mcp.stop")
        {
            bool enabled = !IsMcpServerRunning();
            if (action == "connection.mcp.start")
                enabled = true;
            else if (action == "connection.mcp.stop")
                enabled = false;
            SetMcpServerEnabled(enabled);
            return ok({{"mcp_running", IsMcpServerRunning()}});
        }

        if (action == "connection.index_codebase" || action == "connection.rebuild_codebase_index")
        {
            StartCodebaseIndexing(action == "connection.rebuild_codebase_index" || args.value("full_rebuild", false));
            return ok({{"status", "indexing"}});
        }
#endif

        if (action == "viewport.floating")
        {
            bool value = GUIState::s_sceneViewFloating;
            std::string error;
            if (!ResolveRequestedBool(GUIState::s_sceneViewFloating, args, value, error))
                return nlohmann::json{{"error", error}}.dump();
            GUIState::s_sceneViewFloating = value;
            if (!GUIState::s_sceneViewFloating)
                GUIState::s_sceneViewRedockQueued = true;
            return ok({{"floating", GUIState::s_sceneViewFloating}});
        }

        if (action == "viewport.redock")
        {
            GUIState::s_sceneViewFloating = false;
            GUIState::s_sceneViewRedockQueued = true;
            return ok({{"floating", false}});
        }

        if (action.rfind("viewport.aspect.", 0) == 0 || action == "viewport.aspect")
        {
            const std::string value = action == "viewport.aspect" ? args.value("aspect", "") : action.substr(16);
            if (auto mode = SceneViewAspectFromId(value))
            {
                SetSceneViewAspectMode(*mode);
                return ok({{"aspect", SceneViewAspectId(Settings::Get<SceneSettings>().scene_view_aspect_mode)}});
            }
            return nlohmann::json{{"error", "unknown viewport aspect: " + value}}.dump();
        }

        auto toggleBool = [&](bool &target) -> std::string
        {
            bool value = target;
            std::string error;
            if (!ResolveRequestedBool(target, args, value, error))
                return nlohmann::json{{"error", error}}.dump();
            target = value;
            return ok({{"value", target}});
        };

        if (action == "gizmo.transform")
            return toggleBool(GUIState::s_useTransformGizmo);
        if (action == "gizmo.lights")
            return toggleBool(GUIState::s_useLightGizmos);
        if (action == "gizmo.cameras")
            return toggleBool(GUIState::s_useCameraGizmos);
        if (action == "gizmo.colliders")
            return toggleBool(GUIState::s_useColliderGizmos);
        if (action == "gizmo.navmesh")
            return toggleBool(GUIState::s_useNavMeshGizmos);
        if (action == "gizmo.orientation")
            return toggleBool(GUIState::s_useOrientationGizmo);
        if (action == "gizmo.grid")
            return toggleBool(Settings::Get<SceneSettings>().draw_grid);
        if (action == "gizmo.gi_probes")
            return toggleBool(Settings::Get<SceneSettings>().draw_gi_probes);
        if (action == "gizmo.probe_grid")
            return toggleBool(GUIState::s_useProbeGridGizmos);
        if (action == "gizmo.screen_probes")
            return toggleBool(Settings::Get<SceneSettings>().draw_screen_probes);
        if (action == "gizmo.audio")
            return toggleBool(GUIState::s_useAudioGizmos);
        if (action == "gizmo.emitters")
            return toggleBool(GUIState::s_useEmitterGizmos);
        if (action == "gizmo.colliders2d")
            return toggleBool(GUIState::s_usePhysics2DGizmos);
        if (action == "gizmo.nav_agents")
            return toggleBool(Settings::Get<SceneSettings>().draw_nav_agents);

        if (action.rfind("layout.style.", 0) == 0 || action == "layout.style")
        {
            std::string error;
            const std::string style = action == "layout.style" ? args.value("style", "") : action;
            if (!ApplyEditorStyle(style, error))
                return nlohmann::json{{"error", error}}.dump();
            return ok({{"style", StyleId(GUIState::s_guiStyle)}});
        }

        if (action.rfind("layout.font.", 0) == 0 || action == "layout.font")
        {
            if (args.contains("scale") && args["scale"].is_number())
            {
                SetEditorFontScale(args["scale"].get<float>());
                return ok({{"font_scale", ImGui::GetIO().FontGlobalScale}});
            }

            bool presetOk = false;
            const std::string preset = action == "layout.font" ? args.value("preset", "") : action;
            float scale = FontScaleForPreset(preset, presetOk);
            if (!presetOk)
                return nlohmann::json{{"error", "unknown font preset: " + preset}}.dump();

            SetEditorFontScale(scale);
            return ok({{"font_scale", ImGui::GetIO().FontGlobalScale}});
        }

        if (action == "layout.reset")
        {
            m_requestDockReset = true;
            return ok();
        }

        if (action.rfind("layout.mode.", 0) == 0)
        {
            const std::string mode = action.substr(12);
            if (mode != "normal" && mode != "agent" && mode != "toggle")
                return nlohmann::json{{"error", "unknown editor mode: " + mode}}.dump();

            const bool agent = mode == "toggle" ? !s_agentMode : mode == "agent";
            SetEditorMode(agent);
            return ok({{"editor_mode", agent ? "agent" : "normal"}, {"status", "applies next frame"}});
        }

        if (action == "edit.command_palette")
        {
            auto *palette = GetWidget<CommandPalette>();
            if (!palette)
                return R"({"error":"Command Palette not available"})";

            palette->Open();
            return ok();
        }

        if (action == "play.start")
        {
            if (!GUIState::s_playMode)
                Play();
            return ok({{"play_mode", GUIState::s_playMode}, {"paused", GUIState::s_isPaused}});
        }

        if (action == "play.stop")
        {
            if (GUIState::s_playMode)
                Stop();
            return ok({{"play_mode", GUIState::s_playMode}, {"paused", GUIState::s_isPaused}});
        }

        if (action == "play.pause")
        {
            if (!GUIState::s_playMode)
                return R"({"error":"not in play mode"})";

            bool value = GUIState::s_isPaused;
            std::string error;
            if (!ResolveRequestedBool(GUIState::s_isPaused, args, value, error))
                return nlohmann::json{{"error", error}}.dump();
            GUIState::s_isPaused = value;
            SetRuntimePlaySessionPaused(GUIState::s_isPaused);
            return ok({{"paused", GUIState::s_isPaused}});
        }

        if (action == "status.console_errors" || action == "status.console_warnings")
        {
            auto *console = GetWidget<Console>();
            if (!console)
                return R"({"error":"Console not available"})";
            console->FocusWithFilter(action == "status.console_errors" ? "[ERROR]" : "[WARN]");
            return ok();
        }

        if (action == "help.imgui_demo")
            return toggleBool(m_show_demo_window);

        if (action == "help.run_script_tests_all")
        {
            auto *scriptSystem = GetGlobalSystem<ScriptSystem>();
            if (!scriptSystem)
                return R"({"error":"ScriptSystem not available"})";
            const auto tests = scriptSystem->GetTestScriptPaths();
            if (tests.empty())
                return R"({"error":"no script tests available"})";
            RunScriptTests(tests, "all script tests");
            return ok({{"count", static_cast<int>(tests.size())}});
        }

        if (action == "editor.render.toggle")
        {
            bool value = m_render;
            std::string error;
            if (!ResolveRequestedBool(m_render, args, value, error))
                return nlohmann::json{{"error", error}}.dump();
            m_render = value;
            return ok({{"render_enabled", m_render}});
        }

        return nlohmann::json{{"error", "unknown editor action: " + actionId}}.dump();
    }

    static std::atomic_bool s_modelLoading = false;

    void GUI::QueueMainThreadAction(std::function<void()> fn)
    {
        std::lock_guard lock(m_mainThreadActionMutex);
        m_pendingMainThreadActions.push_back(std::move(fn));
    }

    void GUI::ShowLoadModelMenuItem()
    {
        if (ImGui::MenuItem("Add Model to Scene...", ".pemesh"))
        {
            if (GUIState::s_modelLoading)
                return;

            auto *fs = GetWidget<FileSelector>();
            if (fs)
            {
                // Loadable meshes are cooked ".pemesh" only; source models are import-only (File > Import).
                std::vector<std::string> exts = {ModelAssetCooked::kExtension};

                fs->OpenSelection([](const std::string &path)
                                  {
                    if (!ModelAssetCooked::IsCookedPath(path))
                        return false;

                    auto loadAsync = [path]()
                    {
                        GUIState::s_modelLoading = true;
                        try
                        {
                            if (ModelAsset *m = ModelAsset::Load(path))
                                EventSystem::PushEvent(EventType::ModelLoaded, m);
                        }
                        catch (const std::exception &e)
                        {
                            PE_WARN("[Scene] Failed to load model: %s", e.what());
                        }
                        GUIState::s_modelLoading = false;
                    };
                    ThreadPool::GUI.Enqueue(loadAsync); return true; }, exts);
            }
        }
        ui::ItemTooltip("Add an imported .pemesh model to the current scene.");
    }

    void GUI::ShowImportModelMenuItem()
    {
        const bool importOpen = ImGui::BeginMenu("Import");
        ui::ItemTooltip("Convert models or copy a folder into Assets without placing objects in the scene.");
        if (!importOpen)
            return;

        ShowImportChoices();
        ImGui::EndMenu();
    }

    void GUI::ShowImportChoices()
    {
        const bool busy = GUIState::s_modelLoading;

        // 1) Assets: pick one or more source models; cook each to Assets/Models/<stem>/<stem>.pemesh.
        if (ImGui::MenuItem("Model Files...", busy ? "busy..." : nullptr, false, !busy))
        {
            if (auto *fs = GetWidget<FileSelector>())
            {
                std::vector<std::string> exts;
                for (const char *ext : FileBrowser::s_modelExtensionsVec)
                    exts.push_back(ext);
                fs->OpenMultiSelection([this](const std::vector<std::string> &paths)
                                       { ImportModelsAsync(paths); }, exts);
            }
        }
        ui::ItemTooltip("Convert one or more models to .pemesh files in Assets/Models. Use File > Add Model to Scene to place one.", ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled);

        // 2) Folder: mirror a folder under Assets/<name>/, cooking every source model to .pemesh in
        //    place and copying all other data verbatim (source model files are replaced, not copied).
        if (ImGui::MenuItem("Entire Folder...", busy ? "busy..." : nullptr, false, !busy))
        {
            if (auto *fs = GetWidget<FileSelector>())
                fs->OpenFolderSelection([this](const std::string &folder)
                                        { ImportFolderAsync(folder); });
        }
        ui::ItemTooltip("Copy the folder into Assets, converting models to .pemesh and copying other files unchanged.", ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled);
    }

    // Incremental import: skip a verbatim copy when the destination already mirrors the source
    // (exists, identical size, and not older). Name + size + mtime identity check.
    static bool CopyTargetUpToDate(const std::filesystem::path &src, const std::filesystem::path &dst)
    {
        std::error_code ec;
        if (!std::filesystem::exists(dst, ec))
            return false;
        const auto srcSize = std::filesystem::file_size(src, ec);
        if (ec)
            return false;
        const auto dstSize = std::filesystem::file_size(dst, ec);
        if (ec || srcSize != dstSize)
            return false;
        const auto srcTime = std::filesystem::last_write_time(src, ec);
        if (ec)
            return false;
        const auto dstTime = std::filesystem::last_write_time(dst, ec);
        if (ec)
            return false;
        return dstTime >= srcTime; // dst at least as new as src -> unchanged
    }

    // Incremental import: skip a cook when the cooked ".pemesh" exists and is at least as new as the
    // source model. The .pemesh is derived, so its size can't be compared to the source — date is the
    // signal (re-edit the source and its newer mtime forces a re-cook).
    static bool CookTargetUpToDate(const std::filesystem::path &src, const std::filesystem::path &outPemesh)
    {
        if (!ModelAssetCooked::IsCurrentVersion(outPemesh))
            return false;

        std::error_code ec;
        if (!std::filesystem::exists(outPemesh, ec))
            return false;
        const auto srcTime = std::filesystem::last_write_time(src, ec);
        if (ec)
            return false;
        const auto outTime = std::filesystem::last_write_time(outPemesh, ec);
        if (ec)
            return false;
        return outTime >= srcTime;
    }

    // Path to the PhasmaCook tool, which sits next to the editor executable.
    static std::filesystem::path PhasmaCookExePath()
    {
        const std::filesystem::path exeDir(reinterpret_cast<const char8_t *>(Path::Executable.c_str()));
#if defined(PE_WIN32)
        return exeDir / "PhasmaCook.exe";
#else
        return exeDir / "PhasmaCook";
#endif
    }

    // Launch PhasmaCook (the only Assimp-linking target) with the given args and wait. Synchronous —
    // runs on the import worker thread. Returns true iff PhasmaCook exits 0. Assimp is intentionally
    // absent from the editor process. The cook window is created hidden, so nothing flashes.
    static bool RunPhasmaCookProcess(const std::vector<std::filesystem::path> &args)
    {
        const std::filesystem::path exe = PhasmaCookExePath();
        std::error_code ec;
        if (!std::filesystem::exists(exe, ec))
        {
            PE_WARN("[Import] PhasmaCook tool not found at: %s", PathUtf8(exe).c_str());
            return false;
        }

        std::vector<std::string> argv;
        for (const std::filesystem::path &arg : args)
            argv.push_back(PathUtf8(arg));
        const ProcessResult result = RunProcess(exe, argv);
        if (!result.started)
        {
            PE_WARN("[Import] Failed to launch PhasmaCook");
            return false;
        }
        return result.exitCode == 0;
    }

    int GUI::CookModelsToPemesh(const std::vector<std::pair<std::filesystem::path, std::filesystem::path>> &jobs)
    {
        if (jobs.empty())
            return 0;

        std::error_code ec;

        // Snapshot each output's current state — do NOT delete first: a cook that cannot launch, or a
        // model that fails, must never destroy a last-known-good .pemesh. An output counts as cooked
        // only once it is freshly written (newly created, or its write-time advances past the snapshot).
        std::vector<bool> existedBefore(jobs.size());
        std::vector<std::filesystem::file_time_type> beforeTime(jobs.size());
        for (size_t i = 0; i < jobs.size(); ++i)
        {
            std::filesystem::create_directories(jobs[i].second.parent_path(), ec);
            existedBefore[i] = std::filesystem::exists(jobs[i].second, ec);
            if (existedBefore[i])
                beforeTime[i] = std::filesystem::last_write_time(jobs[i].second, ec);
        }
        auto freshlyCooked = [&](size_t i) -> bool
        {
            std::error_code fec;
            if (!std::filesystem::exists(jobs[i].second, fec))
                return false;
            if (!existedBefore[i])
                return true;
            return std::filesystem::last_write_time(jobs[i].second, fec) != beforeTime[i];
        };

        // Cook the whole set in ONE PhasmaCook process via a UTF-8 manifest (one "<src>\t<out>" per
        // line) — a single hidden device bring-up instead of one window/RHI per model.
        static std::atomic<unsigned> s_manifestCounter{0};
        const std::filesystem::path manifest =
            std::filesystem::temp_directory_path(ec) /
            ("phasma_cook_" + std::to_string(s_manifestCounter.fetch_add(1)) + ".txt");
        {
            std::ofstream out(manifest, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                PE_WARN("[Import] Could not write cook manifest: %s", PathUtf8(manifest).c_str());
                return 0;
            }
            for (const auto &job : jobs)
                out << PathUtf8(job.first) << '\t' << PathUtf8(job.second) << '\n';
        }

        // Drive the real progress bar (replacing the stale "Uploading to GPU"): a helper thread blocks
        // on PhasmaCook while this worker polls how many output files have appeared.
        auto &loading = Settings::Get<SceneSettings>().loading;
        loading.SetName("Cooking models");
        loading.total = static_cast<uint32_t>(jobs.size());
        loading.current = 0;

        std::atomic<bool> finished{false};
        std::thread cookThread([&]()
                               {
            RunPhasmaCookProcess({std::filesystem::path("--batch"), manifest});
            finished.store(true); });
        while (!finished.load())
        {
            uint32_t done = 0;
            for (size_t i = 0; i < jobs.size(); ++i)
                if (freshlyCooked(i))
                    ++done;
            loading.current = done;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        cookThread.join();

        int cooked = 0;
        for (size_t i = 0; i < jobs.size(); ++i)
            if (freshlyCooked(i))
                ++cooked;
        loading.current = static_cast<uint32_t>(cooked);

        // Surface which models failed and why, from PhasmaCook's "<manifest>.failed" sidecar.
        std::filesystem::path failedPath = manifest;
        failedPath += ".failed";
        if (std::ifstream failedIn{failedPath, std::ios::binary})
        {
            std::string line;
            while (std::getline(failedIn, line))
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                if (line.empty())
                    continue;
                const size_t tab = line.find('\t');
                const std::string failedSrc = tab == std::string::npos ? line : line.substr(0, tab);
                const std::string reason = tab == std::string::npos ? std::string() : line.substr(tab + 1);
                PE_WARN("[Import] cook failed: %s (%s)", failedSrc.c_str(), reason.c_str());
            }
        }

        std::filesystem::remove(manifest, ec);
        std::filesystem::remove(failedPath, ec);

        // Leave a neutral, non-empty title (ImGui windows need a non-empty id) so the next operation
        // does not inherit a misleading full "Cooking models" bar.
        loading.total = 0;
        loading.current = 0;

        PE_INFO("[Import] Cooked %d / %zu model(s) via PhasmaCook batch", cooked, jobs.size());
        return cooked;
    }

    bool GUI::CookModelToPemesh(const std::filesystem::path &src, const std::filesystem::path &outPemesh)
    {
        return CookModelsToPemesh({{src, outPemesh}}) == 1;
    }

#if !defined(PE_WEB)
    namespace
    {
        std::mutex s_cookedSourceMutex;
        std::unordered_map<std::string, std::string> s_cookedSourceByOutput;

        std::string NormalizedPathKey(const std::filesystem::path &path)
        {
            std::error_code ec;
            const std::filesystem::path canonical = std::filesystem::weakly_canonical(path, ec);
            return PathUtf8(ec ? path.lexically_normal() : canonical);
        }

        void RecordCookedSourceOwner(const std::filesystem::path &src, const std::filesystem::path &outPemesh)
        {
            std::lock_guard lock(s_cookedSourceMutex);
            s_cookedSourceByOutput[NormalizedPathKey(outPemesh)] = NormalizedPathKey(src);
        }

        std::filesystem::path ResolveCollisionSafePemeshPath(const std::filesystem::path &srcPath, bool &outUpToDate)
        {
            outUpToDate = false;

            std::error_code ec;
            const std::filesystem::path assetsRoot = PathFromUtf8(Path::Assets);
            const std::filesystem::path normAssets =
                std::filesystem::weakly_canonical(assetsRoot, ec);
            const std::filesystem::path resolvedAssets = ec ? assetsRoot.lexically_normal() : normAssets;

            ec.clear();
            const std::filesystem::path normSrc = std::filesystem::weakly_canonical(srcPath, ec);
            const std::filesystem::path resolvedSrc = ec ? srcPath.lexically_normal() : normSrc;

            const std::filesystem::path relToAssets = resolvedSrc.lexically_relative(resolvedAssets);
            const bool insideAssets = !relToAssets.empty() && *relToAssets.begin() != "..";
            if (insideAssets)
            {
                std::filesystem::path alongside = srcPath;
                alongside.replace_extension(ModelAssetCooked::kExtension);
                outUpToDate = CookTargetUpToDate(srcPath, alongside);
                return alongside;
            }

            const std::string srcKey = PathUtf8(resolvedSrc);
            const std::string baseStem = PathUtf8(srcPath.stem());

            for (int suffix = 0; suffix < 10000; ++suffix)
            {
                const std::string stemName =
                    suffix == 0 ? baseStem : (baseStem + "_" + std::to_string(suffix));
                const std::filesystem::path stemPath = PathFromUtf8(stemName);
                const std::filesystem::path outDir = assetsRoot / "Models" / stemPath;
                std::filesystem::path candidate = outDir / stemPath;
                candidate += ModelAssetCooked::kExtension;

                ec.clear();
                if (!std::filesystem::exists(candidate, ec))
                {
                    outUpToDate = false;
                    return candidate;
                }

                const std::string candidateKey = NormalizedPathKey(candidate);
                std::string existingOwner;
                {
                    std::lock_guard lock(s_cookedSourceMutex);
                    auto it = s_cookedSourceByOutput.find(candidateKey);
                    if (it != s_cookedSourceByOutput.end())
                        existingOwner = it->second;
                }

                if (existingOwner.empty() || existingOwner != srcKey)
                    continue;

                outUpToDate = CookTargetUpToDate(srcPath, candidate);
                return candidate;
            }

            std::filesystem::path fallbackDir = assetsRoot / "Models" / srcPath.stem();
            std::filesystem::path fallback = fallbackDir / srcPath.stem();
            fallback += ModelAssetCooked::kExtension;
            outUpToDate = CookTargetUpToDate(srcPath, fallback);
            return fallback;
        }
    } // namespace

    void GUI::ImportAndPlaceModelAsync(const std::filesystem::path &srcPath)
    {
        if (GUIState::s_modelLoading.exchange(true))
        {
            PE_WARN("[Import] Another model import or load is already in progress");
            return;
        }

        std::error_code ec;
        if (!std::filesystem::is_regular_file(srcPath, ec))
        {
            GUIState::s_modelLoading = false;
            PE_WARN("[Import] Source model file not found: %s", PathUtf8(srcPath).c_str());
            return;
        }

        ThreadPool::GUI.Enqueue([this, srcPath]()
                                {
            try
            {
                std::filesystem::path loadTarget = srcPath;
                if (!ModelAssetCooked::IsCookedPath(srcPath))
                {
                    bool upToDate = false;
                    loadTarget = ResolveCollisionSafePemeshPath(srcPath, upToDate);

                    if (!upToDate)
                    {
                        if (!CookModelToPemesh(srcPath, loadTarget))
                        {
                            PE_WARN("[Import] Failed to cook model: %s", PathUtf8(srcPath).c_str());
                            loadTarget.clear();
                        }
                        else
                        {
                            RecordCookedSourceOwner(srcPath, loadTarget);
                        }
                    }
                }

                if (!loadTarget.empty())
                {
                    if (ModelAsset *m = ModelAsset::Load(loadTarget))
                        EventSystem::PushEvent(EventType::ModelLoaded, m);
                    else
                        PE_WARN("[Import] Failed to load model: %s", PathUtf8(loadTarget).c_str());
                }
            }
            catch (const std::exception &e)
            {
                PE_WARN("[Import] Import and place failed: %s", e.what());
            }
            catch (...)
            {
                PE_WARN("[Import] Import and place failed with an unknown error");
            }

            GUIState::s_modelLoading = false;
            QueueMainThreadAction([this]()
                                  {
                if (auto *fb = GetWidget<FileBrowser>())
                    fb->RefreshCache(); }); });
    }
#endif

    void GUI::ImportModelsAsync(std::vector<std::string> paths)
    {
        if (paths.empty())
            return;

        GUIState::s_modelLoading = true;
        ThreadPool::GUI.Enqueue([this, paths = std::move(paths)]()
                                {
            try
            {
                int skipped = 0;
                std::vector<std::pair<std::filesystem::path, std::filesystem::path>> jobs;
                for (const std::string &p : paths)
                {
                    // The selector hands back UTF-8; reconstruct the path from UTF-8 (path(std::string)
                    // would mis-decode it as ANSI on Windows for non-ASCII names) and keep the stem as a
                    // path object so we never call the throwing narrow string() conversion.
                    std::filesystem::path src(reinterpret_cast<const char8_t *>(p.c_str()));
                    std::filesystem::path stem = src.stem();

                    // Cooked assets are build artifacts: write under the build-tree Assets dir
                    // (gitignored), where the file browser also shows them. Never the source tree.
                    std::filesystem::path outDir = std::filesystem::path(Path::Assets) / "Models" / stem;
                    std::filesystem::path outPemesh = outDir / stem;
                    outPemesh += ModelAssetCooked::kExtension;
                    if (CookTargetUpToDate(src, outPemesh))
                    {
                        ++skipped; // already cooked and source unchanged
                        continue;
                    }
                    jobs.emplace_back(std::move(src), std::move(outPemesh));
                }
                const int ok = CookModelsToPemesh(jobs); // one PhasmaCook process for the whole set
#if !defined(PE_WEB)
                std::error_code ownerEc;
                for (const auto &job : jobs)
                {
                    if (std::filesystem::exists(job.second, ownerEc))
                        RecordCookedSourceOwner(job.first, job.second);
                }
#endif
                PE_INFO("[Import] Cooked %d, skipped %d up-to-date / %zu model(s)", ok, skipped, paths.size());
            }
            catch (const std::exception &e)
            {
                PE_WARN("[Import] Batch import aborted: %s", e.what());
            }
            catch (...)
            {
                PE_WARN("[Import] Batch import aborted by an unknown error");
            }

            // Always clear the busy flag and refresh, even if the batch threw — otherwise every
            // import/load menu item stays disabled for the rest of the session.
            GUIState::s_modelLoading = false;
            QueueMainThreadAction([this]()
                                  {
                if (auto *fb = GetWidget<FileBrowser>())
                    fb->RefreshCache(); }); });
    }

    void GUI::ImportFolderAsync(std::string srcFolder)
    {
        // The selector hands back UTF-8; decode it as UTF-8 (not ANSI) so a folder path with non-ASCII
        // characters resolves correctly on Windows.
        std::filesystem::path src(reinterpret_cast<const char8_t *>(srcFolder.c_str()));
        std::error_code ec;
        if (!std::filesystem::is_directory(src, ec))
        {
            PE_WARN("[Import] Not a folder: %s", srcFolder.c_str());
            return;
        }

        GUIState::s_modelLoading = true;
        ThreadPool::GUI.Enqueue([this, src]()
                                {
            try
            {
                // Show a sensible progress title from the start so the long scan/copy phase doesn't
                // sit under a stale "Uploading to GPU" bar (CookModelsToPemesh drives it after).
                auto &loading = Settings::Get<SceneSettings>().loading;
                loading.SetName("Importing folder");
                loading.total = 0;
                loading.current = 0;

                // Mirror the source tree under Assets/<folderName>/. Source models are cooked to
                // ".pemesh" in place (the cook brings their textures to the same relative paths);
                // every other file is copied verbatim. The source model files are not copied.
                const std::filesystem::path destRoot = std::filesystem::path(Path::Assets) / src.filename();

                // Skip version-control metadata: when the picked folder is a git checkout, ".git" holds
                // gigabytes of objects that are not asset data.
                auto isVcsPath = [](const std::filesystem::path &rel)
                {
                    for (const auto &part : rel)
                        if (part == ".git")
                            return true;
                    return false;
                };

                std::vector<std::filesystem::path> models;
                std::vector<std::pair<std::filesystem::path, std::filesystem::path>> copies; // (src, dst)

                std::error_code itEc;
                for (auto it = std::filesystem::recursive_directory_iterator(
                         src, std::filesystem::directory_options::skip_permission_denied, itEc);
                     it != std::filesystem::recursive_directory_iterator(); it.increment(itEc))
                {
                    if (itEc)
                    {
                        itEc.clear();
                        continue;
                    }
                    std::error_code regEc;
                    if (!it->is_regular_file(regEc) || regEc)
                        continue;

                    const std::filesystem::path &p = it->path();
                    std::error_code relEc;
                    std::filesystem::path rel = std::filesystem::relative(p, src, relEc);
                    if (relEc || rel.empty() || isVcsPath(rel))
                        continue;

                    if (FileBrowser::IsSourceModelFile(p))
                        models.push_back(p);
                    else
                        copies.emplace_back(p, destRoot / rel);
                }

                // 1) Copy all non-model data verbatim (mirroring the tree). Skip files already mirrored
                //    (same size + not older) so re-importing the same folder is incremental.
                loading.SetName("Copying files");
                loading.total = static_cast<uint32_t>(copies.size());
                loading.current = 0;
                int copied = 0, copySkipped = 0;
                for (const auto &io : copies)
                {
                    loading.current = static_cast<uint32_t>(copied + copySkipped);
                    if (CopyTargetUpToDate(io.first, io.second))
                    {
                        ++copySkipped;
                        continue;
                    }
                    std::error_code cec;
                    std::filesystem::create_directories(io.second.parent_path(), cec);
                    std::filesystem::copy_file(io.first, io.second,
                                               std::filesystem::copy_options::overwrite_existing, cec);
                    if (cec)
                        PE_WARN("[Import] Copy failed '%s': %s", PathUtf8(io.first.filename()).c_str(),
                                cec.message().c_str());
                    else
                        ++copied;
                }

                // 2) Cook each source model into its mirrored location. Skip ones whose ".pemesh" is
                //    already up to date with the source, then cook the rest in ONE PhasmaCook process.
                int cookSkipped = 0;
                std::vector<std::pair<std::filesystem::path, std::filesystem::path>> cookJobs;
                for (const std::filesystem::path &m : models)
                {
                    std::error_code relEc;
                    std::filesystem::path rel = std::filesystem::relative(m, src, relEc);
                    if (relEc)
                        continue;
                    std::filesystem::path outPemesh =
                        (destRoot / rel).replace_extension(ModelAssetCooked::kExtension);
                    if (CookTargetUpToDate(m, outPemesh))
                    {
                        ++cookSkipped;
                        continue;
                    }
                    cookJobs.emplace_back(m, std::move(outPemesh));
                }
                const int cooked = CookModelsToPemesh(cookJobs);

                PE_INFO("[Import] Folder '%s' -> %s : cooked %d (skipped %d), copied %d (skipped %d)",
                        PathUtf8(src.filename()).c_str(), PathUtf8(destRoot).c_str(),
                        cooked, cookSkipped, copied, copySkipped);
            }
            catch (const std::exception &e)
            {
                PE_WARN("[Import] Folder import aborted: %s", e.what());
            }
            catch (...)
            {
                PE_WARN("[Import] Folder import aborted by an unknown error");
            }

            // Always clear the busy flag and refresh, even if the import threw.
            GUIState::s_modelLoading = false;
            QueueMainThreadAction([this]()
                                  {
                if (auto *fb = GetWidget<FileBrowser>())
                    fb->RefreshCache(); }); });
    }

    void GUI::ShowLoadSceneMenuItem()
    {
        if (ImGui::MenuItem("Load Scene...", "Load a scene from JSON"))
        {
            RendererSystem *rs = GetGlobalSystem<RendererSystem>();
            if (rs && rs->GetScene().IsDirty())
            {
                m_showSaveBeforeLoad = true;
            }
            else
            {
                OpenLoadSceneDialog();
            }
        }
        ui::ItemTooltip("Load a .pescene file, prompting first if the current scene is dirty.");
    }

    void GUI::OpenLoadSceneDialog()
    {
        auto *fs = GetWidget<FileSelector>();
        if (!fs)
            return;

        auto onSceneSelected = [this](const std::string &path)
        {
            ThreadPool::GUI.Enqueue([this, path]()
                                    {
                    auto preload = std::make_shared<ScenePreloadHandle>(pe::PreloadScene(path));
                    QueueMainThreadAction([this, preload]()
                                          {
                        if (preload->IsValid())
                        {
                            pe::LoadSceneApply(std::move(*preload));
                            UndoRedo::Instance().Clear();
                            SaveEditorConfig();
                        } }); });
            return true;
        };

        std::vector<std::string> exts = {};
        fs->OpenSelection(onSceneSelected, exts);
    }

    void GUI::DrawSaveBeforeLoadPopup()
    {
        if (m_showSaveBeforeLoad)
        {
            ImGui::OpenPopup("Save Scene?");
            m_showSaveBeforeLoad = false;
        }

        if (ImGui::BeginPopupModal("Save Scene?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::Text("Current scene has unsaved changes.\nDo you want to save before loading?");
            ImGui::Dummy(ImVec2(0, 10));

            if (ImGui::Button("Save", ui::DialogButtonSize("Save", 6.2f)))
            {
                ImGui::CloseCurrentPopup();
                SaveBeforeAction([this]()
                                 { OpenLoadSceneDialog(); });
            }
            ui::ItemTooltip("Save the current scene, then continue loading another scene.");
            ImGui::SameLine();
            if (ImGui::Button("Don't Save", ui::DialogButtonSize("Don't Save", 6.2f)))
            {
                ImGui::CloseCurrentPopup();
                OpenLoadSceneDialog();
            }
            ui::ItemTooltip("Discard unsaved changes and continue loading another scene.");
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ui::DialogButtonSize("Cancel", 6.2f)))
            {
                ImGui::CloseCurrentPopup();
            }
            ui::ItemTooltip("Cancel loading and keep the current scene open.");
            ImGui::EndPopup();
        }
    }

    void GUI::NewScene()
    {
        RendererSystem *rs = GetGlobalSystem<RendererSystem>();
        if (!rs)
            return;

        if (rs->GetScene().IsDirty())
            m_showSaveBeforeNew = true;
        else
        {
            pe::NewScene();
            SaveEditorConfig();
            UndoRedo::Instance().Clear();
        }
    }

    void GUI::DrawSaveBeforeNewPopup()
    {
        if (m_showSaveBeforeNew)
        {
            ImGui::OpenPopup("Save Before New?");
            m_showSaveBeforeNew = false;
        }

        if (ImGui::BeginPopupModal("Save Before New?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::Text("Current scene has unsaved changes.\nDo you want to save before creating a new scene?");
            ImGui::Dummy(ImVec2(0, 10));

            if (ImGui::Button("Save", ui::DialogButtonSize("Save", 6.2f)))
            {
                ImGui::CloseCurrentPopup();
                SaveBeforeAction([this]()
                                 {
                    pe::NewScene();
                    SaveEditorConfig();
                    UndoRedo::Instance().Clear(); });
            }
            ui::ItemTooltip("Save the current scene, then create a new scene.");
            ImGui::SameLine();
            if (ImGui::Button("Don't Save", ui::DialogButtonSize("Don't Save", 6.2f)))
            {
                RendererSystem *rs = GetGlobalSystem<RendererSystem>();
                if (rs)
                {
                    pe::NewScene();
                    SaveEditorConfig();
                }
                UndoRedo::Instance().Clear();
                ImGui::CloseCurrentPopup();
            }
            ui::ItemTooltip("Discard unsaved changes and create a new scene.");
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ui::DialogButtonSize("Cancel", 6.2f)))
                ImGui::CloseCurrentPopup();
            ui::ItemTooltip("Cancel creating a new scene.");

            ImGui::EndPopup();
        }
    }

    void GUI::ShowSaveSceneMenuItem()
    {
        if (ImGui::MenuItem("Save Scene...", "Ctrl+S"))
            RequestSaveScene();
        ui::ItemTooltip("Save the current scene, or choose a path if it has not been saved yet.");
    }

    // Interactive Save entry point (Ctrl+S / menu). Routes a first-time save to the
    // Save-As dialog (which already confirms via its own path picker / overwrite
    // prompt); for an already-saved scene it raises a confirm popup before writing,
    // so a stray keystroke can't silently overwrite the file on disk.
    void GUI::RequestSaveScene()
    {
        RendererSystem *rs = GetGlobalSystem<RendererSystem>();
        if (!rs)
            return;
        const auto &scenePath = rs->GetScene().GetScenePath();
        if (scenePath.empty())
        {
            ShowSaveSceneMenuItem_Action();
            return;
        }
        m_confirmSavePath = scenePath;
        m_showConfirmSave = true;
    }

    void GUI::DrawConfirmSavePopup()
    {
        if (m_showConfirmSave)
        {
            ImGui::OpenPopup("Save Scene?##confirm");
            m_showConfirmSave = false;
        }

        if (ImGui::BeginPopupModal("Save Scene?##confirm", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::Text("Overwrite this scene file on disk?");
            ImGui::Dummy(ImVec2(0, 4));
            ImGui::TextDisabled("%s", m_confirmSavePath.string().c_str());
            ImGui::Dummy(ImVec2(0, 10));

            // Right-align the Save/Cancel pair within the auto-sized popup.
            const float btnW = 100.0f;
            const float pairW = btnW * 2.0f + ImGui::GetStyle().ItemSpacing.x;
            const float avail = ImGui::GetContentRegionAvail().x;
            if (avail > pairW)
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - pairW));

            if (ImGui::Button("Save", ImVec2(btnW, 0)))
            {
                SaveSelectedScene(m_confirmSavePath, {});
                m_confirmSavePath.clear();
                ImGui::CloseCurrentPopup();
            }
            ui::ItemTooltip("Overwrite the scene file on disk.");
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(btnW, 0)))
            {
                m_confirmSavePath.clear();
                ImGui::CloseCurrentPopup();
            }
            ui::ItemTooltip("Cancel — do not write the scene file.");
            ImGui::EndPopup();
        }
    }

    void GUI::SaveBeforeAction(std::function<void()> onSaved)
    {
        auto *rs = GetGlobalSystem<RendererSystem>();
        if (!rs)
            return;

        const auto path = rs->GetScene().GetScenePath();
        if (path.empty())
            ShowSaveSceneMenuItem_Action(std::move(onSaved));
        else if (pe::SaveScene(path))
            onSaved();
    }

    void GUI::SaveSelectedScene(const std::filesystem::path &path, std::function<void()> onSaved)
    {
        if (!pe::SaveScene(path))
            return;

        if (onSaved)
            QueueMainThreadAction(std::move(onSaved));
    }

    void GUI::ShowSaveSceneMenuItem_Action(std::function<void()> onSaved)
    {
        m_showOverwriteConfirmation = false;
        m_pendingSavePath.clear();
        m_overwriteOnSaved = {};

        auto *fs = GetWidget<FileSelector>();
        if (fs)
        {
            // Suggest the current scene name, or "untitled" if none
            std::string suggestedName = "untitled";
            if (auto *rs = GetGlobalSystem<RendererSystem>())
            {
                const auto &scenePath = rs->GetScene().GetScenePath();
                if (!scenePath.empty())
                    suggestedName = scenePath.stem().string();
            }
            suggestedName += ".pescene";

            std::vector<std::string> exts = {".pescene"};
            fs->OpenSelection([this, onSaved](const std::string &path)
                              {
                std::filesystem::path savePath(path);
                if (savePath.extension() != ".pescene")
                    savePath += ".pescene";

                if (std::filesystem::exists(savePath))
                {
                    m_pendingSavePath = savePath;
                    m_overwriteOnSaved = onSaved;
                    m_showOverwriteConfirmation = true;
                    return true; // Close file selector, show overwrite prompt
                }

                SaveSelectedScene(savePath, onSaved);
                return true; }, exts, Path::Assets + "Scenes/", {}, suggestedName, "Save");
        }
    }

    void GUI::DrawOverwriteConfirmationPopup()
    {
        if (!m_showOverwriteConfirmation)
            return;

        ImVec2 center = ImGui::GetMainViewport()->GetCenter();
        ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowFocus();

        bool open = true;
        if (ImGui::Begin("Overwrite File?", &open, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking))
        {
            std::string filename = m_pendingSavePath.filename().string();
            ImGui::Text("'%s' already exists.\nDo you want to overwrite it?", filename.c_str());
            ImGui::Separator();

            if (ImGui::Button("Overwrite", ui::DialogButtonSize("Overwrite", 9.2f)))
            {
                auto savePath = m_pendingSavePath;
                SaveSelectedScene(savePath, std::exchange(m_overwriteOnSaved, {}));
                m_pendingSavePath.clear();
                m_showOverwriteConfirmation = false;
                if (auto *fs = GetWidget<FileSelector>())
                    fs->CancelSelection();
            }
            ui::ItemTooltip("Overwrite the existing scene file.");
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ui::DialogButtonSize("Cancel", 9.2f)))
            {
                m_pendingSavePath.clear();
                m_overwriteOnSaved = {};
                m_showOverwriteConfirmation = false;
            }
            ui::ItemTooltip("Choose a different save path.");
        }
        ImGui::End();

        if (!open)
        {
            m_pendingSavePath.clear();
            m_overwriteOnSaved = {};
            m_showOverwriteConfirmation = false;
        }
    }

    void GUI::ShowExitMenuItem()
    {
        if (ImGui::MenuItem("Exit", "Exit"))
            m_showExitConfirmation = true;
        ui::ItemTooltip("Exit the editor, prompting if the scene has unsaved changes.");
    }

    void GUI::RunScriptTests(const std::vector<std::string> &paths, const std::string &label)
    {
        if (paths.empty())
        {
            PE_WARN("[LuaTests] No script tests available for '%s'", label.c_str());
            return;
        }

        auto *scriptSystem = GetGlobalSystem<ScriptSystem>();
        if (!scriptSystem)
        {
            Log::Error("[LuaTests] ScriptSystem is unavailable");
            return;
        }

        const std::string result = scriptSystem->RunScriptTests(paths);
        size_t lineStart = 0;
        while (lineStart <= result.size())
        {
            size_t lineEnd = result.find('\n', lineStart);
            std::string line = result.substr(lineStart, lineEnd == std::string::npos ? std::string::npos : lineEnd - lineStart);
            if (!line.empty())
            {
                if (IsScriptTestFailureLine(line))
                    Log::Error("[LuaTests] " + StripScriptTestSeverityPrefix(line));
                else if (IsScriptTestWarningLine(line))
                    PE_WARN("[LuaTests] %s", StripScriptTestSeverityPrefix(line).c_str());
                else
                    PE_INFO("[LuaTests] %s", line.c_str());
            }

            if (lineEnd == std::string::npos)
                break;
            lineStart = lineEnd + 1;
        }

        if (auto *console = GetWidget<Console>())
            console->FocusWithFilter("[LuaTests]");
    }

    void GUI::ShowRunScriptTestsMenu()
    {
        const bool runTestsOpen = ImGui::BeginMenu("Run Script Tests");
        ui::ItemTooltip("Run Lua editor script tests and focus the console output.");
        if (!runTestsOpen)
            return;

        auto *scriptSystem = GetGlobalSystem<ScriptSystem>();
        if (!scriptSystem)
        {
            ImGui::MenuItem("Script System Unavailable", nullptr, false, false);
            ui::ItemTooltip("ScriptSystem is not available in this editor session.", ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled);
            ImGui::EndMenu();
            return;
        }

        const std::vector<std::string> tests = scriptSystem->GetTestScriptPaths();
        if (ImGui::MenuItem("Run All", nullptr, false, !tests.empty()))
            RunScriptTests(tests, "all script tests");
        ui::ItemTooltip("Run every discovered Lua script test.", ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled);

        ImGui::Separator();

        if (tests.empty())
        {
            ImGui::MenuItem("No Test Scripts Found", nullptr, false, false);
            ui::ItemTooltip("No scripts were discovered in the test script folders.", ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled);
            ImGui::EndMenu();
            return;
        }

        for (const auto &testPath : tests)
        {
            const std::string label = std::filesystem::path(testPath).stem().string();
            if (ImGui::MenuItem(label.c_str()))
                RunScriptTests({testPath}, label);
            ui::ItemTooltip("Run this Lua script test.");
        }

        ImGui::EndMenu();
    }

    void GUI::SaveEditorConfig()
    {
        RendererSystem *rs = GetGlobalSystem<RendererSystem>();
        if (!rs)
            return;

        const auto &scenePath = rs->GetScene().GetScenePath();
        const std::string startupScene = MakePortableStartupScenePath(scenePath);

        // Keep editor restore and runtime/launcher startup selection in sync.
        std::string error;
        if (!WriteEditorStartupScene({}, startupScene, &error) && !error.empty())
            PE_WARN("[Runtime] Could not write editor startup scene: %s", error.c_str());

        error.clear();
        if (!WriteRuntimeStartupScene({}, startupScene, &error) && !error.empty())
            PE_WARN("[Runtime] Could not write startup scene setting: %s", error.c_str());
    }

    void GUI::SaveWindowState()
    {
        nlohmann::json j;
        for (const auto &w : m_menuWindowWidgets)
            j[w->GetName()] = *w->GetOpen();

        std::ofstream f(WindowStatePath());
        if (f)
            f << j.dump(2);
    }

    void GUI::SetEditorMode(bool agent)
    {
        m_pendingAgentMode = agent ? 1 : 0;
    }

    // Runs at the top of Update, before any editor window begins this frame. Loading .ini data
    // mid-session is supported: the dock handler clears its nodes on read and every live window
    // gets its saved DockId re-applied (imgui.cpp, DockSettingsHandler_ClearAll / ApplyWindowSettings).
    void GUI::ApplyPendingEditorMode()
    {
        if (m_pendingAgentMode < 0)
            return;

        const bool agent = m_pendingAgentMode == 1;
        m_pendingAgentMode = -1;
        if (agent == s_agentMode)
            return;

        SaveWindowState();
        ImGui::SaveIniSettingsToDisk(m_iniFilePath.c_str());

        s_agentMode = agent;
        m_iniFilePath = LayoutIniPath();
        ImGui::GetIO().IniFilename = m_iniFilePath.c_str();

        ImGui::ClearIniSettings();
        if (std::filesystem::exists(m_iniFilePath))
            ImGui::LoadIniSettingsFromDisk(m_iniFilePath.c_str());
        else
            m_requestDockReset = true;

        LoadWindowState();
        PersistEditorLayoutSettings();
        PE_INFO("[Editor] %s mode", agent ? "Agent" : "Normal");
    }

    void GUI::ApplyAgentWindowDefaults()
    {
        for (auto &w : m_menuWindowWidgets)
            *w->GetOpen() = w->GetName() == "Console";
    }

    void GUI::LoadWindowState()
    {
        std::ifstream f(WindowStatePath());
        if (!f)
        {
            if (s_agentMode)
                ApplyAgentWindowDefaults();
            return;
        }

        nlohmann::json j = nlohmann::json::parse(f, nullptr, false);
        if (j.is_discarded())
            return;

        for (auto &w : m_menuWindowWidgets)
        {
            auto it = j.find(w->GetName());
            if (it != j.end() && it->is_boolean())
                *w->GetOpen() = it->get<bool>();
        }
    }

    void GUI::LoadAgentConfig()
    {
        const std::string configPath = Path::Assets + "Agent/agent_config.json";
        const auto repoRoot = GetEditorRepoRootFromAssets();
        const nlohmann::json defaultConfig = BuildDefaultAgentConfig(repoRoot);

        m_mcpStartEnabled = false;

        std::ifstream f(configPath);
        if (!f)
        {
            WriteAgentConfigFile(configPath, defaultConfig);
            PE_INFO("[MCP] Created default agent_config.json");
            ApplyDefaultCodebaseIndexingConfig(repoRoot, m_codebase.MutableIndexingConfig());
            return;
        }

        nlohmann::json j;
        try
        {
            j = nlohmann::json::parse(f);
        }
        catch (...)
        {
            PE_WARN("[Agent] Failed to parse agent_config.json — leaving file unchanged and using defaults for this run");
            ApplyDefaultCodebaseIndexingConfig(repoRoot, m_codebase.MutableIndexingConfig());
            return;
        }

        bool changed = MergeJsonDefaults(j, defaultConfig);
        if (j.contains("indexing") && j["indexing"].is_object() &&
            defaultConfig.contains("indexing") && defaultConfig["indexing"].is_object())
        {
            changed |= AddDefaultJsonStringArrayItems(j["indexing"], defaultConfig["indexing"], "directories");
            changed |= AddDefaultJsonStringArrayItems(j["indexing"], defaultConfig["indexing"], "include_files");
            changed |= AddDefaultJsonStringArrayItems(j["indexing"], defaultConfig["indexing"], "skip_directories");
        }

        // Migration: scrub the obsolete `completion` block written by builds prior to the
        // PhasmaAgent → PhasmaMCP refactor. The in-engine AICompletionService was retired
        // (see Phasma/Editor/Code/GUI/AI/ removal), so any provider api_key kept living in
        // plaintext for no runtime use. Remove it on first load.
        if (j.contains("completion"))
        {
            PE_WARN("[MCP] Removing obsolete `completion` block from agent_config.json "
                    "(in-engine completion was retired; any stored api_key is being scrubbed).");
            j.erase("completion");
            changed = true;
        }

        if (changed)
        {
            WriteAgentConfigFile(configPath, j);
            PE_INFO("[MCP] Updated agent_config.json");
        }

        m_mcpStartEnabled = j.value("mcp", false);

        // Indexing config — always start from defaults so a partial JSON doesn't leave skip lists empty
        auto &config = m_codebase.MutableIndexingConfig();
        ApplyDefaultCodebaseIndexingConfig(repoRoot, config);
        if (j.contains("indexing") && j["indexing"].is_object())
        {
            const auto &idx = j["indexing"];

            const auto loadStrings = [&](const char *key, std::vector<std::string> &vec)
            {
                if (idx.contains(key) && idx[key].is_array())
                {
                    vec.clear();
                    for (const auto &item : idx[key])
                        if (item.is_string())
                            vec.push_back(item.get<std::string>());
                }
            };

            loadStrings("directories", config.directories);
            loadStrings("include_files", config.include_files);
            loadStrings("skip_directories", config.skip_directories);
            loadStrings("skip_files", config.skip_files);
            loadStrings("skip_extensions", config.skip_extensions);
            loadStrings("skip_regex", config.skip_regex);
        }

        PE_INFO("[MCP] Startup: %s", m_mcpStartEnabled ? "enabled" : "disabled");
    }

    void GUI::LoadEditorConfig(const RuntimeStartupSceneSelection &startupScene)
    {
        if (!startupScene.warning.empty())
            PE_WARN("[Runtime] %s", startupScene.warning.c_str());
        if (startupScene.IsExplicitEmpty())
            return;

        if (startupScene.scenePath.empty())
            return;

        if (!std::filesystem::exists(startupScene.scenePath))
        {
            Log::Warn("Startup scene not found: " + startupScene.scenePath.generic_string());
            if (startupScene.source == RuntimeStartupSceneSource::EditorConfig)
            {
                std::string error;
                if (!WriteEditorStartupScene({}, "", &error) && !error.empty())
                    PE_WARN("[Runtime] Could not clear editor startup scene: %s", error.c_str());
            }
            return;
        }

        RendererSystem *rs = GetGlobalSystem<RendererSystem>();
        if (rs)
        {
            pe::LoadScene(startupScene.scenePath);
            SaveEditorConfig();
            UndoRedo::Instance().Clear();
        }
    }

    void GUI::TriggerExitConfirmation()
    {
        RendererSystem *rs = GetGlobalSystem<RendererSystem>();
        if (rs && rs->GetScene().IsDirty())
            m_showExitConfirmation = true;
        else
        {
            SaveEditorConfig();
            EventSystem::PushEvent(EventType::Quit);
        }
    }

    void GUI::DrawExitPopup()
    {
        if (m_showExitConfirmation)
        {
            ImGui::OpenPopup("Exit##confirm");
            m_showExitConfirmation = false;
        }

        ImVec2 center = ImGui::GetMainViewport()->GetCenter();
        ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

        if (ImGui::BeginPopupModal("Exit##confirm", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::Text("The scene has unsaved changes.");
            ImGui::Dummy(ImVec2(0, 4));
            ImGui::Separator();
            ImGui::Dummy(ImVec2(0, 4));

            if (ImGui::Button("Save & Exit", ui::DialogButtonSize("Save & Exit", 8.5f)))
            {
                ImGui::CloseCurrentPopup();
                SaveBeforeAction([this]()
                                 {
                    SaveEditorConfig();
                    EventSystem::PushEvent(EventType::Quit); });
            }
            ui::ItemTooltip("Save the current scene, then exit the editor.");
            ImGui::SameLine();
            if (ImGui::Button("Discard & Exit", ui::DialogButtonSize("Discard & Exit", 8.5f)))
            {
                SaveEditorConfig();
                EventSystem::PushEvent(EventType::Quit);
                ImGui::CloseCurrentPopup();
            }
            ui::ItemTooltip("Exit the editor without saving scene changes.");
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ui::DialogButtonSize("Cancel", 6.2f)))
                ImGui::CloseCurrentPopup();
            ui::ItemTooltip("Cancel exit and return to the editor.");

            ImGui::EndPopup();
        }
    }

    static void SetInitialWindowSizeFraction(float widthFraction, float heightFraction = -1.0f, ImGuiCond cond = ImGuiCond_FirstUseEver)
    {
        const ImGuiViewport *viewport = ImGui::GetMainViewport();
        ImVec2 size = ImVec2(
            viewport->WorkSize.x * widthFraction,
            viewport->WorkSize.y * (heightFraction > 0.0f ? heightFraction : widthFraction));
        ImGui::SetNextWindowSize(size, cond);
    }

    void GUI::BuildDockspace()
    {
        if (!(ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_DockingEnable))
            return;

        ImGuiViewport *viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x, viewport->WorkPos.y + ToolbarHeight()));
        ImGui::SetNextWindowSize(ImVec2(viewport->WorkSize.x, viewport->WorkSize.y - ToolbarHeight()));
        ImGui::SetNextWindowViewport(viewport->ID);

        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));

        const ImGuiWindowFlags windowFlags =
            ImGuiWindowFlags_NoDocking |
            ImGuiWindowFlags_NoTitleBar |
            ImGuiWindowFlags_NoCollapse |
            ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoBringToFrontOnFocus |
            ImGuiWindowFlags_NoNavFocus |
            ImGuiWindowFlags_NoBackground;

        bool open = true;
        ImGui::Begin("EditorDockSpaceHost", &open, windowFlags);
        ImGui::PopStyleVar(3);

        // Agent mode drops the tab strip of any dock node holding a single window.
        const ImGuiDockNodeFlags dockspaceFlags = s_agentMode
                                                      ? ImGuiDockNodeFlags_AutoHideTabBar
                                                      : ImGuiDockNodeFlags_None;

        ImGuiID dockspaceId = ImGui::GetID("EditorDockSpace");
        m_dockspaceId = static_cast<uint32_t>(dockspaceId);
        ImGui::DockSpace(dockspaceId, ImVec2(0.0f, 0.0f), dockspaceFlags);

        if (m_requestDockReset)
        {
            ImGuiViewport *vp = ImGui::GetMainViewport();
            if (vp->WorkSize.x > 0 && vp->WorkSize.y > 0)
            {
                ResetDockspaceLayout(m_dockspaceId);
                m_requestDockReset = false;
            }
        }

        if (m_placeAgentConsole)
            PlaceAgentConsole();

        ImGui::End();
    }

    void GUI::ResetDockspaceLayout(uint32_t dockspaceId)
    {
        if (dockspaceId == 0)
            return;

        ImGuiID dockspace = static_cast<ImGuiID>(dockspaceId);
        ImGuiViewport *viewport = ImGui::GetMainViewport();
        ImVec2 dockPos(viewport->WorkPos.x, viewport->WorkPos.y + ToolbarHeight());
        ImVec2 dockSize(viewport->WorkSize.x, viewport->WorkSize.y - ToolbarHeight());

        ImGui::DockBuilderRemoveNode(dockspace);
        ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
        ImGui::DockBuilderSetNodePos(dockspace, dockPos);
        ImGui::DockBuilderSetNodeSize(dockspace, dockSize);

        if (s_agentMode)
        {
            ApplyAgentWindowDefaults();

            // The viewport fills the window; the Console floats over it (placed once it exists).
            ImGui::DockBuilderDockWindow("Viewport", dockspace);
            ImGui::DockBuilderFinish(dockspace);
            m_placeAgentConsole = true;
            return;
        }

        constexpr float dockRightFrac = 1.0f / 7.0f;
        constexpr float dockLeftFrac = 1.0f / 6.0f;
        constexpr float dockBottomFrac = 1.0f / 4.5f;

        ImGuiID dockMainId = dockspace;

        ImGuiID dockRight = ImGui::DockBuilderSplitNode(dockMainId, ImGuiDir_Right, dockRightFrac, nullptr, &dockMainId);
        ImGuiID dockBottom = ImGui::DockBuilderSplitNode(dockMainId, ImGuiDir_Down, dockBottomFrac, nullptr, &dockMainId);
        ImGuiID dockLeft = ImGui::DockBuilderSplitNode(dockMainId, ImGuiDir_Left, dockLeftFrac, nullptr, &dockMainId);

        // Central node is now dockMainId - dock the Viewport there
        ImGui::DockBuilderDockWindow("Viewport", dockMainId);

        // Left - Hierarchy (Profiler is floating)
        ImGui::DockBuilderDockWindow("Hierarchy", dockLeft);

        // Right - Properties
        ImGui::DockBuilderDockWindow("Properties", dockRight);
        ImGui::DockBuilderDockWindow("Camera", dockRight);

        ImGui::DockBuilderDockWindow("File Browser", dockBottom);
        ImGui::DockBuilderDockWindow("Console", dockBottom);
        ImGui::DockBuilderFinish(dockspace);

        if (auto *console = GetWidget<Console>())
            *console->GetOpen() = true;

        if (auto *browser = GetWidget<FileBrowser>())
        {
            *browser->GetOpen() = true;
            m_focusBrowserAfterReset = true;
        }
    }

    // Floating Console in the bottom-right corner of the main window, undocked.
    void GUI::PlaceAgentConsole()
    {
        ImGuiWindow *console = ImGui::FindWindowByName("Console");
        if (!console)
            return;

        const ImGuiViewport *vp = ImGui::GetMainViewport();
        const ImVec2 size(vp->WorkSize.x * 0.45f, vp->WorkSize.y * 0.35f);
        const float margin = 16.0f;
        const ImVec2 pos(vp->WorkPos.x + vp->WorkSize.x - size.x - margin,
                         vp->WorkPos.y + vp->WorkSize.y - size.y - margin);

        ImGui::SetWindowDock(console, 0, ImGuiCond_Always);
        ImGui::SetWindowPos(console, pos, ImGuiCond_Always);
        ImGui::SetWindowSize(console, size, ImGuiCond_Always);
        m_placeAgentConsole = false;
    }

    void GUI::StatusBar()
    {
        ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_MenuBar;
        float height = ImGui::GetFrameHeight();
        if (!ImGui::BeginViewportSideBar("##StatusBar", ImGui::GetMainViewport(), ImGuiDir_Down, height, flags))
        {
            ImGui::End();
            return;
        }
        ImGui::BeginMenuBar();

        auto *console = GetWidget<Console>();
        const int warns = console ? console->GetWarnCount() : 0;
        const int errors = console ? console->GetErrorCount() : 0;

        // Transparent button style — just coloured text that highlights on hover
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1, 1, 1, 0.08f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1, 1, 1, 0.15f));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6, 1));

        // Error button
        {
            char buf[32];
            snprintf(buf, sizeof(buf), "x %d##errbtn", errors);
            ImGui::PushStyleColor(ImGuiCol_Text, errors > 0 ? ImVec4(1.f, 0.35f, 0.35f, 1.f)
                                                            : ImVec4(0.45f, 0.45f, 0.45f, 1.f));
            if (ImGui::SmallButton(buf) && console)
                console->FocusWithFilter("[ERROR]");
            ImGui::PopStyleColor();
            ui::ItemTooltip("Filter the console to error messages.");
        }

        ImGui::SameLine(0, 8);

        // Warning button
        {
            char buf[32];
            snprintf(buf, sizeof(buf), "! %d##warnbtn", warns);
            ImGui::PushStyleColor(ImGuiCol_Text, warns > 0 ? ImVec4(1.f, 0.85f, 0.1f, 1.f)
                                                           : ImVec4(0.45f, 0.45f, 0.45f, 1.f));
            if (ImGui::SmallButton(buf) && console)
                console->FocusWithFilter("[WARN]");
            ImGui::PopStyleColor();
            ui::ItemTooltip("Filter the console to warning messages.");
        }

        RefreshModelClips(ImGui::GetTime());
#if !defined(PE_WEB)
        // Module build stamp and MCP controls are native-only.
        RefreshModuleBuild(ImGui::GetTime());
        if (s_moduleBuild.valid)
        {
            const std::string text = s_moduleBuild.stale
                                         ? "Module " + FormatFileTime(s_moduleBuild.loaded) + "  ->  NEW BUILD " +
                                               FormatFileTime(s_moduleBuild.onDisk) + ": Tools > Reload Module"
                                         : "Module " + FormatFileTime(s_moduleBuild.loaded);
            const float pad = ImGui::GetStyle().FramePadding.x * 2.0f;
            const float w = ImGui::CalcTextSize(text.c_str()).x + pad + ImGui::CalcTextSize("MCP").x + pad + 8.f;
            ImGui::SetCursorPosX(ImGui::GetContentRegionMax().x - w);
            ImGui::PushStyleColor(ImGuiCol_Text, s_moduleBuild.stale ? ImVec4(1.f, 0.55f, 0.15f, 1.f) : ImVec4(0.45f, 0.45f, 0.45f, 1.f));
            ImGui::BeginDisabled(!s_moduleBuild.stale);
            if (ImGui::SmallButton(text.c_str()))
                ImGui::OpenPopup("##reload_module_confirm");
            ImGui::EndDisabled();
            ImGui::PopStyleColor();
            ui::ItemTooltip(s_moduleBuild.stale
                                ? "A newer PhasmaEditorModule is on disk. Click to swap it in (scene and layout are kept), or restart the editor."
                                : "Build time of the editor module this process loaded. After a rebuild use Tools > Reload Module or restart.",
                            ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled);

            // Confirmation opens just above the button, right-aligned with it.
            ImGui::SetNextWindowPos({ImGui::GetItemRectMax().x, ImGui::GetItemRectMin().y}, ImGuiCond_Appearing, {1.f, 1.f});
            if (ImGui::BeginPopup("##reload_module_confirm"))
            {
                ImGui::TextUnformatted("Reload the editor module now?");
                ImGui::TextDisabled("Scene and layout are kept. If PhasmaCore was rebuilt too, restart instead.");
                if (ImGui::Button("Reload"))
                {
                    EventSystem::PushEvent(EventType::ReloadModule);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel"))
                    ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
        }

        // MCP status button — right-aligned
        {
            const bool mcpRunning = IsMcpServerRunning();
            const float pad = ImGui::GetStyle().FramePadding.x * 2.0f;
            const float mcpW = ImGui::CalcTextSize("MCP").x + pad;
            ImGui::SetCursorPosX(ImGui::GetContentRegionMax().x - mcpW);

            const ImVec4 mcpColor = mcpRunning ? ImVec4(0.20f, 0.75f, 0.20f, 1.f)
                                               : ImVec4(0.45f, 0.45f, 0.45f, 1.f);
            ImGui::PushStyleColor(ImGuiCol_Text, mcpColor);
            if (ImGui::SmallButton("MCP"))
                SetMcpServerEnabled(!mcpRunning);
            ImGui::PopStyleColor();
            ui::ItemTooltip(mcpRunning ? "Disable the running editor MCP server." : "Start the editor MCP server.");
        }
#endif

        ImGui::PopStyleVar();
        ImGui::PopStyleColor(3);

        ImGui::EndMenuBar();
        ImGui::End();
    }

    void GUI::AgentMenu()
    {
        if (!ImGui::BeginMainMenuBar())
            return;

        if (ImGui::BeginMenu("File"))
        {
            if (ImGui::MenuItem("New Scene"))
                NewScene();
            ShowLoadSceneMenuItem();
            ShowSaveSceneMenuItem();
            if (ImGui::MenuItem("Save Scene As..."))
                ShowSaveSceneMenuItem_Action();
            if (ImGui::MenuItem("Build Game..."))
            {
                if (auto *dialog = GetWidget<BuildGameDialog>())
                    dialog->Open();
            }
            ui::ItemTooltip("Package the project into a standalone playable build.");
#if defined(PE_WEB)
            ShowExportSceneMenuItem();
#endif
#if !defined(PE_WEB)
            ImGui::Separator();
            if (ImGui::MenuItem("Reload Module"))
                EventSystem::PushEvent(EventType::ReloadModule);
#endif
            ImGui::Separator();
            ShowExitMenuItem();
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Mode"))
        {
            if (ImGui::MenuItem("Normal", "Ctrl+Shift+M", false))
                SetEditorMode(false);
            ui::ItemTooltip("Back to the full editor layout (all panels, toolbar and status bar).");
            ImGui::MenuItem("Agent", nullptr, true);
            ImGui::Separator();
            if (auto *console = GetWidget<Console>())
                ImGui::MenuItem("Console", nullptr, console->GetOpen());
            if (ImGui::MenuItem("Reset Layout"))
                m_requestDockReset = true;
            ui::ItemTooltip("Viewport fills the window, Console floats in the bottom-right corner.");
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Agent"))
        {
#if !defined(PE_WEB)
            const bool mcpRunning = IsMcpServerRunning();
            if (ImGui::MenuItem("MCP Server", nullptr, mcpRunning))
                SetMcpServerEnabled(!mcpRunning);
            if (ImGui::MenuItem("Index Codebase", nullptr, false, !m_isIndexing.load()))
                StartCodebaseIndexing();
#endif
            ImGui::Separator();
            if (ImGui::MenuItem("Command Palette", "Ctrl+P"))
            {
                if (auto *palette = GetWidget<CommandPalette>())
                    palette->Open();
            }
            ui::ItemTooltip("Search and run any editor action, including opening hidden panels.");
            ImGui::EndMenu();
        }

        AgentMenuPlayButton();
        AgentMenuStatus();
        ImGui::EndMainMenuBar();
    }

    void GUI::AgentMenuPlayButton()
    {
        const char *icon = GUIState::s_playMode ? ICON_FA_STOP : ICON_FA_PLAY;
        const float width = ImGui::GetFrameHeight();
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - width) * 0.5f);

        const ImVec4 stopColor(0.9f, 0.3f, 0.3f, 1.0f);
        const ImVec4 playColor(0.3f, 0.8f, 0.4f, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Text, GUIState::s_playMode ? stopColor : playColor);
        if (ImGui::Button(icon, ImVec2(width, 0.0f)))
        {
            if (GUIState::s_playMode)
                Stop();
            else
                Play();
        }
        ImGui::PopStyleColor(2);
        ui::ItemTooltip(GUIState::s_playMode
                            ? "Stop play mode (Esc)."
                            : "Enter play mode. Press Esc to return to the editor.");
    }

    // Right end of the agent menu bar: what the hidden status bar would say, only when it says something.
    void GUI::AgentMenuStatus()
    {
#if !defined(PE_WEB)
        RefreshModuleBuild(ImGui::GetTime());
#endif
        RefreshModelClips(ImGui::GetTime());

        auto *console = GetWidget<Console>();
        const int errors = console ? console->GetErrorCount() : 0;
        const int warns = console ? console->GetWarnCount() : 0;
#if !defined(PE_WEB)
        const bool mcpRunning = IsMcpServerRunning();
#endif

        char errText[24];
        char warnText[24];
        snprintf(errText, sizeof(errText), "x %d##agent_err", errors);
        snprintf(warnText, sizeof(warnText), "! %d##agent_warn", warns);

        // Right-align the shown buttons: each one is its label plus frame padding plus the gap before the next.
        const ImGuiStyle &style = ImGui::GetStyle();
#if !defined(PE_WEB)
        const char *mcpText = ICON_FA_CIRCLE " MCP";
        const char *staleText = "New build";
#endif
        auto buttonWidth = [&](const char *text, bool shown)
        {
            if (!shown)
                return 0.0f;

            return ImGui::CalcTextSize(text, nullptr, true).x + style.FramePadding.x * 2.0f + style.ItemSpacing.x;
        };

        float totalW = buttonWidth(errText, errors > 0) + buttonWidth(warnText, warns > 0) - style.ItemSpacing.x;
#if !defined(PE_WEB)
        totalW += buttonWidth(staleText, s_moduleBuild.stale) + buttonWidth(mcpText, true);
#endif
        ImGui::SetCursorPosX(ImGui::GetWindowWidth() - totalW - style.WindowPadding.x);

        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
#if !defined(PE_WEB)
        if (s_moduleBuild.stale)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.55f, 0.15f, 1.0f));
            if (ImGui::SmallButton(staleText))
                EventSystem::PushEvent(EventType::ReloadModule);
            ImGui::PopStyleColor();
            ui::ItemTooltip("A newer editor module is on disk. Click to reload it (scene and layout are kept).");
        }
#endif

        if (errors > 0)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.35f, 0.35f, 1.0f));
            if (ImGui::SmallButton(errText) && console)
                console->FocusWithFilter("[ERROR]");
            ImGui::PopStyleColor();
            ui::ItemTooltip("Filter the console to error messages.");
        }

        if (warns > 0)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.85f, 0.1f, 1.0f));
            if (ImGui::SmallButton(warnText) && console)
                console->FocusWithFilter("[WARN]");
            ImGui::PopStyleColor();
            ui::ItemTooltip("Filter the console to warning messages.");
        }

#if !defined(PE_WEB)
        const ImVec4 onColor(0.3f, 0.8f, 0.4f, 1.0f);
        const ImVec4 offColor(0.45f, 0.45f, 0.45f, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, mcpRunning ? onColor : offColor);
        if (ImGui::SmallButton(mcpText))
            SetMcpServerEnabled(!mcpRunning);
        ImGui::PopStyleColor(2);
        ui::ItemTooltip(mcpRunning
                            ? "MCP server running on 127.0.0.1:8765. Click to stop it."
                            : "MCP server stopped. Click to start it.");
#else
        ImGui::PopStyleColor();
#endif
    }

    void GUI::DrawEditorHelp()
    {
        struct ManualEntry
        {
            const char *title;
            const char *fileName;
            const char *summary;
            const char *offlineFallback;
        };

        static constexpr ManualEntry kManuals[] = {
            {"Editor Manual",
             "editor.md",
             "Scene editing, docking layout, gizmos, asset import, and play mode.",
             "Use File > New/Load/Save Scene, File > Import to cook models to .pemesh, Hierarchy & Properties to "
             "inspect nodes, and Play / Escape to test the scene."},
            {"Launcher Manual",
             "launcher.md",
             "Selecting projects, graphics APIs (Vulkan / DX12), and launching targets.",
             "PhasmaLauncher picks the active project manifest (phasma_project.json), graphics API, and target "
             "executable (Editor, Player, Animator, or samples)."},
            {"Scripting Manual",
             "scripting.md",
             "Lua hooks (init, update, on_collision), per-node isolation, and bindings.",
             "Attach .lua scripts via Component_Script. Each node runs in an isolated sol::environment with self, "
             "transform, mesh, and camera injected every frame."},
            {"Cook Manual",
             "cook.md",
             "PhasmaCook CLI for converting source 3D models into GPU-ready .pemesh files.",
             "PhasmaCook converts glTF/FBX/OBJ assets and embedded textures into .pemesh binaries under Assets/Models "
             "so runtime players stay Assimp-free."},
            {"Player Manual",
             "player.md",
             "Running standalone exported builds with PhasmaPlayer.",
             "PhasmaPlayer loads the packaged startup scene and assets from its working directory without editor UI "
             "or editor-only scripts."},
            {"Animator Manual",
             "animator.md",
             "Inspecting and editing skeletal rigs and animation clips.",
             "PhasmaAnimator previews skinned .pemesh models, inspects bone hierarchies, and saves updated clips back "
             "to disk."},
            {"Profiler Manual",
             "profiler.md",
             "Reading CPU scopes, GPU pass timings, and render-target previews.",
             "Open Window > Profiler to inspect per-pass GPU timings, frame budgets, and live render-target "
             "thumbnails."},
        };

        struct ManualPathCache
        {
            bool resolved = false;
            std::filesystem::path paths[std::size(kManuals)];
        };
        static ManualPathCache s_manualCache;

        auto refreshManualPaths = [&]()
        {
            s_manualCache.resolved = true;
            for (auto &p : s_manualCache.paths)
                p.clear();

#if !defined(PE_WEB)
            std::filesystem::path searchDir = PathFromUtf8(Path::Executable);
            std::error_code ec;
            for (int depth = 0; depth < 6 && !searchDir.empty(); ++depth)
            {
                const std::filesystem::path manualDir = searchDir / "docs" / "manual";
                if (std::filesystem::is_directory(manualDir, ec))
                {
                    for (size_t i = 0; i < std::size(kManuals); ++i)
                    {
                        const std::filesystem::path candidate = manualDir / kManuals[i].fileName;
                        if (std::filesystem::is_regular_file(candidate, ec))
                            s_manualCache.paths[i] = candidate;
                    }
                    break;
                }

                const std::filesystem::path parent = searchDir.parent_path();
                if (parent == searchDir)
                    break;

                searchDir = parent;
            }
#endif
        };

        if (!s_manualCache.resolved)
            refreshManualPaths();

        ImGui::SetNextWindowSize(ImVec2(580.0f, 460.0f), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Editor Help", &m_showEditorHelp, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking))
        {
            if (ImGui::BeginTabBar("##EditorHelpTabs"))
            {
                if (ImGui::BeginTabItem("Getting Started"))
                {
                    ImGui::Spacing();
                    ImGui::TextWrapped("1. Start a fresh scene or load an existing .pescene.");
                    if (ImGui::Button("New Scene"))
                        NewScene();
                    ImGui::SameLine();
                    if (ImGui::Button("Open Assets"))
                    {
                        if (auto *fb = GetWidget<FileBrowser>())
                        {
                            *fb->GetOpen() = true;
                            ImGui::SetWindowFocus(fb->GetName().c_str());
                        }
                    }

                    ImGui::Spacing();
#if !defined(PE_WEB)
                    ImGui::TextWrapped(
                        "2. Import source models (glTF, FBX, OBJ) into cooked .pemesh files under Assets/Models, "
                        "or drag and drop models directly into the Viewport.");
                    if (ImGui::Button("Import Model"))
                    {
                        if (!GUIState::s_modelLoading.load())
                        {
                            if (auto *fs = GetWidget<FileSelector>())
                            {
                                std::vector<std::string> exts;
                                for (const char *ext : FileBrowser::s_modelExtensionsVec)
                                    exts.push_back(ext);
                                fs->OpenMultiSelection([this](const std::vector<std::string> &paths)
                                                       { ImportModelsAsync(paths); }, exts);
                            }
                        }
                    }
#else
                    ImGui::TextWrapped("2. Add a cooked .pemesh model to the scene and inspect it in Properties.");
                    if (ImGui::Button("Add Model to Scene"))
                        InvokeEditorAction("file.load_model", "{}");
#endif

                    ImGui::Spacing();
                    ImGui::TextWrapped("3. Configure project, scene, and editor preferences.");
                    if (ImGui::Button("Open Settings"))
                    {
                        if (auto *settingsBrowser = GetWidget<SettingsBrowser>())
                            settingsBrowser->OpenTo("");
                    }

                    ImGui::Spacing();
                    ImGui::TextWrapped(
                        "4. Press Play to test your scene (Escape stops Play and restores the scene), then package "
                        "your game for distribution.");
                    if (ImGui::Button("Build Game"))
                    {
                        if (auto *dialog = GetWidget<BuildGameDialog>())
                            dialog->Open();
                    }

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::Spacing();
                    ImGui::TextDisabled("Optional offline diagnostics:");
                    if (ImGui::SmallButton("Open Ask Phasma (Offline Diagnostics)"))
                    {
                        if (auto *ask = GetWidget<AskPhasma>())
                            ask->Open();
                    }

                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("Keyboard Shortcuts"))
                {
                    ImGui::Spacing();
                    constexpr ImGuiTableFlags tableFlags =
                        ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp;
                    if (ImGui::BeginTable("##EditorShortcutsTable", 2, tableFlags))
                    {
                        ImGui::TableSetupColumn("Shortcut", ImGuiTableColumnFlags_WidthFixed, 165.0f);
                        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch);
                        ImGui::TableHeadersRow();

                        struct ShortcutRow
                        {
                            const char *keys;
                            const char *action;
                        };
                        static constexpr ShortcutRow kShortcuts[] = {
                            {"Ctrl+P", "Universal Search / Command Palette"},
                            {"Ctrl+S", "Save Scene (or active Script / Shader Editor)"},
                            {"Ctrl+Z", "Undo"},
                            {"Ctrl+Y / Ctrl+Shift+Z", "Redo"},
                            {"Delete", "Delete Selected Node, Emitter, or Asset"},
                            {"F2", "Rename Selected Asset (File Browser)"},
                            {"Ctrl+C / Ctrl+V", "Copy / Paste Asset (File Browser)"},
                            {"Ctrl+Shift+L", "Reset Current Layout"},
                            {"Ctrl+Shift+M", "Switch Normal / Agent Mode"},
                            {"Escape", "Stop Play Mode / Close Popup or Settings"},
                        };

                        for (const ShortcutRow &row : kShortcuts)
                        {
                            ImGui::TableNextRow();
                            ImGui::TableSetColumnIndex(0);
                            ImGui::TextUnformatted(row.keys);
                            ImGui::TableSetColumnIndex(1);
                            ImGui::TextUnformatted(row.action);
                        }

                        ImGui::EndTable();
                    }

                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("Manuals"))
                {
                    ImGui::Spacing();
                    if (ImGui::SmallButton("Refresh Local Manuals"))
                        refreshManualPaths();
                    ImGui::Separator();

                    for (size_t i = 0; i < std::size(kManuals); ++i)
                    {
                        const ManualEntry &entry = kManuals[i];
                        const std::filesystem::path &resolved = s_manualCache.paths[i];

                        ImGui::PushID(static_cast<int>(i));
                        ImGui::TextUnformatted(entry.title);
                        ImGui::SameLine();
                        ImGui::TextDisabled("(docs/manual/%s)", entry.fileName);

                        ImGui::TextWrapped("%s", entry.summary);

#if !defined(PE_WEB)
                        if (!resolved.empty())
                        {
                            if (ImGui::SmallButton("Open"))
                                GUIState::OpenExternalPath(PathUtf8(resolved));
                            ui::ItemTooltip("Open this local manual file in your default viewer.");
                        }
                        else
                        {
                            ImGui::TextColored(ui::StatusColor(ui::StatusTone::Warning),
                                               "Local manual file not found beside binary.");
                            ImGui::TextWrapped("Offline summary: %s", entry.offlineFallback);
                        }
#else
                        ImGui::TextDisabled("Offline summary: %s", entry.offlineFallback);
#endif
                        ImGui::Separator();
                        ImGui::PopID();
                    }

                    ImGui::EndTabItem();
                }

                ImGui::EndTabBar();
            }
        }
        ImGui::End();
    }

    void GUI::Menu()
    {
        if (s_agentMode)
        {
            AgentMenu();
            return;
        }

        if (ImGui::BeginMainMenuBar())
        {
            const bool fileMenuOpen = ImGui::BeginMenu("File");
            ui::ItemTooltip("Scene loading, saving, import, and exit commands.");
            if (fileMenuOpen)
            {
#if !defined(PE_WEB)
                ShowImportModelMenuItem();
#endif
                ShowLoadModelMenuItem();
                if (ImGui::MenuItem("New Scene"))
                    NewScene();
                ui::ItemTooltip("Create a new empty scene.");
                ShowLoadSceneMenuItem();
                ShowSaveSceneMenuItem();
                if (ImGui::MenuItem("Save Scene As..."))
                    ShowSaveSceneMenuItem_Action();
                ui::ItemTooltip("Save the current scene to a new .pescene path.");
                if (ImGui::MenuItem("Build Game..."))
                {
                    if (auto *dialog = GetWidget<BuildGameDialog>())
                        dialog->Open();
                }
                ui::ItemTooltip("Package the project into a standalone playable build.");
#if defined(PE_WEB)
                ShowExportSceneMenuItem();
#endif

                ImGui::Separator();
                ShowExitMenuItem();
                ImGui::EndMenu();
            }

            const bool editMenuOpen = ImGui::BeginMenu("Edit");
            ui::ItemTooltip("Undo and redo scene edits.");
            if (editMenuOpen)
            {
                auto &undoRedo = UndoRedo::Instance();
                const std::string undoLabel = undoRedo.CanUndo() ? "Undo " + undoRedo.GetUndoStack().back().label + "###Undo" : "Undo###Undo";
                const std::string redoLabel = undoRedo.CanRedo() ? "Redo " + undoRedo.GetRedoStack().back().label + "###Redo" : "Redo###Redo";
                if (ImGui::MenuItem(undoLabel.c_str(), "Ctrl+Z", false, undoRedo.CanUndo()))
                {
                    RendererSystem *rs = GetGlobalSystem<RendererSystem>();
                    if (rs)
                        undoRedo.Undo(rs->GetScene());
                }
                ui::ItemTooltip("Undo the most recent scene edit.", ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled);
                if (ImGui::MenuItem(redoLabel.c_str(), "Ctrl+Y", false, undoRedo.CanRedo()))
                {
                    RendererSystem *rs = GetGlobalSystem<RendererSystem>();
                    if (rs)
                        undoRedo.Redo(rs->GetScene());
                }
                ui::ItemTooltip("Redo the most recently undone scene edit.", ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled);
                ImGui::Separator();
                if (ImGui::MenuItem("Command Palette", "Ctrl+P"))
                {
                    if (auto *palette = GetWidget<CommandPalette>())
                        palette->Open();
                }
                ui::ItemTooltip("Search and run any editor action.");
                if (ImGui::MenuItem("Settings"))
                {
                    if (auto *settingsBrowser = GetWidget<SettingsBrowser>())
                        settingsBrowser->OpenTo("");
                }
                ui::ItemTooltip("Open unified Editor, Project, Scene, and Developer settings.");
                ImGui::EndMenu();
            }

#if !defined(PE_WEB)
            const bool connectionMenuOpen = ImGui::BeginMenu("Connection");
            ui::ItemTooltip("Editor service and indexing commands.");
            if (connectionMenuOpen)
            {
                const bool mcpRunning = IsMcpServerRunning();
                if (ImGui::MenuItem("MCP Server", nullptr, mcpRunning))
                    SetMcpServerEnabled(!mcpRunning);
                ui::ItemTooltip("Toggle the editor MCP server.");
                if (ImGui::MenuItem("Index Codebase"))
                    StartCodebaseIndexing();
                ui::ItemTooltip("Start or refresh the editor codebase index.");
                ImGui::EndMenu();
            }
#endif

            const bool windowMenuOpen = ImGui::BeginMenu("Window");
            ui::ItemTooltip("Show, hide, and configure editor windows.");
            if (windowMenuOpen)
            {
                for (auto &widget : m_menuWindowWidgets)
                {
                    ImGui::MenuItem(widget->GetName().c_str(), nullptr, widget->GetOpen());
                    ui::ItemTooltip("Show or hide this editor panel.");
                }

                const bool viewportMenuOpen = ImGui::BeginMenu("Viewport");
                ui::ItemTooltip("Configure viewport visibility and aspect behavior.");
                if (viewportMenuOpen)
                {
                    auto &gSettings = Settings::Get<SceneSettings>();
                    if (auto *sv = GetWidget<SceneView>())
                    {
                        ImGui::MenuItem("Enabled", nullptr, sv->GetOpen());
                        ui::ItemTooltip("Show or hide the docked viewport.");
                    }

                    if (ImGui::MenuItem("Floating", nullptr, &GUIState::s_sceneViewFloating))
                    {
                        if (GUIState::s_sceneViewFloating)
                        {
                            // Reset when becoming floating
                            GUIState::s_sceneViewFloating = true;
                        }
                        else
                        {
                            GUIState::s_sceneViewRedockQueued = true;
                        }
                    }
                    ui::ItemTooltip("Move the viewport into its own floating window.");
                    if (ImGui::MenuItem("Redock", nullptr, false, GUIState::s_sceneViewFloating))
                    {
                        GUIState::s_sceneViewFloating = false;
                        GUIState::s_sceneViewRedockQueued = true;
                    }
                    ui::ItemTooltip("Return the floating viewport to the docked layout.", ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled);
                    const bool aspectMenuOpen = ImGui::BeginMenu("Aspect Ratio");
                    ui::ItemTooltip("Constrain the viewport render image to a fixed aspect ratio.");
                    if (aspectMenuOpen)
                    {
                        for (SceneViewAspectMode mode : {SceneViewAspectMode::Free,
                                                         SceneViewAspectMode::Landscape16x9,
                                                         SceneViewAspectMode::Portrait9x16,
                                                         SceneViewAspectMode::Landscape19_5x9,
                                                         SceneViewAspectMode::Portrait9x19_5,
                                                         SceneViewAspectMode::Square1x1})
                        {
                            if (ImGui::MenuItem(SceneViewAspectLabel(mode),
                                                nullptr,
                                                gSettings.scene_view_aspect_mode == mode))
                            {
                                SetSceneViewAspectMode(mode);
                            }
                            ui::ItemTooltip("Use this viewport aspect ratio.");
                        }
                        ImGui::EndMenu();
                    }
                    ImGui::EndMenu();
                }
                ImGui::EndMenu();
            }

            const bool gizmosMenuOpen = ImGui::BeginMenu("Gizmos");
            ui::ItemTooltip("Toggle viewport helper gizmos.");
            if (gizmosMenuOpen)
            {
                auto &gSettings = Settings::Get<SceneSettings>();
                ImGui::MenuItem("Transform", nullptr, &GUIState::s_useTransformGizmo);
                ui::ItemTooltip("Show the transform gizmo for selected nodes.");
                ImGui::MenuItem("Lights", nullptr, &GUIState::s_useLightGizmos);
                ui::ItemTooltip("Show editor light gizmos in the viewport.");
                ImGui::MenuItem("Cameras", nullptr, &GUIState::s_useCameraGizmos);
                ui::ItemTooltip("Show editor camera gizmos in the viewport.");
                ImGui::MenuItem("Colliders", nullptr, &GUIState::s_useColliderGizmos);
                ui::ItemTooltip("Outline every physics collider (the selected object's always shows): green solid, cyan trigger.");
                ImGui::MenuItem("NavMesh", nullptr, &GUIState::s_useNavMeshGizmos);
                ui::ItemTooltip("Outline the baked navigation mesh (Scene Settings > Navigation > Bake) in blue.");
                ImGui::MenuItem("Nav Agents", nullptr, &gSettings.draw_nav_agents);
                ui::ItemTooltip("While playing, each navigation agent and swarm member as a pink ring of its radius "
                                "with a line along its velocity.");
                ImGui::MenuItem("2D Colliders", nullptr, &GUIState::s_usePhysics2DGizmos);
                ui::ItemTooltip("Outline every 2D physics shape in the XY plane: green dynamic, grey static or "
                                "kinematic, cyan sensor.");
                ImGui::MenuItem("Audio Sources", nullptr, &GUIState::s_useAudioGizmos);
                ui::ItemTooltip("Show audio source icons; the selected spatial source shows its min and max "
                                "distance.");
                ImGui::MenuItem("Particle Emitters", nullptr, &GUIState::s_useEmitterGizmos);
                ui::ItemTooltip("Show particle emitter icons; the selected emitter shows its spawn radius and "
                                "base velocity.");
                ImGui::MenuItem("Orientation", nullptr, &GUIState::s_useOrientationGizmo);
                ui::ItemTooltip("Show the viewport orientation gizmo.");
                ImGui::MenuItem("Grid", nullptr, &gSettings.draw_grid);
                ui::ItemTooltip("Show or hide the editor grid.");
#if !defined(PE_WEB) // the web traces no probes
                ImGui::MenuItem("GI Probes", nullptr, &gSettings.draw_gi_probes);
                ui::ItemTooltip("Global illumination world probes as spheres lit by their own light, hidden behind "
                                "geometry. Needs Global Illumination on.");
                ImGui::MenuItem("GI Probe Grid", nullptr, &GUIState::s_useProbeGridGizmos);
                ui::ItemTooltip("Every world probe as a dot, seen through geometry, and each cascade's bounds; "
                                "one colour per cascade.");
                ImGui::MenuItem("Screen Probes", nullptr, &gSettings.draw_screen_probes);
                ui::ItemTooltip("Screen probes (one per 16 px tile) as small spheres lit by their own light. Needs "
                                "Global Illumination on, raster or hybrid rendering.");
#endif
                ImGui::EndMenu();
            }

            const bool renderMenuOpen = ImGui::BeginMenu("Render");
            ui::ItemTooltip("Global rendering toggles.");
            if (renderMenuOpen)
            {
                auto &gSettings = Settings::Get<SceneSettings>();
                ImGui::MenuItem("Mesh LOD", nullptr, &gSettings.lod_enabled);
                ui::ItemTooltip("Master switch for discrete mesh level-of-detail. Per-mesh LOD settings live "
                                "in the Mesh Component; the distance/levels live in Scene Settings.");
                ImGui::EndMenu();
            }

            const bool layoutMenuOpen = ImGui::BeginMenu("Layout");
            ui::ItemTooltip("Adjust editor appearance, scale, and layout.");
            if (layoutMenuOpen)
            {
                const bool styleMenuOpen = ImGui::BeginMenu("Style");
                ui::ItemTooltip("Choose the editor color theme.");
                if (styleMenuOpen)
                {
                    bool isClassic = GUIState::s_guiStyle == GUIStyle::Classic;
                    bool isModern = GUIState::s_guiStyle == GUIStyle::Modern;
                    bool isDark = GUIState::s_guiStyle == GUIStyle::Dark;
                    bool isLight = GUIState::s_guiStyle == GUIStyle::Light;
                    bool isUnity = GUIState::s_guiStyle == GUIStyle::Unity;
                    bool isUnreal = GUIState::s_guiStyle == GUIStyle::Unreal;

                    std::string styleError;
                    if (ImGui::MenuItem("Classic", nullptr, isClassic))
                        ApplyEditorStyle("classic", styleError);
                    ui::ItemTooltip("Use the classic editor color theme.");
                    if (ImGui::MenuItem("Dark", nullptr, isDark))
                        ApplyEditorStyle("dark", styleError);
                    ui::ItemTooltip("Use the dark editor color theme.");
                    if (ImGui::MenuItem("Light", nullptr, isLight))
                        ApplyEditorStyle("light", styleError);
                    ui::ItemTooltip("Use the light editor color theme.");
                    if (ImGui::MenuItem("Modern", nullptr, isModern))
                        ApplyEditorStyle("modern", styleError);
                    ui::ItemTooltip("Use the modern editor color theme.");
                    if (ImGui::MenuItem("Unity", nullptr, isUnity))
                        ApplyEditorStyle("unity", styleError);
                    ui::ItemTooltip("Use the Unity-inspired editor theme.");
                    if (ImGui::MenuItem("Unreal", nullptr, isUnreal))
                        ApplyEditorStyle("unreal", styleError);
                    ui::ItemTooltip("Use the Unreal-inspired editor theme.");
                    ImGui::EndMenu();
                }
                const bool fontSizeMenuOpen = ImGui::BeginMenu("Font Size");
                ui::ItemTooltip("Choose the global editor font scale.");
                if (fontSizeMenuOpen)
                {
                    ImGuiIO &io = ImGui::GetIO();
                    float scale = io.FontGlobalScale;

                    if (ImGui::MenuItem("Small", nullptr, scale < 0.95f))
                        SetEditorFontScale(0.85f);
                    ui::ItemTooltip("Use a compact editor font scale.");
                    if (ImGui::MenuItem("Medium", nullptr, scale >= 0.95f && scale < 1.15f))
                        SetEditorFontScale(1.0f);
                    ui::ItemTooltip("Use the default editor font scale.");
                    if (ImGui::MenuItem("Large", nullptr, scale >= 1.15f && scale < 1.35f))
                        SetEditorFontScale(1.25f);
                    ui::ItemTooltip("Use a larger editor font scale.");
                    if (ImGui::MenuItem("Extra Large", nullptr, scale >= 1.35f))
                        SetEditorFontScale(1.5f);
                    ui::ItemTooltip("Use the largest editor font scale.");
                    ImGui::EndMenu();
                }
                const bool modeMenuOpen = ImGui::BeginMenu("Mode");
                ui::ItemTooltip("Switch between the full editor and the agent layout.");
                if (modeMenuOpen)
                {
                    ImGui::MenuItem("Normal", nullptr, true);
                    if (ImGui::MenuItem("Agent", "Ctrl+Shift+M", false))
                        SetEditorMode(true);
                    ui::ItemTooltip("Viewport and console only, with a three-menu bar. "
                                    "Each mode keeps its own layout.");
                    ImGui::EndMenu();
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Reset to Default Layout", "Ctrl+Shift+L"))
                    m_requestDockReset = true;
                ui::ItemTooltip("Reset all editor panels to the default dock layout.");
                ImGui::EndMenu();
            }

            if (ImGui::BeginMenu("Tools"))
            {
                if (ImGui::MenuItem("Ask Phasma (Offline)..."))
                {
                    if (auto *ask = GetWidget<AskPhasma>())
                        ask->Open();
                }
                ui::ItemTooltip("Open the optional offline assistant for grounded diagnostics and previewed edits.");
                ImGui::Separator();
#if !defined(PE_WEB)
                if (ImGui::MenuItem("Reload Module"))
                    EventSystem::PushEvent(EventType::ReloadModule);
                ui::ItemTooltip("Reload the hot-reload editor module.");
#endif
                ShowRunScriptTestsMenu();
                ImGui::Separator();
                ImGui::MenuItem("Dear ImGui Demo", nullptr, &m_show_demo_window);
                ui::ItemTooltip("Show the Dear ImGui demo window.");
                ImGui::EndMenu();
            }

            if (ImGui::BeginMenu("Help"))
            {
                if (ImGui::MenuItem("Editor Help, Shortcuts & Manuals"))
                    m_showEditorHelp = true;
                ImGui::EndMenu();
            }
            ImGui::EndMainMenuBar();
        }
    }

    void GUI::StartCodebaseIndexing()
    {
        StartCodebaseIndexing(false);
    }

    void GUI::StartCodebaseIndexing(bool fullRebuild)
    {
        const auto &indexingConfig = m_codebase.GetIndexingConfig();
        const auto &dirs = indexingConfig.directories;
        if (dirs.empty())
        {
            PE_WARN("[Agent] No indexing directories configured");
            return;
        }
        if (m_isIndexing.load())
        {
            PE_WARN("[Agent] Codebase indexing already running");
            return;
        }

        m_codebase.EnsureStores();
        auto codebaseBM25 = m_codebase.GetCodebaseBM25Shared();

        if (m_indexThread.joinable())
            m_indexThread.join();

        m_codebase.SetIndexing(true);
        m_isIndexing.store(true);
        m_indexCancel.store(false);
        m_indexProgress.store(0);
        m_indexTotal.store(0);
        {
            std::lock_guard lock(m_indexMutex);
            m_indexCurrentFile.clear();
        }

        if (fullRebuild)
            codebaseBM25->Clear();

        auto includeFiles = indexingConfig.include_files;
        auto skipDirs = indexingConfig.skip_directories;
        auto skipFiles = indexingConfig.skip_files;
        auto skipExts = indexingConfig.skip_extensions;
        auto skipRegex = indexingConfig.skip_regex;

        m_indexThread = std::thread([this, codebaseBM25, dirs, includeFiles, skipDirs, skipFiles, skipExts, skipRegex]()
                                    {
            pmcp::IndexerConfig config;
            config.directories = dirs;
            config.include_files = includeFiles;
            config.skip_directories = skipDirs;
            config.skip_files = skipFiles;
            if (!skipExts.empty())
                config.skip_extensions = skipExts;
            config.skip_regex = skipRegex;

            PE_INFO("[Agent] Indexing started (%d directories)", static_cast<int>(config.directories.size()));

            auto pIndexer = std::make_unique<pmcp::CodebaseIndexer>(codebaseBM25.get(),
                [this](int done, int total, const std::string &file)
                {
                    m_indexProgress.store(done);
                    m_indexTotal.store(total);
                    {
                        std::lock_guard lock(m_indexMutex);
                        m_indexCurrentFile = file;
                    }
                    if (done % 50 == 0 || done == total)
                        PE_INFO("[Agent] %d/%d  %s", done, total, file.c_str());
                });

            {
                std::lock_guard lock(m_indexMutex);
                m_indexerPtr = pIndexer.get();
            }

            int chunks = pIndexer->Index(config);

            {
                std::lock_guard lock(m_indexMutex);
                m_indexerPtr = nullptr;
            }

            PE_INFO("[Agent] Indexing %s: %d chunks", m_indexCancel.load() ? "cancelled" : "finished", chunks);
            m_codebase.SetIndexing(false);
            m_isIndexing.store(false); });
    }

    void GUI::CancelCodebaseIndexing()
    {
        m_indexCancel.store(true);
        std::lock_guard lock(m_indexMutex);
        if (m_indexerPtr)
            static_cast<pmcp::CodebaseIndexer *>(m_indexerPtr)->Cancel();
    }

    bool GUI::HasCodebaseIndex() const
    {
        auto bm25 = m_codebase.GetCodebaseBM25Shared();
        return bm25 && bm25->Size() > 0;
    }

    size_t GUI::GetCodebaseEntryCount() const
    {
        auto bm25 = m_codebase.GetCodebaseBM25Shared();
        return bm25 ? bm25->Size() : 0;
    }

    void GUI::Init()
    {
        if (!GUIBackend::IsSupported())
            return;

        Path::Init();

        // A fresh context per module load: a context handed across a reload keeps ImGui-internal function
        // pointers (settings handlers, platform callbacks) into the unloaded DLL. imgui.ini + the UI snapshot
        // carry the layout instead.
        ImGui::CreateContext();

        ImGuiIO &io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.ConfigFlags |= ImGuiConfigFlags_IsSRGB;
        GUIBackend::ConfigureIO();

        ImGui::StyleColorsClassic();

        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        m_attachment->image = renderer->GetDisplayRT();
        m_attachment->loadOp = PE_LOAD_OP_LOAD;
        GUIBackend::Init(m_attachment.get());

        // Load ALL fonts upfront for dynamic style switching.
        static const ImWchar icon_ranges[] = {0xf000, 0xf8ff, 0}; // FontAwesome range
        std::string iconFontPath = Path::EditorAssets + "Fonts/fa-solid-900.ttf";
        std::string interFontPath = Path::EditorAssets + "Fonts/Inter-Regular.ttf";
        std::string robotoFontPath = Path::EditorAssets + "Fonts/Roboto-Regular.ttf";
        // std::string sourceSansFontPath = Path::EditorAssets + "Fonts/SourceSans3-Regular.ttf";
        std::string openSansFontPath = Path::EditorAssets + "Fonts/OpenSans-Regular.ttf";
        // std::string latoFontPath = Path::EditorAssets + "Fonts/Lato-Regular.ttf";
        float fontSize = 15.0f;

        // Symbol glyph ranges for fallback font (DejaVu Sans covers these)
        static const ImWchar symbolRanges[] = {
            0x2000,
            0x206F, // General Punctuation (' ' " " … – — etc.)
            0x2190,
            0x21FF, // Arrows
            0x2200,
            0x22FF, // Mathematical Operators
            0x2500,
            0x257F, // Box Drawing
            0x2580,
            0x259F, // Block Elements
            0x25A0,
            0x25FF, // Geometric Shapes
            0x2600,
            0x26FF, // Miscellaneous Symbols
            0x2700,
            0x27BF, // Dingbats
            0,
        };
        std::string fallbackFontPath = Path::EditorAssets + "Fonts/DejaVuSans.ttf";

        // Helper lambda to merge icon font + symbol fallback into the current base font
        auto addMergedFonts = [&]()
        {
            if (std::filesystem::exists(iconFontPath))
            {
                ImFontConfig config;
                config.MergeMode = true;
                config.PixelSnapH = true;
                config.GlyphMinAdvanceX = fontSize;
                io.Fonts->AddFontFromFileTTF(iconFontPath.c_str(), fontSize, &config, icon_ranges);
            }
            if (std::filesystem::exists(fallbackFontPath))
            {
                ImFontConfig config;
                config.MergeMode = true;
                io.Fonts->AddFontFromFileTTF(fallbackFontPath.c_str(), fontSize, &config, symbolRanges);
            }
        };

        // 1. Classic (Default ImGui)
        GUIState::s_fontClassic = io.Fonts->AddFontDefault();
        addMergedFonts();

        // 2. Unity (Inter)
        if (std::filesystem::exists(interFontPath))
        {
            GUIState::s_fontUnity = io.Fonts->AddFontFromFileTTF(interFontPath.c_str(), fontSize);
            addMergedFonts();
        }
        else
            GUIState::s_fontUnity = GUIState::s_fontClassic;

        // 3. Unreal (Roboto)
        if (std::filesystem::exists(robotoFontPath))
        {
            GUIState::s_fontUnreal = io.Fonts->AddFontFromFileTTF(robotoFontPath.c_str(), fontSize);
            addMergedFonts();
        }
        else
            GUIState::s_fontUnreal = GUIState::s_fontClassic;

        // 4, 5, 6. Modern, Dark, Light (OpenSans)
        if (std::filesystem::exists(openSansFontPath))
        {
            GUIState::s_fontLight = io.Fonts->AddFontFromFileTTF(openSansFontPath.c_str(), fontSize + 2);
            addMergedFonts();
        }
        else
        {
            GUIState::s_fontLight = GUIState::s_fontClassic;
        }
        GUIState::s_fontDark = GUIState::s_fontLight;
        GUIState::s_fontModern = GUIState::s_fontLight;

        GUIBackend::CreateFontsTexture();

        ApplyPersistedEditorLayoutSettings();
        m_iniFilePath = LayoutIniPath();
        m_hasIniFile = std::filesystem::exists(m_iniFilePath);

        auto AddGpuTimerInfo = [this](const std::any &data)
        {
            try
            {
                const auto &commandTimerInfos = std::any_cast<const std::vector<GpuTimerSample> &>(data);
                if (commandTimerInfos.empty())
                    return;

                std::lock_guard<std::mutex> lock(m_timerMutex);
                m_gpuTimerInfos.insert(m_gpuTimerInfos.end(), commandTimerInfos.begin(), commandTimerInfos.end());
            }
            catch (const std::bad_any_cast &ex)
            {
                PE_ERROR(std::string("Bad any cast in GUI::Init()::AddGpuTimerInfo: " + std::string(ex.what())).c_str());
                (void)ex;
            }
        };

        m_afterCommandWaitToken = EventSystem::RegisterCallbackWithToken(EventType::AfterCommandWait, std::move(AddGpuTimerInfo));

        InitAgentServices();

        auto properties = std::make_shared<Properties>();
        auto prefabViewer = std::make_shared<PrefabViewer>();
        auto profiler = std::make_shared<ProfilerWidget>();
        auto sceneView = std::make_shared<SceneView>();
        auto loading = std::make_shared<Loading>();
        auto fileBrowser = std::make_shared<FileBrowser>();
        auto fileSelector = std::make_shared<FileSelector>(); // Separate instance for popups
        auto hierarchy = std::make_shared<Hierarchy>();
        auto particles = std::make_shared<Particles>();
        auto cameraWidget = std::make_shared<CameraWidget>();
        auto console = std::make_shared<Console>();
        auto transformWidget = std::make_shared<TransformWidget>();
        auto meshWidget = std::make_shared<MeshWidget>();
        auto lightWidget = std::make_shared<LightWidget>();
        auto scriptEditor = std::make_shared<ScriptEditor>();
        auto shaderEditor = std::make_shared<ShaderEditor>();
        auto spriteEditor = std::make_shared<SpriteEditor>();
        auto mapPainter = std::make_shared<MapPainter>();
        auto terrainBrush = std::make_shared<TerrainBrush>();
        auto runtimeUiPalette = std::make_shared<RuntimeUiPalette>();
        auto sceneScripts = std::make_shared<SceneScripts>();
        auto commandPalette = std::make_shared<CommandPalette>();
        auto settingsBrowser = std::make_shared<SettingsBrowser>();
        auto buildGameDialog = std::make_shared<BuildGameDialog>();
        auto askPhasma = std::make_shared<AskPhasma>();
#ifdef PE_PHYSICS
        auto physicsWidget = std::make_shared<PhysicsWidget>();
#endif
#ifdef PE_PHYSICS2D
        auto physics2DWidget = std::make_shared<Physics2DWidget>();
#endif
#ifdef PE_AUDIO
        auto audioWidget = std::make_shared<AudioWidget>();
#endif
        // Console added early to potentially influence tab ordering (Leftmost)
        m_widgets = {
            console,
            properties,
            prefabViewer,
            profiler,
            sceneView,
            loading,
            fileBrowser,
            fileSelector,
            hierarchy,
            particles,
            cameraWidget,
            transformWidget,
            meshWidget,
            lightWidget,
            scriptEditor,
            shaderEditor,
            spriteEditor,
            mapPainter,
            terrainBrush,
            runtimeUiPalette,
            sceneScripts,
            commandPalette,
            settingsBrowser,
            buildGameDialog,
            askPhasma,
#ifdef PE_PHYSICS
            physicsWidget,
#endif
#ifdef PE_PHYSICS2D
            physics2DWidget,
#endif
#ifdef PE_AUDIO
            audioWidget,
#endif
        };

        // Initialize Core Logging and attach Console
        Log::Attach([console](const std::string &msg, LogType type)
                    { console->AddLog(type, "%s", msg.c_str()); });

        // Populate Menu Vectors
        m_menuWindowWidgets = {console,
                               profiler,
                               properties,
                               prefabViewer,
                               fileBrowser,
                               hierarchy,
                               particles,
                               scriptEditor,
                               shaderEditor,
                               spriteEditor,
                               mapPainter,
                               terrainBrush,
                               runtimeUiPalette,
                               sceneScripts,
                               settingsBrowser};
        for (auto &widget : m_widgets)
            widget->Init(this);

        RHII.GetMainQueue()->WaitIdle();
        m_initialized = true;
    }

    void GUI::InitAgentServices()
    {
        if (m_editorToolRuntime && m_editorMcp)
            return;

        m_editorToolRuntime = std::make_unique<EditorToolRuntime>(
            [this](std::function<void()> fn)
            {
                QueueMainThreadAction(std::move(fn));
            },
            RHII.GetWindow());

#if defined(PE_WEB)
        // A browser page cannot listen on a socket, so the web editor has no MCP server.
        return;
#endif

        m_editorMcp = std::make_unique<EditorMcp>(m_editorToolRuntime.get(), this);
        LoadAgentConfig();
        if (m_mcpStartEnabled)
            m_editorMcp->Start();
    }

    void GUI::ApplyStartupLayout(bool restoreLastScene, const RuntimeStartupSceneSelection &startupScene)
    {
        SDL_PumpEvents();

        if (m_hasIniFile)
            ImGui::LoadIniSettingsFromDisk(m_iniFilePath.c_str());
        else
            m_requestDockReset = true;

        LoadWindowState();

        ImGui::GetIO().IniFilename = m_iniFilePath.c_str();

        if (restoreLastScene)
        {
            // Normal startup restores the last open scene. Hot-reload startup already
            // restored a live snapshot and must not overwrite it from editor_config.json.
            LoadEditorConfig(startupScene);
        }
    }

    void GUI::ExecutePass(CommandBuffer *cmd)
    {
        if (!m_initialized)
            return;

        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        Image *displayRT = renderer->GetDisplayRT();
        m_attachment->image = displayRT;

        if (RuntimeUiSystem *runtimeUi = GetActiveRuntimeUi())
            runtimeUi->Render(cmd, displayRT);

        if (!m_render || ImGui::GetDrawData()->TotalVtxCount <= 0)
            return;

        const bool canCopySceneView =
            GUIState::s_sceneViewImage && displayRT &&
            GUIState::s_sceneViewImage->GetWidth() == displayRT->GetWidth() &&
            GUIState::s_sceneViewImage->GetHeight() == displayRT->GetHeight();

        if (canCopySceneView)
        {
            cmd->CopyImage(displayRT, GUIState::s_sceneViewImage);

            ImageBarrierInfo sceneViewBarrier{};
            sceneViewBarrier.image = GUIState::s_sceneViewImage;
            sceneViewBarrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            sceneViewBarrier.stageFlags = PE_STAGE_FRAGMENT_SHADER;
            sceneViewBarrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;
            cmd->ImageBarrier(sceneViewBarrier);
        }

        // Live render targets that widgets (e.g. profiler thumbnails) sample this frame must be in
        // SHADER_READ_ONLY before the GUI pass draws them. The render graph re-transitions them next
        // frame when their producing pass runs. (displayRT is never queued here -- it is the GUI
        // pass's own color attachment, so its preview goes through the scene-view copy instead.)
        for (Image *preview : m_previewImageTransitions)
        {
            ImageBarrierInfo previewBarrier{};
            previewBarrier.image = preview;
            previewBarrier.layout = PE_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            previewBarrier.stageFlags = PE_STAGE_FRAGMENT_SHADER;
            previewBarrier.accessMask = PE_ACCESS_SHADER_SAMPLED_READ;
            cmd->ImageBarrier(previewBarrier);
        }
        m_previewImageTransitions.clear();

        cmd->BeginPass(1, m_attachment.get(), "GUI", true);
        GUIBackend::RenderDrawData(cmd);
        cmd->EndPass();
    }

    void GUI::DrawPlatformWindows()
    {
        if (!m_initialized)
            return;
        GUIBackend::RenderPlatformWindows();
    }

    void GUI::PumpMainThreadActions()
    {
        std::vector<std::function<void()>> mainThreadActions;
        {
            std::lock_guard lock(m_mainThreadActionMutex);
            mainThreadActions.swap(m_pendingMainThreadActions);
        }
        for (auto &fn : mainThreadActions)
            fn();
    }

    void GUI::Update()
    {
        // Drain the MCP/tool action queue before the render-state guard so that
        // queued tool calls (screenshot, Lua exec, mouse input) are never starved
        // when the editor window is minimised or rendering is paused.
        PumpMainThreadActions();

        if (!m_initialized)
            return;

        // Play hides the toolbar, so its exit shortcut must run before the render guard.
        if (GUIState::s_playMode && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            Stop();

        if (!GUIState::s_playMode && !m_playModeSnapshot.empty())
            Stop();
        else if (GUIState::s_playMode && !m_restoreRenderAfterPlay)
        {
            m_prePlayRender = m_render;
            m_restoreRenderAfterPlay = true;
            m_render = false;
        }
        else if (!GUIState::s_playMode && m_restoreRenderAfterPlay && m_playModeSnapshot.empty())
        {
            m_render = m_prePlayRender;
            m_restoreRenderAfterPlay = false;
        }
        if (GUIState::s_playMode)
            m_render = false;

        // Runtime UI input must not use stale Viewport coordinates when the editor GUI is hidden.
        GUIState::s_sceneViewImageRectValid = false;
        GUIState::s_sceneViewFocused = false;

        if (!m_render)
            return;

        ApplyPendingEditorMode();

        // Push the font for the current style
        ImFont *currentFont = GUIState::s_fontClassic;

        switch (GUIState::s_guiStyle)
        {
        case GUIStyle::Dark:
            currentFont = GUIState::s_fontDark;
            break;
        case GUIStyle::Light:
            currentFont = GUIState::s_fontLight;
            break;
        case GUIStyle::Modern:
            currentFont = GUIState::s_fontModern;
            break;
        case GUIStyle::Unity:
            currentFont = GUIState::s_fontUnity;
            break;
        case GUIStyle::Unreal:
            currentFont = GUIState::s_fontUnreal;
            break;
        case GUIStyle::Classic:
        default:
            currentFont = GUIState::s_fontClassic;
            break;
        }

        if (currentFont)
            ImGui::PushFont(currentFont);

        // Undo/Redo keyboard shortcuts - only when no text input is focused
        RendererSystem *undoRedoRS = GetGlobalSystem<RendererSystem>();
        auto &undoRedo = UndoRedo::Instance();
        {
            ImGuiIO &io = ImGui::GetIO();
            if (io.KeyCtrl)
            {
                if (!io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Z, false) && !io.KeyShift)
                {
                    if (undoRedoRS && undoRedo.CanUndo())
                        undoRedo.Undo(undoRedoRS->GetScene());
                }
                if (!io.WantTextInput &&
                    (ImGui::IsKeyPressed(ImGuiKey_Y, false) || (io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_Z, false))))
                {
                    if (undoRedoRS && undoRedo.CanRedo())
                        undoRedo.Redo(undoRedoRS->GetScene());
                }
                if (!io.WantTextInput && io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_L, false))
                    m_requestDockReset = true;

                if (!io.WantTextInput && io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_M, false))
                    SetEditorMode(!s_agentMode);

                if (!io.WantTextInput && !io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_P, false))
                {
                    if (auto *palette = GetWidget<CommandPalette>())
                        palette->Open();
                }

                // Ctrl+S - save scene (asks for confirmation before overwriting)
                if (!io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_S, false))
                {
                    RequestSaveScene();
                }
            }

            // Delete key - remove selected entity
            if (!io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Delete, false))
            {
                auto &selection = SelectionManager::Instance();
                if (selection.HasSelection())
                {
                    SelectionType selType = selection.GetSelectionType();
                    if (selType == SelectionType::Node || selType == SelectionType::Mesh)
                    {
                        NodeId *node = selection.GetSelectedNode();
                        if (node)
                        {
                            RendererSystem *rs = GetGlobalSystem<RendererSystem>();
                            if (rs)
                            {
                                Scene &scene = rs->GetScene();
                                uint32_t nodeFlags = scene.GetComponentFlags(node);
                                bool canDelete = true;
                                if (nodeFlags & Component_Camera)
                                {
                                    Camera *cam = scene.GetCameraForNode(node);
                                    canDelete = cam && scene.GetCameras().size() > 1;
                                }
                                if (canDelete)
                                {
                                    if (undoRedoRS)
                                        undoRedo.RecordSnapshot(undoRedoRS->GetScene(), "Deleted Node");
                                    selection.ClearSelection();
                                    scene.DeleteNode(node);
                                    EventSystem::PushEvent(EventType::NodeRemoved);
                                }
                            }
                        }
                    }
                    else if (selType == SelectionType::Emitter)
                    {
                        RendererSystem *rs = GetGlobalSystem<RendererSystem>();
                        if (rs)
                        {
                            ParticleManager *pm = rs->GetScene().GetParticleManager();
                            if (pm)
                            {
                                int idx = selection.GetSelectedEmitterIndex();
                                auto &emitters = pm->GetEmitters();
                                auto &names = pm->GetEmitterNames();
                                if (idx >= 0 && idx < static_cast<int>(emitters.size()))
                                {
                                    if (undoRedoRS)
                                        undoRedo.RecordSnapshot(undoRedoRS->GetScene(), "Deleted Emitter");
                                    emitters.erase(emitters.begin() + idx);
                                    if (idx < static_cast<int>(names.size()))
                                        names.erase(names.begin() + idx);
                                    pm->UpdateEmitterBuffer();
                                    selection.ClearSelection();
                                }
                            }
                        }
                    }
                }
            }
        }

        {
            PE_PROFILE_SCOPE("Menu & Dockspace");
            Menu();
            if (!s_agentMode)
                StatusBar();
            DrawExitPopup();
            DrawSaveBeforeLoadPopup();
            DrawSaveBeforeNewPopup();
            DrawOverwriteConfirmationPopup();
            DrawConfirmSavePopup();
            if (!s_agentMode)
                Toolbar();
            BuildDockspace();
        }

        if (GUIState::s_playMode && !m_render)
        {
            if (currentFont)
                ImGui::PopFont();
            return;
        }

        if (m_showEditorHelp && !s_agentMode)
            DrawEditorHelp();

        if (m_show_demo_window)
        {
            ApplyEditorDockedWindowClass();
            ImGui::ShowDemoWindow(&m_show_demo_window);
            CloseWidgetOnHovered("Dear ImGui Demo", m_show_demo_window);
        }

        {
            PE_PROFILE_SCOPE("Widgets");
            for (auto &widget : m_widgets)
            {
                if (!widget->IsOpen())
                    continue;

                ApplyEditorDockedWindowClass();
                widget->Update();
                CloseWidgetOnHovered(widget->GetName().c_str(), *widget->GetOpen());
            }
        }

        // On first launch the windows do not exist until the widgets have drawn.
        if (m_focusBrowserAfterReset && !s_agentMode)
            ImGui::SetWindowFocus("File Browser");
        m_focusBrowserAfterReset = false;

        // Undo/Redo auto-capture: detect state changes by comparing idle snapshots.
        // After any activity, keep capturing for a few idle frames to catch
        // async changes (e.g. ModelLoaded events processed after GUI update).
        // Gizmo drags are not ImGui items; count them so each drag is captured when it ends.
        bool anyActive = ImGui::IsAnyItemActive() || ImGuizmo::IsUsingAny();
        SelectionManager &undoSelection = SelectionManager::Instance();
        undoRedo.NoteSelection(undoSelection.HasSelection() ? undoSelection.GetSelectedNode() : nullptr);
        if (anyActive)
            m_idleFramesAfterEdit = 0;
        if (!anyActive && m_wasAnyItemActive)
            m_needIdleCapture = true; // Activity just ended, start capturing
        if (!anyActive && m_needIdleCapture && undoRedoRS)
        {
            undoRedo.CaptureIdleState(undoRedoRS->GetScene());
            m_idleFramesAfterEdit++;
            if (m_idleFramesAfterEdit >= 3)
            {
                m_needIdleCapture = false;
                m_idleFramesAfterEdit = 0;
            }
        }
        m_wasAnyItemActive = anyActive;

        if (currentFont)
            ImGui::PopFont();
    }

    std::vector<GpuTimerSample> GUI::PopGpuTimerInfos()
    {
        std::lock_guard<std::mutex> lock(m_timerMutex);
        if (m_gpuTimerInfos.empty())
            return {};

        std::vector<GpuTimerSample> timers;
        timers.swap(m_gpuTimerInfos);
        return timers;
    }

    void GUI::ToolbarActions(float available)
    {
        const float spacing = ImGui::GetStyle().ItemSpacing.x;
        const float padding = ImGui::GetStyle().FramePadding.x * 2.0f;
        const char *search = "Search  Ctrl+P";
        float width = ImGui::CalcTextSize(search).x +
                      ImGui::CalcTextSize("Settings").x +
                      ImGui::CalcTextSize("Save").x +
                      padding * 3 + spacing * 2;
#if !defined(PE_WEB)
        width += ImGui::CalcTextSize("Import").x + padding + spacing;
#endif

        const bool compact = width > available;
        if (compact)
            width = ImGui::CalcTextSize("More").x + padding;

        const float y = (kToolbarHeight - ImGui::GetFrameHeight()) * 0.5f;
        ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - width - 8.0f, y));
        auto *palette = GetWidget<CommandPalette>();
        auto *settingsBrowser = GetWidget<SettingsBrowser>();
        if (compact)
        {
            if (ImGui::Button("More"))
                ImGui::OpenPopup("##ToolbarActions");

            if (ImGui::BeginPopup("##ToolbarActions"))
            {
                if (ImGui::MenuItem("Search", "Ctrl+P") && palette)
                    palette->Open();
                if (ImGui::MenuItem("Settings") && settingsBrowser)
                    settingsBrowser->OpenTo("");
                ShowSaveSceneMenuItem();
#if !defined(PE_WEB)
                ShowImportModelMenuItem();
#endif
                if (ImGui::MenuItem("Editor Help"))
                    m_showEditorHelp = true;
                ImGui::EndPopup();
            }
            return;
        }

        if (ImGui::Button(search) && palette)
            palette->Open();
        ui::ItemTooltip("Search commands, settings, scene objects, assets, and help (Ctrl+P).");

        ImGui::SameLine();
        if (ImGui::Button("Settings") && settingsBrowser)
            settingsBrowser->OpenTo("");
        ui::ItemTooltip("Open unified Editor, Project, Scene, and Developer settings.");

        ImGui::SameLine();
        if (ImGui::Button("Save"))
            RequestSaveScene();
        ui::ItemTooltip("Save the current scene (Ctrl+S).");
#if !defined(PE_WEB)
        ImGui::SameLine();
        if (ImGui::Button("Import"))
            ImGui::OpenPopup("##Import");
        if (ImGui::BeginPopup("##Import"))
        {
            ShowImportChoices();
            ImGui::EndPopup();
        }
#endif
    }

    void GUI::Toolbar()
    {
        ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoBringToFrontOnFocus;

        ImGuiViewport *viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x, viewport->WorkPos.y));
        ImGui::SetNextWindowSize(ImVec2(viewport->WorkSize.x, kToolbarHeight));
        ImGui::SetNextWindowViewport(viewport->ID);

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::Begin("Toolbar", nullptr, windowFlags);
        ImGui::PopStyleVar();

        float buttonSize = 25.0f;
        float centerX = ImGui::GetWindowWidth() * 0.5f;
        float centerY = (kToolbarHeight - buttonSize) * 0.5f;
        float spacing = ImGui::GetStyle().ItemSpacing.x;

        ToolbarActions(centerX - buttonSize - spacing * 1.5f - 8.0f);

        // Transparent button backgrounds
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1, 1, 1, 0.1f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1, 1, 1, 0.2f));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));

        // Undo/Redo buttons (left side)
        {
            auto &ur = UndoRedo::Instance();
            RendererSystem *undoRS = GetGlobalSystem<RendererSystem>();
            ImGui::SetCursorPos(ImVec2(8.0f, centerY));

            // --- Undo button ---
            bool canUndo = ur.CanUndo();
            if (!canUndo)
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.4f, 0.4f, 0.4f, 1.0f));
            if (ImGui::Button(ICON_FA_ROTATE_LEFT, ImVec2(buttonSize, buttonSize)) && canUndo)
            {
                if (undoRS)
                    ur.Undo(undoRS->GetScene());
            }
            ui::ItemTooltip("Undo the most recent scene edit.");
            if (!canUndo)
                ImGui::PopStyleColor();

            // Undo history arrow
            ImGui::SameLine(0, 1);
            if (!canUndo)
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.4f, 0.4f, 0.4f, 1.0f));
            if (ImGui::ArrowButton("##undoArrow", ImGuiDir_Down) && canUndo)
                ImGui::OpenPopup("##UndoHistory");
            ui::ItemTooltip("Open undo history.");
            if (!canUndo)
                ImGui::PopStyleColor();

            if (ImGui::BeginPopup("##UndoHistory"))
            {
                const auto &undoStack = ur.GetUndoStack();
                if (ImGui::BeginChild("##UndoScroll", ImVec2(220, 200), false))
                {
                    size_t n = undoStack.size();
                    for (size_t i = 0; i < n; i++)
                    {
                        // index 0 = most recent (back of deque)
                        const auto &entry = undoStack[n - 1 - i];
                        bool isNext = (i == 0);
                        std::string label = std::to_string(i + 1) + ". " + entry.label;
                        if (isNext)
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.4f, 0.8f, 1.0f, 1.0f));
                        if (ImGui::Selectable(label.c_str()))
                        {
                            if (undoRS)
                                ur.UndoTo(undoRS->GetScene(), i + 1);
                            ImGui::CloseCurrentPopup();
                        }
                        ui::ItemTooltip("Undo back to this recorded scene state.");
                        if (isNext)
                            ImGui::PopStyleColor();
                    }
                }
                ImGui::EndChild();
                ImGui::EndPopup();
            }

            ImGui::SameLine();

            // --- Redo button ---
            bool canRedo = ur.CanRedo();
            if (!canRedo)
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.4f, 0.4f, 0.4f, 1.0f));
            if (ImGui::Button(ICON_FA_ROTATE_RIGHT, ImVec2(buttonSize, buttonSize)) && canRedo)
            {
                if (undoRS)
                    ur.Redo(undoRS->GetScene());
            }
            ui::ItemTooltip("Redo the most recently undone scene edit.");
            if (!canRedo)
                ImGui::PopStyleColor();

            // Redo history arrow
            ImGui::SameLine(0, 1);
            if (!canRedo)
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.4f, 0.4f, 0.4f, 1.0f));
            if (ImGui::ArrowButton("##redoArrow", ImGuiDir_Down) && canRedo)
                ImGui::OpenPopup("##RedoHistory");
            ui::ItemTooltip("Open redo history.");
            if (!canRedo)
                ImGui::PopStyleColor();

            if (ImGui::BeginPopup("##RedoHistory"))
            {
                const auto &redoStack = ur.GetRedoStack();
                if (ImGui::BeginChild("##RedoScroll", ImVec2(220, 200), false))
                {
                    size_t n = redoStack.size();
                    for (size_t i = 0; i < n; i++)
                    {
                        const auto &entry = redoStack[n - 1 - i];
                        bool isNext = (i == 0);
                        std::string label = std::to_string(i + 1) + ". " + entry.label;
                        if (isNext)
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.4f, 0.8f, 1.0f, 1.0f));
                        if (ImGui::Selectable(label.c_str()))
                        {
                            if (undoRS)
                                ur.RedoTo(undoRS->GetScene(), i + 1);
                            ImGui::CloseCurrentPopup();
                        }
                        ui::ItemTooltip("Redo forward to this recorded scene state.");
                        if (isNext)
                            ImGui::PopStyleColor();
                    }
                }
                ImGui::EndChild();
                ImGui::EndPopup();
            }
        }

        if (GUIState::s_playMode)
        {
            // Center two buttons: Offset = (2*size + spacing) / 2
            float totalWidth = 2.0f * buttonSize + spacing;
            ImGui::SetCursorPos(ImVec2(centerX - totalWidth * 0.5f, centerY));

            // Stop Button (Red icon)
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.9f, 0.2f, 0.2f, 1.0f));
            if (ImGui::Button(ICON_FA_STOP, ImVec2(buttonSize, buttonSize)))
                Stop();
            ImGui::PopStyleColor();
            ui::ItemTooltip("Stop play mode and restore the editor scene (Esc).");

            ImGui::SameLine();

            // Pause/Play Button (White icon)
            const char *pauseIcon = GUIState::s_isPaused ? ICON_FA_PLAY : ICON_FA_PAUSE;
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.9f, 0.9f, 0.9f, 1.0f));
            if (ImGui::Button(pauseIcon, ImVec2(buttonSize, buttonSize)))
            {
                GUIState::s_isPaused = !GUIState::s_isPaused;
                SetRuntimePlaySessionPaused(GUIState::s_isPaused);
            }
            ImGui::PopStyleColor();
            ui::ItemTooltip(GUIState::s_isPaused ? "Resume play mode simulation." : "Pause play mode simulation.");
        }
        else
        {
            // Center one button
            ImGui::SetCursorPos(ImVec2(centerX - buttonSize * 0.5f, centerY));

            // Play Button (Green icon)
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.2f, 0.8f, 0.2f, 1.0f));
            if (ImGui::Button(ICON_FA_PLAY, ImVec2(buttonSize, buttonSize)))
                Play();
            ImGui::PopStyleColor();
            ui::ItemTooltip("Enter play mode from the current scene. Press Esc to return to the editor.");
        }

        ImGui::PopStyleVar();    // Pop FramePadding
        ImGui::PopStyleColor(3); // Pop button colors
        ImGui::End();
    }

    void GUI::Play()
    {
        RendererSystem *rs = GetGlobalSystem<RendererSystem>();
        if (rs && !GUIState::s_playMode)
        {
            rs->WaitAllFramesCommands();
            m_playModeSnapshot = rs->GetScene().TakeSnapshot();
            // Remember which scene we entered play from (and its saved/dirty state).
            // Play may scene.load() elsewhere (a game's ESC->menu); on Stop we revert
            // geometry AND this identity so the editor doesn't end up pointed at — and
            // an accidental Ctrl+S doesn't overwrite — the wrong scene file.
            m_prePlayScenePath = rs->GetScene().GetScenePath();
            m_prePlayDirty = rs->GetScene().IsDirty();
            m_prePlayRender = m_render;
            m_restoreRenderAfterPlay = true;
            m_render = false;
            GUIState::s_isPaused = false;
            SetRuntimePlaySessionPaused(false);
            SetScriptPlayMode(true);
            StartRuntimePlaySession(rs->GetScene());
        }
    }

    void GUI::Stop()
    {
        RendererSystem *rs = GetGlobalSystem<RendererSystem>();
        if (rs)
        {
            // Scripts first, as a game's own exit (engine.set_play_mode(false)) does: whatever their teardown
            // starts (a menu's music) is then stopped with the rest of play.
            SetScriptPlayMode(false);
            StopRuntimePlaySession();
            InputState::SetRelativeMouse(false);
            if (m_restoreRenderAfterPlay)
            {
                m_render = m_prePlayRender;
                m_restoreRenderAfterPlay = false;
            }
            if (!m_playModeSnapshot.empty())
            {
                rs->WaitAllFramesCommands();
                rs->GetScene().RestoreSnapshot(m_playModeSnapshot);
                m_playModeSnapshot.clear();
                // RestoreSnapshot only reverts geometry; restore the scene identity we
                // entered play with so the title/save target points back at the right
                // file even if play mode navigated away via scene.load().
                rs->GetScene().SetScenePath(m_prePlayScenePath);
                if (m_prePlayDirty)
                    rs->GetScene().MarkDirty();
                else
                    rs->GetScene().ClearDirty();
            }
            m_prePlayScenePath.clear();
            m_prePlayDirty = false;
            ClearRuntimeAnimationState();
            UndoRedo::Instance().Clear();
        }
    }
} // namespace pe
