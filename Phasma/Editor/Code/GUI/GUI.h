#pragma once
#include "Phasma/MCP/Codebase/CodebaseContext.h"
#include "Widget.h"

struct ImGuiStyle;
struct ImGuiContext;

namespace pe
{
    constexpr float TITLEBAR_HEIGHT = 19.f;

    class CommandBuffer;
    class EditorMcp;
    class EditorToolRuntime;
    class Queue;
    class Image;
    enum class GUIStyle;
    struct RuntimeStartupSceneSelection;

    class GUI
    {
    public:
        GUI();
        ~GUI();

        void Init();
        void InitAgentServices();
        void Update();
        void PumpMainThreadActions();
        void ExecutePass(CommandBuffer *cmd);
        void *RegisterImageTexture(Image *image);
        void ReleaseImageTexture(void *&textureID);
        // Queue a live render-target to be transitioned to SHADER_READ_ONLY before the GUI pass
        // samples it (e.g. profiler render-target thumbnails). Drained in ExecutePass.
        void QueuePreviewImageTransition(Image *image);
        // Descriptor of the SHADER_READ scene-view copy of the display RT; lets previews show the
        // display target without sampling the GUI pass's own color attachment (a feedback loop).
        void *GetSceneViewPreviewTextureId() const;
        void DrawPlatformWindows();
        bool Render() const { return m_initialized && m_render; }
        bool IsInitialized() const { return m_initialized; }
        void ToggleRender() { m_render = !m_render; }
        void TriggerExitConfirmation();
        void RequestDockReset() { m_requestDockReset = true; }
        void SetEditorStyle(GUIStyle style, bool persist = true);
        void SetEditorFontScale(float scale, bool persist = true);
        void SetCompactDensity(bool compact, bool persist = true);
        void SetSceneViewAspectMode(SceneViewAspectMode mode);
        bool &ShowDemoWindowRef() { return m_show_demo_window; }
        void NotifyChange()
        {
            m_needIdleCapture = true;
            m_idleFramesAfterEdit = 0;
        }
        void QueueMainThreadAction(std::function<void()> fn);
        EditorToolRuntime *GetEditorToolRuntime() const { return m_editorToolRuntime.get(); }
        bool IsMcpServerRunning() const;
        pmcp::CodebaseIndexStatus GetCodebaseStatus() const { return m_codebase.GetStatus(); }
        std::shared_ptr<pmcp::BM25Index> GetCodebaseBM25Shared() const { return m_codebase.GetCodebaseBM25Shared(); }
        void SetMcpServerEnabled(bool enabled);
        std::string QueryEditorActions();
        std::string SetEditorWindowOpen(const std::string &windowName, const std::string &argsJson);
        std::string InvokeEditorAction(const std::string &actionId, const std::string &argsJson);
        std::string InvokeEditorActionChecked(const std::string &actionId, const std::string &argsJson);
        // Normal <-> Agent layout; applied at the start of the next Update so no window is mid-Begin.
        void SetEditorMode(bool agent);

        // Called after the window is shown to apply the correct layout
        void ApplyStartupLayout(bool restoreLastScene, const RuntimeStartupSceneSelection &startupScene);
        void LoadEditorConfig(const RuntimeStartupSceneSelection &startupScene);

        // Hot-reload UI state persistence
        std::string TakeUISnapshot() const;
        void RestoreUISnapshot(const std::string &jsonStr);

        // Thread-safe GpuTimer access
        std::vector<GpuTimerSample> PopGpuTimerInfos();

        uint32_t GetDockspaceId() const { return m_dockspaceId; }

        template <typename T>
        T *GetWidget()
        {
            for (auto &widget : m_widgets)
            {
                if (auto *p = dynamic_cast<T *>(widget.get()))
                    return p;
            }
            return nullptr;
        }

        void StartCodebaseIndexing();
        void StartCodebaseIndexing(bool fullRebuild);
        void CancelCodebaseIndexing();
        bool HasCodebaseIndex() const;
        size_t GetCodebaseEntryCount() const;
        bool IsIndexing() const { return m_isIndexing.load(); }
        int GetIndexProgress() const { return m_indexProgress.load(); }
        int GetIndexTotal() const { return m_indexTotal.load(); }
        // Leaves play mode the way the toolbar Stop button does (host teardown calls this before a reload).
        void Stop();
#if !defined(PE_WEB)
        void ImportAndPlaceModelAsync(const std::filesystem::path &srcPath);
#endif
        std::string GetIndexCurrentFile() const
        {
            std::lock_guard lock(m_indexMutex);
            return m_indexCurrentFile;
        }

    private:
        friend class Hierarchy;

        void ShowLoadModelMenuItem();
        void ShowImportModelMenuItem(); // File > Import: Assimp import -> cook .pemesh -> show in browser
        // Import helpers (run on ThreadPool::GUI; refresh the browser when done).
        void ImportModelsAsync(std::vector<std::string> paths); // Import > Assets: batch-cook source models
        void ImportFolderAsync(std::string srcFolder);          // Import > Folder: mirror tree + cook models in place
        // Cook a set of source models to .pemesh in ONE PhasmaCook process (one hidden device
        // bring-up). Returns the number cooked. CookModelToPemesh is the single-job convenience.
        int CookModelsToPemesh(const std::vector<std::pair<std::filesystem::path, std::filesystem::path>> &jobs);
        bool CookModelToPemesh(const std::filesystem::path &src, const std::filesystem::path &outPemesh);
        void ShowLoadSceneMenuItem();
        void ShowSaveSceneMenuItem();
        void ShowSaveSceneMenuItem_Action(std::function<void()> onSaved = {});
        void SaveBeforeAction(std::function<void()> onSaved);
        void SaveSelectedScene(const std::filesystem::path &path, std::function<void()> onSaved);
        void OpenLoadSceneDialog();
        void ShowExitMenuItem();
        void ShowRunScriptTestsMenu();
        void RunScriptTests(const std::vector<std::string> &paths, const std::string &label);
        void DrawExitPopup();
        void Toolbar();
        void ToolbarActions(float available);
        void ShowImportChoices();
        void Play();
        void NewScene();
        void SaveEditorConfig();
        void SaveWindowState();
        void LoadWindowState();
        void ApplyAgentWindowDefaults();
        void ApplyPendingEditorMode();
        void PlaceAgentConsole();
        void LoadAgentConfig();

        int m_pendingAgentMode = -1; // -1 none, 0 normal, 1 agent
        bool m_placeAgentConsole = false;

        bool m_showExitConfirmation = false;
        bool m_showSaveBeforeLoad = false;
        void DrawSaveBeforeLoadPopup();
        bool m_showSaveBeforeNew = false;
        void DrawSaveBeforeNewPopup();

        bool m_showOverwriteConfirmation = false;
        std::filesystem::path m_pendingSavePath;
        std::function<void()> m_overwriteOnSaved;
        void DrawOverwriteConfirmationPopup();

        // Confirm-before-save guard for the interactive Save (Ctrl+S / menu): a stray
        // keystroke must not silently overwrite the scene on disk.
        bool m_showConfirmSave = false;
        std::filesystem::path m_confirmSavePath;
        void DrawConfirmSavePopup();
        void RequestSaveScene();

        void Menu();
        void AgentMenu();
        void AgentMenuPlayButton();
        void AgentMenuStatus();
        void StatusBar();
        void DrawEditorHelp();
        void BuildDockspace();
        void ResetDockspaceLayout(uint32_t dockspaceId);

        bool m_render;
        bool m_restoreRenderAfterPlay = false;
        bool m_prePlayRender = true;
        bool m_initialized = false;
        std::unique_ptr<Attachment> m_attachment;
        bool m_show_demo_window;
        bool m_showEditorHelp = false;
        bool m_focusBrowserAfterReset = false;
        uint32_t m_dockspaceId;
        bool m_dockspaceInitialized;
        bool m_requestDockReset;
        bool m_hasIniFile = false;
        std::string m_iniFilePath;

        // Undo/Redo state tracking
        bool m_wasAnyItemActive = false;
        bool m_needIdleCapture = true;
        int m_idleFramesAfterEdit = 0;
        std::vector<GpuTimerSample> m_gpuTimerInfos;
        std::mutex m_timerMutex;
        std::vector<Image *> m_previewImageTransitions;

        std::vector<std::shared_ptr<Widget>> m_widgets;
        std::vector<std::shared_ptr<Widget>> m_menuWindowWidgets;
        std::mutex m_mainThreadActionMutex;
        std::vector<std::function<void()>> m_pendingMainThreadActions;
        std::unique_ptr<EditorToolRuntime> m_editorToolRuntime;
        std::unique_ptr<EditorMcp> m_editorMcp;
        std::shared_ptr<std::atomic<bool>> m_codebaseAlive = std::make_shared<std::atomic<bool>>(true);
        pmcp::CodebaseContext m_codebase;
        bool m_mcpStartEnabled = false;

        // Codebase indexing state
        std::atomic<bool> m_isIndexing{false};
        std::atomic<int> m_indexProgress{0};
        std::atomic<int> m_indexTotal{0};
        std::string m_indexCurrentFile;
        mutable std::mutex m_indexMutex;
        std::atomic<bool> m_indexCancel{false};
        void *m_indexerPtr = nullptr; // pmcp::CodebaseIndexer*, guarded by m_indexMutex
        std::thread m_indexThread;
        std::string m_playModeSnapshot;
        // Scene identity captured when entering play, restored on Stop: play mode may
        // navigate scenes via scene.load() (e.g. a game's ESC->menu), and RestoreSnapshot
        // only reverts geometry, leaving the editor pointed at the wrong file otherwise.
        std::filesystem::path m_prePlayScenePath;
        bool m_prePlayDirty = false;

        EventSystem::CallbackToken m_afterCommandWaitToken{0};
    };
} // namespace pe
