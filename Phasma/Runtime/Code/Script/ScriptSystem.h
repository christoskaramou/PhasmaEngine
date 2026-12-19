#pragma once

#include <cstdint>
#include <unordered_map>
#include <sol/sol.hpp>
#include "Scene/SceneNodeHandle.h"
#include "Scene/Scene.h"
#include "Scene/SceneHost.h"
#include "CppScript.h"

namespace pe
{
    using LuaBindingFunc = std::function<void(sol::state &)>;

    class CommandBuffer;
    class Camera;
    class Image;
    class ModelAsset;
    struct RuntimeUiWidgetState;

    struct LuaImage
    {
        Image *ptr = nullptr;
        bool owned = true;
        bool useRenderScale = true;
        std::string rtName;

        Image *Get();
    };

    struct BatchLoadState
    {
        int total = 0;
        int completed = 0;
        std::vector<SceneNodeHandle> models;
    };

    struct PendingAsyncLoad
    {
        std::shared_future<ModelAsset *> future;
        sol::function callback;
        // For batch loading (load_models)
        std::shared_ptr<BatchLoadState> batchState;
        sol::function batchCallback;
        uint32_t sceneGeneration = 0;
    };

    struct PendingSceneLoad
    {
        std::shared_future<ScenePreloadHandle *> future;
        sol::function callback;
        uint32_t sceneGeneration = 0;
    };

    struct ExposedVar
    {
        enum class Type
        {
            Number,
            Bool,
            String
        };
        std::string name;
        Type type;
        std::string shownWhen; // exposed_when: the bool value it is shown (and nested) under, or empty
    };

    enum class ScriptLifecycle
    {
        Always,
        PlayerOnly,
        EditorOnly,
    };

    struct ScriptEntry
    {
        std::string path;
        sol::environment env;
        sol::function initFn;
        sol::function updateFn;
        sol::function updateEditModeFn;
        sol::function backgroundFn;
        sol::function destroyFn;
        std::vector<ExposedVar> exposedVars;
        ScriptLifecycle lifecycle = ScriptLifecycle::Always;
        bool initialized = false;
        bool fromScene = false; // sourced from the active scene's script manifest (on_play), not a directory scan
    };

    enum class ScriptUpdateMode
    {
        Play,
        Editor,
        Always
    };

    struct RegisteredScriptUpdate
    {
        std::string id;
        sol::function fn;
        ScriptUpdateMode mode = ScriptUpdateMode::Play;
        bool disabled = false;
    };

    // Per-node script instance — each node with Component_Script gets its own
    // isolated environment even if two nodes reference the same .lua file.
    struct NodeScriptInstance
    {
        SceneNodeHandle handle;
        std::string path;
        std::string sourcePath;
        sol::environment env;
        sol::function initFn;
        sol::function updateFn;
        sol::function updateEditModeFn;
        sol::function backgroundFn;
        sol::function destroyFn;
        std::vector<ExposedVar> exposedVars;
        int exposedRef = LUA_NOREF; // Lua registry ref to __exposed table
        bool initCalled = false;
        bool bindingsValid = false;
        uint32_t bindingComponentFlags = 0;
        int bindingMeshRef = -1;
        uint32_t bindingMeshVertexCount = 0;
        uint32_t bindingMeshIndexCount = 0;
        AABB bindingMeshBounds{};
        Camera *bindingCamera = nullptr;
        std::string lastError; // non-empty when the script has an active error
    };

    class ScriptSystem : public ISystem
    {
    public:
        enum class InitScope
        {
            AllScripts,
            ActiveNodeScriptsOnly
        };

        void Init(CommandBuffer *cmd) override;
        void Update() override;
        void Destroy() override;
        void Reload(); // Lua only: C++ script modules and instances are kept
        void CallInit(InitScope scope = InitScope::AllScripts);
        void OnAppBackgrounded();
        std::vector<std::string> GetTestScriptPaths() const;
        std::string RunScriptTests(const std::vector<std::string> &paths);

        sol::state &GetLua() { return m_lua; }
        bool IsInitialized() const { return m_initialized; }
        static bool IsTestScriptPath(const std::string &path);
        std::vector<std::string> ListLuaFunctions();
        std::vector<std::string> ListCppNodeScripts() const { return m_cppScripts.ListScripts(phasma::ScriptKind::Node); }
        std::vector<std::string> ListCppPipelineScripts() const { return m_cppScripts.ListScripts(phasma::ScriptKind::Pipeline); }
        std::string CppSourceFile(const std::string &path) const { return m_cppScripts.SourceFile(path); }
        CppScriptStatus CppScriptStatusSnapshot() const { return m_cppScripts.Status(); }

        // Execute Lua code and return captured output + return value
        std::string ExecuteLua(const std::string &code);

        // Async model loading coroutine support
        void AddPendingAsyncLoad(PendingAsyncLoad load);
        void ProcessAsyncLoads();

        // Async scene loading support
        void AddPendingSceneLoad(PendingSceneLoad load);

        // Per-node instance lookup — returns the instance for a specific node, or nullptr
        NodeScriptInstance *FindNodeInstance(const NodeId *node);
        // Call a named global function in a node's own script environment (trigger on_enter/on_exit).
        // No-op if the node has no script instance or the function is undefined.
        // InvokeNodeFunction uses the zone's Script-section script (NodeTriggerZoneTag::scriptPath);
        // InvokeNodeFunctionForScript runs an explicit path in a SEPARATE store (the Physics section's
        // own script), so the two never share an environment.
        void InvokeNodeFunction(NodeId *node, const std::string &functionName);
        // `other` (optional) is the entering/exiting body for physics triggers; passed to the Lua
        // function as a second argument (on_enter(self, other)). nullptr -> second arg is nil.
        void InvokeNodeFunctionForScript(NodeId *node, const std::string &scriptPath,
                                         const std::string &functionName, NodeId *other = nullptr);
        bool InvokeNodeRuntimeUiAction(NodeId *node,
                                       const std::string &functionName,
                                       const std::string &actionName,
                                       const RuntimeUiWidgetState &state,
                                       const std::string &screenId,
                                       const std::string &widgetId);

        static void AddBindings(LuaBindingFunc func);

        // Fire pending init for PlayerOnly scripts on entry, destroy on exit.
        void OnPlayModeChanged(bool nowPlay);

        // Invoke a named scene action from the active scene's script manifest. Lazily loads the
        // action's script (cached per scene), then calls the named function. Returns false and
        // logs if the action / script / function is missing or errors. Zero lifecycle — actions
        // are plain on-demand calls, independent of play mode.
        bool InvokeSceneAction(const std::string &id);

        // The scene's pipeline script (SceneSettings::pipeline_script: a .lua, cpp:<name> for a ScriptKind::Pipeline C++
        // script, or kDefaultPipelineScript): run at every scene load in the editor and the player, in edit and play
        // mode, its passes cleared with it. Its values (Lua exposed {}, C++ ExposeNumber / ExposeBool) named after a scene
        // setting mirror that setting (a loaded scene keeps its own); the others persist in SceneSettings::pipeline_values.
        // The script runs again (Lua init(), a C++ pipeline is created anew) after one of those changes.
        static constexpr const char *kDefaultPipelineScript = "Scripts/Pipeline/default_pipeline.lua";
        // In name order; nullptr until the script has loaded.
        const std::vector<ExposedVar> *GetPipelineValues() const { return m_pipelineLoaded ? &m_pipelineVars : nullptr; }
        sol::object GetPipelineValue(const ExposedVar &var);
        void SetPipelineValue(const ExposedVar &var, const sol::object &value);
        // Sets SceneSettings::pipeline_script: the new script's exposed literals become the settings. A script that
        // fails to load or initialize leaves the previous script, settings and values in place and returns false.
        bool SwitchPipelineScript(const std::string &script);

    private:
        void SyncPipelineScript();
        bool LoadPipelineScript(bool applyScriptDefaults); // false: the script did not load or init
        void UnloadPipelineScript();
        bool RunPipeline();
        // Lists the value for the panel (once) and returns its current value: setting, saved or fallback.
        sol::object ExposePipelineValue(const ExposedVar &var, const sol::object &fallback);
        void ExposeDefaultPipelineValues(); // a C++ pipeline's ExposeBase

        void LoadScripts();
        // Re-register the active scene's on_play scripts when the scene changes (tracked by
        // generation). on_play scripts run with PlayerOnly lifecycle through the normal loops.
        void SyncSceneScripts();
        // Resolve a project-root-relative script path (e.g. "Assets/Scripts/x.lua") to a normalized
        // absolute path against the active project root. Shared by node scripts and scene scripts.
        std::string ResolveProjectScriptPath(const std::string &path) const;
        void LoadScriptsFromDir(const std::string &dir, ScriptLifecycle lifecycle);
        void ScanForNewScripts();
        void CollectHooks(ScriptEntry &entry);
        void CollectExposedVars(ScriptEntry &entry);
        void CollectHooks(NodeScriptInstance &inst);
        void CollectExposedVars(NodeScriptInstance &inst);
        static std::vector<LuaBindingFunc> &GetBindings();

        void ProcessSceneLoads();
        void RegisterUpdateCallback(const std::string &id, sol::function fn, const std::string &mode);
        void UnregisterUpdateCallback(const std::string &id);
        void RunRegisteredUpdateCallbacks();

        // Per-node script instance management
        void ReconcileNodeInstances();
        void RememberReconcileSnapshot(const Scene *scene);
        NodeScriptInstance CreateNodeInstance(NodeId *node, const std::string &path);
        // Trigger-zone script instance (separate from the node's plain Component_Script instance):
        // found/created lazily in `store`, keyed by node, rebuilt in place on path change. Each store is
        // a distinct slot (Script-section vs Physics-section) so one node can run both without clashing.
        NodeScriptInstance *GetOrCreateZoneInstance(std::vector<NodeScriptInstance> &store, NodeId *node, const std::string &path);
        // Shared body of InvokeNodeFunction / InvokeNodeFunctionForScript. `other` -> optional 2nd Lua arg.
        void InvokeZoneScript(std::vector<NodeScriptInstance> &store, NodeId *node, const std::string &path,
                              const std::string &functionName, NodeId *other = nullptr);
        void RefreshNodeInstanceBindings(NodeScriptInstance &inst);
        void InitializeNodeInstance(NodeScriptInstance &inst);
        void DestroyNodeInstance(NodeScriptInstance &inst);
        void DestroyLua();
        // The node's Component_Script run mode (Player/Editor/Both) decides whether its
        // init/update/destroy lifecycle runs in the editor (edit mode) and/or in play/player.
        bool NodeInstanceRunsInEditor(const NodeScriptInstance &inst) const;
        bool NodeInstanceRunsInPlayer(const NodeScriptInstance &inst) const;

        sol::state m_lua{};
        std::vector<ScriptEntry> m_scripts{};
        std::vector<NodeScriptInstance> m_nodeInstances{};
        CppScriptSystem m_cppScripts;
        std::vector<NodeScriptInstance> m_zoneScriptInstances{};        // zone Script-section scripts
        std::vector<NodeScriptInstance> m_zonePhysicsScriptInstances{}; // zone Physics-section scripts
        // Snapshot used to skip ReconcileNodeInstances when script membership is unchanged.
        // Scene bumps the script generation on every attach/clear and on deleting a scripted node.
        uint32_t m_lastReconcileSceneGen = 0;
        uint32_t m_lastReconcileScriptGen = UINT32_MAX; // force first reconcile
        std::vector<RegisteredScriptUpdate> m_registeredUpdates{};
        std::vector<PendingAsyncLoad> m_pendingAsyncLoads;
        std::vector<PendingSceneLoad> m_pendingSceneLoads;
        bool m_initialized = false;
        double m_scanTimer = 0.0;

        // Scene script manifest tracking. m_sceneScriptGeneration is the scene generation last
        // synced into m_scripts; m_actionEnvs caches lazily-loaded action script environments.
        uint32_t m_sceneScriptGeneration = UINT32_MAX;
        std::unordered_map<std::string, sol::environment> m_actionEnvs;
        ScriptEntry m_pipeline;    // the Lua pipeline (empty for a C++ one); its address owns the pipeline's passes
        std::string m_cppPipeline; // the scene's cpp:<name> pipeline, else empty
        std::vector<ExposedVar> m_pipelineVars;
        std::unordered_map<std::string, sol::object> m_pipelineDefaults;
        bool m_pipelineLoaded = false;
        bool m_pipelineApplyDefaults = false; // while a newly picked script loads: its defaults become the settings
        uint32_t m_pipelineSceneGeneration = UINT32_MAX;
        uint64_t m_pipelineModuleLoads = 0;
    };
} // namespace pe
