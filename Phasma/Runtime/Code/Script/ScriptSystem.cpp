#include "ScriptSystem.h"
#include "CppScript.h"
#if defined(PE_PLAYER_MCP)
#include "Agent/AgentToolRegistry.h"
#endif
#include "Camera/Camera.h"
#include "Base/GamePack.h"
#include "Render/FullscreenPasses.h"
#include "RenderPasses/DepthPass.h" // the cutaway
#include "Render/ScriptRenderPasses.h"
#include "Scene/ModelAsset.h"
#if defined(PE_ENABLE_ASSIMP)
#include "Scene/ModelAssetAssimp.h"
#endif
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Scene/SceneNodeHandle.h"
#include "Scene/SceneHost.h"
#include "Script/Bindings/Input/InputState.h"
#include "Script/Bindings/Settings/SettingsBindings.h"
#include "Script/ScriptRuntimeHooks.h"
#include "Script/Bindings/Lerp/Tween.h"
#include "UI/RuntimeUi.h"

namespace pe
{
    namespace
    {
        constexpr const char *kEditorOnlyScriptMarker = "phasma: editor-only";

        static uint32_t MakeScriptRandomSeed()
        {
            const uint64_t ticks = static_cast<uint64_t>(
                std::chrono::steady_clock::now().time_since_epoch().count());
            return static_cast<uint32_t>(ticks ^ (ticks >> 32)) | 1u;
        }

        static bool IsLuaIdentifier(const std::string &name)
        {
            if (name.empty())
                return false;

            const auto isIdentFirst = [](unsigned char c)
            {
                return std::isalpha(c) || c == '_';
            };
            const auto isIdent = [](unsigned char c)
            {
                return std::isalnum(c) || c == '_';
            };

            if (!isIdentFirst(static_cast<unsigned char>(name.front())))
                return false;

            for (char c : name)
            {
                if (!isIdent(static_cast<unsigned char>(c)))
                    return false;
            }

            return true;
        }

        static bool IsSkippedLuaGlobal(const std::string &name)
        {
            static constexpr const char *kSkippedGlobals[] = {
                "_G",
                "_VERSION",
                "arg",
                "assert",
                "collectgarbage",
                "coroutine",
                "debug",
                "dofile",
                "error",
                "getmetatable",
                "io",
                "ipairs",
                "load",
                "loadfile",
                "math",
                "next",
                "os",
                "package",
                "pairs",
                "pcall",
                "print",
                "rawequal",
                "rawget",
                "rawlen",
                "rawset",
                "require",
                "select",
                "setmetatable",
                "string",
                "table",
                "tonumber",
                "tostring",
                "type",
                "utf8",
                "xpcall",
            };

            for (const char *skipped : kSkippedGlobals)
            {
                if (name == skipped)
                    return true;
            }

            return false;
        }

        static bool ShouldSkipLuaFunctionKey(const std::string &key, bool topLevel)
        {
            if (key.empty() || key.front() == '_')
                return true;

            return topLevel && IsSkippedLuaGlobal(key);
        }

        static void CollectLuaFunctions(lua_State *L,
                                        int tableIndex,
                                        const std::string &prefix,
                                        int depth,
                                        std::vector<std::string> &functions,
                                        std::unordered_set<const void *> &visitedTables)
        {
            if (depth < 0)
                return;

            tableIndex = lua_absindex(L, tableIndex);
            const void *tablePtr = lua_topointer(L, tableIndex);
            if (!tablePtr || !visitedTables.insert(tablePtr).second)
                return;

            lua_pushnil(L);
            while (lua_next(L, tableIndex) != 0)
            {
                const int keyType = lua_type(L, -2);
                if (keyType != LUA_TSTRING)
                {
                    lua_pop(L, 1);
                    continue;
                }

                size_t keyLen = 0;
                const char *keyPtr = lua_tolstring(L, -2, &keyLen);
                std::string key(keyPtr ? keyPtr : "", keyLen);
                const bool topLevel = prefix.empty();
                if (ShouldSkipLuaFunctionKey(key, topLevel) || !IsLuaIdentifier(key))
                {
                    lua_pop(L, 1);
                    continue;
                }

                const std::string name = topLevel ? key : prefix + "." + key;
                const int valueType = lua_type(L, -1);
                if (valueType == LUA_TFUNCTION)
                    functions.push_back(name + "()");
                else if (valueType == LUA_TTABLE && depth > 0)
                    CollectLuaFunctions(L, -1, name, depth - 1, functions, visitedTables);

                lua_pop(L, 1);
            }
        }
    } // namespace

    static std::string NormalizeSlashes(std::string path)
    {
        std::replace(path.begin(), path.end(), '\\', '/');
        return path;
    }

    static std::string NormalizePath(const std::string &path)
    {
        try
        {
            auto canonical = std::filesystem::weakly_canonical(path);
            return NormalizeSlashes(canonical.string());
        }
        catch (...)
        {
            return NormalizeSlashes(path);
        }
    }

    static bool MatchesNodeScriptPath(const std::string &currentPath, const NodeScriptInstance &inst)
    {
        if (currentPath.empty())
            return false;

        if (currentPath == inst.sourcePath || currentPath == inst.path)
            return true;

        const std::string normalized = NormalizeSlashes(currentPath);
        if (normalized == inst.sourcePath || normalized == inst.path)
            return true;

        return NormalizePath(currentPath) == inst.path;
    }

    static bool HasNodeInstanceForPath(const std::vector<NodeScriptInstance> &instances, const std::string &path)
    {
        for (const auto &inst : instances)
        {
            if (inst.path == path)
                return true;
        }
        return false;
    }

    static bool HasLoadedScriptPath(const std::vector<ScriptEntry> &scripts, const std::string &path)
    {
        for (const auto &script : scripts)
        {
            if (script.path == path)
                return true;
        }
        return false;
    }

    static std::string MakeScriptDir(const std::string &assetsRoot, const char *subdir)
    {
        if (assetsRoot.empty())
            return {};

        return (std::filesystem::path(assetsRoot) / "Scripts" / subdir).string();
    }

    static bool MeshBindingPayloadChanged(const Scene &scene, const NodeScriptInstance &inst, int meshRef)
    {
        if (meshRef != inst.bindingMeshRef)
            return true;
        if (meshRef < 0 || meshRef >= static_cast<int>(scene.GetMeshes().size()))
            return false;

        const Mesh &mesh = scene.GetMesh(meshRef);
        return mesh.vertexCount != inst.bindingMeshVertexCount ||
               mesh.indexCount != inst.bindingMeshIndexCount ||
               mesh.boundingBox.min != inst.bindingMeshBounds.min ||
               mesh.boundingBox.max != inst.bindingMeshBounds.max;
    }

    static void StoreMeshBindingPayload(const Scene &scene, NodeScriptInstance &inst, int meshRef)
    {
        inst.bindingMeshRef = meshRef;
        inst.bindingMeshVertexCount = 0;
        inst.bindingMeshIndexCount = 0;
        inst.bindingMeshBounds = {};

        if (meshRef < 0 || meshRef >= static_cast<int>(scene.GetMeshes().size()))
            return;

        const Mesh &mesh = scene.GetMesh(meshRef);
        inst.bindingMeshVertexCount = mesh.vertexCount;
        inst.bindingMeshIndexCount = mesh.indexCount;
        inst.bindingMeshBounds = mesh.boundingBox;
    }

    static bool IsSupportTestScriptPath(const std::string &path)
    {
        return path.ends_with("/tests/test_utils.lua");
    }

    static std::string MakeTestRunnerName(const std::string &path)
    {
        return "run_" + std::filesystem::path(path).stem().string();
    }

    static bool IsEditorOnlyGlobalScript(const std::filesystem::path &path)
    {
        std::ifstream file(path);
        if (!file)
            return false;

        std::string line;
        for (int i = 0; i < 16 && std::getline(file, line); ++i)
        {
            if (line.find(kEditorOnlyScriptMarker) != std::string::npos)
                return true;
        }

        return false;
    }

    static bool ShouldLoadGlobalScript(const std::filesystem::path &path, const std::string &filePath, bool logSkip)
    {
        if (!IsEditorOnlyGlobalScript(path))
            return true;

        if (ShouldLoadEditorOnlyGlobalScripts())
            return true;

        if (logSkip)
            PE_INFO("Skipped editor-only Lua script: %s", filePath.c_str());
        return false;
    }

    static sol::protected_function_result RunScriptFile(sol::state &lua,
                                                        const std::string &path,
                                                        const sol::environment &environment)
    {
        // LuaJIT (5.1) has no _ENV upvalue; scripts pass their environment by
        // reading `_ENV` as a plain global (ATH load_script chunk parenting).
        // Resolve it to the env itself, matching 5.4. Vanilla Lua ignores the
        // field (the compiler always binds the _ENV name to the upvalue).
        sol::environment envSelf = environment;
        envSelf["_ENV"] = envSelf;

        if (!IsGamePackManagedAsset(path))
            return lua.safe_script_file(path, environment, sol::script_pass_on_error);

        const std::optional<std::string> bytecode = ReadGamePackAsset(path);
        if (bytecode)
        {
#if defined(PE_LUAJIT)
            constexpr sol::load_mode packedMode = sol::load_mode::binary;
#else
            // Lua 5.4 cannot load LuaJIT bytecode; the web export packs Lua source (spec decision 12).
            constexpr sol::load_mode packedMode = sol::load_mode::text;
#endif
            return lua.safe_script(sol::string_view(bytecode->data(), bytecode->size()),
                                   environment,
                                   sol::script_pass_on_error,
                                   "@" + path,
                                   packedMode);
        }

        return lua.safe_script("error('packed script is missing')",
                               environment,
                               sol::script_pass_on_error,
                               "@" + path,
                               sol::load_mode::text);
    }

    static ScriptUpdateMode ParseScriptUpdateMode(std::string mode)
    {
        std::transform(mode.begin(), mode.end(), mode.begin(),
                       [](unsigned char c)
                       { return static_cast<char>(std::tolower(c)); });

        if (mode == "editor" || mode == "edit")
            return ScriptUpdateMode::Editor;
        if (mode == "always" || mode == "all")
            return ScriptUpdateMode::Always;
        if (!mode.empty() && mode != "play")
            PE_WARN("[Lua] script.on_update: unknown mode '%s', defaulting to play", mode.c_str());
        return ScriptUpdateMode::Play;
    }

    static const char *ScriptUpdateModeName(ScriptUpdateMode mode)
    {
        switch (mode)
        {
        case ScriptUpdateMode::Play:
            return "play";
        case ScriptUpdateMode::Editor:
            return "editor";
        case ScriptUpdateMode::Always:
            return "always";
        default:
            return "play";
        }
    }

    static sol::object MakeMeshBindingObject(sol::state_view lua, Scene &scene, NodeId *node)
    {
        int meshRef = scene.GetMeshRef(node);
        if (meshRef < 0)
            return sol::make_object(lua, sol::nil);

        const auto &meshes = scene.GetMeshes();
        if (meshRef >= static_cast<int>(meshes.size()))
            return sol::make_object(lua, sol::nil);

        const auto &mesh = meshes[meshRef];
        sol::table table = lua.create_table();
        table["index"] = meshRef;
        table["vertex_count"] = mesh.vertexCount;
        table["index_count"] = mesh.indexCount;
        table["bounding_box"] = lua.create_table_with(
            "min", mesh.boundingBox.min,
            "max", mesh.boundingBox.max,
            "center", mesh.boundingBox.GetCenter(),
            "size", mesh.boundingBox.GetSize());
        return sol::make_object(lua, table);
    }

    Image *LuaImage::Get()
    {
        return ptr;
    }

    template <typename... Args>
    static sol::protected_function_result CallProtected(const sol::function &fn, Args &&...args)
    {
        sol::protected_function protectedFn(fn);
        return protectedFn(std::forward<Args>(args)...);
    }

    static sol::object RawGetLiteral(lua_State *L, sol::table &tbl, const char *key);

    // Adds exposed_when entries to env's own table (a copy, so a source table is never shared).
    static void MergeExposedWhen(lua_State *L, sol::environment &env, const sol::table &entries)
    {
        sol::object existing = RawGetLiteral(L, env, "__exposed_when");
        sol::table target = existing.is<sol::table>() ? existing.as<sol::table>() : sol::state_view(L).create_table();
        for (auto &[key, value] : entries)
            target[key] = value;
        if (existing.is<sol::table>())
            return;
        env.push(L);
        lua_pushliteral(L, "__exposed_when");
        target.push(L);
        lua_rawset(L, -3);
        lua_pop(L, 1);
    }

    // exposed_when {}: each value's shownWhen.
    static void ReadExposedWhen(lua_State *L, sol::table &env, std::vector<ExposedVar> &vars)
    {
        sol::object when = RawGetLiteral(L, env, "__exposed_when");
        if (!when.is<sol::table>())
            return;
        sol::table table = when.as<sol::table>();
        for (ExposedVar &var : vars)
            if (sol::optional<std::string> toggle = table[var.name])
                var.shownWhen = *toggle;
    }

    // sol2 gives each usertype's class table (the global `Buffer`, not its instances) the instances' container
    // __pairs: on the table it raises "not recognized as a container", and for a container type it would read the
    // table as userdata. Drop it so pairs() walks a class table like any other table.
    static void DropUsertypeClassPairs(lua_State *L)
    {
        lua_pushvalue(L, LUA_REGISTRYINDEX); // sol2 keeps every class table there, wherever it is exposed
        lua_pushnil(L);
        while (lua_next(L, -2) != 0)
        {
            if (lua_istable(L, -1) && lua_getmetatable(L, -1))
            {
                lua_pushliteral(L, "__sol.storage"); // only a class table's metatable holds the storage pointer
                lua_rawget(L, -2);
                const bool isClassTable = !lua_isnil(L, -1);
                lua_pop(L, 1);

                if (isClassTable)
                {
                    lua_pushliteral(L, "__pairs");
                    lua_pushnil(L);
                    lua_rawset(L, -3);
                }

                lua_pop(L, 1); // metatable
            }

            lua_pop(L, 1); // value
        }

        lua_pop(L, 1); // registry
    }

    void ScriptSystem::Init(CommandBuffer *cmd)
    {
        m_lua.open_libraries(
            sol::lib::base,
            sol::lib::math,
            sol::lib::string,
            sol::lib::table,
            sol::lib::coroutine);

        // Generational GC: minor collections track only recent allocations, smoothing
        // out the frame-time spikes the default incremental collector causes mid-combat.
        // LuaJIT has no LUA_GCGEN (its own GC is already incremental-generational-ish).
#ifdef LUA_GCGEN
        lua_gc(m_lua.lua_state(), LUA_GCGEN, 0, 0);
#endif

        // Chunks run without a sandbox env (console/MCP ExecuteLua) use the real
        // globals as their environment; mirror it as _ENV for LuaJIT (sandboxed
        // file chunks get a per-env _ENV in RunScriptFile).
        m_lua.globals()["_ENV"] = m_lua.globals();

#ifdef PE_LUAJIT
        // Linking LuaJIT alone leaves its compiler uninitialized. Keep compiler
        // controls private while enabling compiled gameplay in every host.
        m_lua.open_libraries(sol::lib::jit);
        sol::function jitStatus = m_lua["jit"]["status"];
        const bool jitEnabled = jitStatus();
        PE_INFO("LuaJIT compiler: %s", jitEnabled ? "enabled" : "unavailable");
        m_lua["jit"] = sol::nil;

        // LuaJIT's math.atan is 5.1 single-argument (a second arg is silently
        // ignored), but game scripts use the 5.3+ two-argument form for facing
        // and projectile yaw. Route the optional second arg to atan2; with one
        // arg atan2(y, 1) == atan(y).
        m_lua.script("local atan2 = math.atan2 "
                     "math.atan = function(y, x) return atan2(y, x or 1) end");
#else
        // Lua 5.4 (the browser player) rejects math.randomseed(x) for a float without an integer representation;
        // LuaJIT takes any number, and game scripts seed with fractional clocks.
        m_lua.script("local seed, floor, kind = math.randomseed, math.floor, math.type "
                     "math.randomseed = function(x, ...) "
                     "if kind(x) == 'float' then x = floor(x % 4294967296) end "
                     "return seed(x, ...) end");

        // The Lua 5.1 names game scripts written against LuaJIT still call; 5.4 dropped them.
        m_lua.script("math.atan2 = math.atan2 or math.atan "
                     "math.pow = math.pow or function(x, y) return x ^ y end "
                     "unpack = unpack or table.unpack "
                     "loadstring = loadstring or load");
#endif

        // Logging
        m_lua.set_function("pe_log", [](const std::string &msg)
                           { PE_INFO("[Lua] %s", msg.c_str()); });
        m_lua.set_function("pe_warn", [](const std::string &msg)
                           { PE_WARN("[Lua] %s", msg.c_str()); });
        m_lua.set_function("pe_error", [](const std::string &msg)
                           { Log::Error("[Lua] " + msg); });

        // hooks {} keyword - lets scripts register lifecycle hooks from local functions
        m_lua.set_function("hooks", [](sol::table t, sol::this_environment te)
                           {
            sol::environment env = te;
            // Use raw Lua C API to avoid sol2 string interning issues
            lua_State *L = env.lua_state();
            env.push(L);
            lua_pushliteral(L, "__hooks");
            t.push(L);
            lua_rawset(L, -3);
            lua_pop(L, 1); });

        // exposed {} keyword - declares variables to show in the editor's Properties panel.
        // Returns the same table so scripts can hold a live reference:
        //   local props = exposed { speed = 5.0, enabled = true }
        //   -- props.speed always reflects the current editor value
        m_lua.set_function("exposed", [](sol::table t, sol::this_environment te) -> sol::table
                           {
            sol::environment env = te;
            // Use raw Lua C API to set "__exposed" with a properly interned string key.
            // sol2's raw_set creates non-interned string keys in Lua 5.4, causing
            // lua_rawget with lua_pushliteral to fail on the same key.
            lua_State *L = env.lua_state();
            env.push(L);
            lua_pushliteral(L, "__exposed");
            t.push(L);
            lua_rawset(L, -3);
            lua_pop(L, 1);
            return t; });

        // pipeline.base(): a fresh table of the engine default pipeline script's exposed values, for a project's
        // pipeline script to extend: local p = exposed(pipeline.base()); p.ink = 0.8
        sol::table pipeline = m_lua.create_named_table("pipeline");
        pipeline.set_function("base", [this](sol::this_environment te) -> sol::object
                              {
            sol::environment env(m_lua, sol::create, m_lua.globals());
            const std::string path = Path::RuntimeAssetsPath() + kDefaultPipelineScript;
            auto result = RunScriptFile(m_lua, path, env);
            if (!result.valid())
            {
                sol::error err = result;
                Log::Error(PeFormat("[Lua] pipeline.base(): '%s' failed: %s", path.c_str(), err.what()));
                return sol::lua_nil;
            }
            // The default's exposed_when come along, under the caller's own.
            if (sol::object when = RawGetLiteral(m_lua.lua_state(), env, "__exposed_when"); when.is<sol::table>() && te)
            {
                sol::environment caller = te;
                MergeExposedWhen(m_lua.lua_state(), caller, when.as<sol::table>());
            }
            return RawGetLiteral(m_lua.lua_state(), env, "__exposed"); });

        // exposed_when { cas_sharpness = "cas_sharpening" }: the editor shows a value only while the bool value named
        // here is on (it nests under it). Calls merge, so a script can add to pipeline.base()'s.
        m_lua.set_function("exposed_when", [](sol::table t, sol::this_environment te)
                           {
            sol::environment env = te;
            MergeExposedWhen(env.lua_state(), env, t); });

        sol::table script = m_lua.create_named_table("script");
        script.set_function("on_update",
                            [this](const std::string &id, sol::function fn, sol::optional<std::string> mode)
                            { RegisterUpdateCallback(id, std::move(fn), mode.value_or("play")); });
        script.set_function("remove_update", [this](const std::string &id)
                            { UnregisterUpdateCallback(id); });
        script.set_function("clear_updates", [this]()
                            { m_registeredUpdates.clear(); });
        script.set_function("launch_option", [](const std::string &name) -> sol::optional<std::string>
                            {
                                std::optional<std::string> value = ReadScriptLaunchOption(name);
                                return value ? sol::optional<std::string>(std::move(*value)) : sol::nullopt; });
        script.set_function("random_seed", &MakeScriptRandomSeed);
#if defined(PE_ANDROID)
        script["platform"] = "android";
#elif defined(PE_WIN32)
        script["platform"] = "windows";
#elif defined(PE_LINUX)
        script["platform"] = "linux";
#elif defined(__APPLE__)
        script["platform"] = "macos";
#else
        script["platform"] = "unknown";
#endif

        // Execute all registered binding functions
        for (auto &fn : GetBindings())
            fn(m_lua);

        DropUsertypeClassPairs(m_lua.lua_state());

        LoadScripts();

        m_cppScripts.Init();
        // A C++ pipeline script's ExposeNumber / ExposeBool / ExposeBase reach the same values Lua's do.
        m_cppScripts.pipelineExpose = [this](const char *name, double fallback, const char *shownWhen, bool isBool)
        {
            lua_State *L = m_lua.lua_state();
            ExposedVar var{name, isBool ? ExposedVar::Type::Bool : ExposedVar::Type::Number};
            var.shownWhen = shownWhen ? shownWhen : "";
            const sol::object value =
                ExposePipelineValue(var, isBool ? sol::make_object(L, fallback != 0.0) : sol::make_object(L, fallback));
            if (value.is<bool>())
                return value.as<bool>() ? 1.0 : 0.0;
            return value.is<double>() ? value.as<double>() : fallback;
        };
        m_cppScripts.pipelineExposeBase = [this]()
        { ExposeDefaultPipelineValues(); };

        m_initialized = true;
    }

    // Helper: fetch a named key from a Lua table using raw C API to avoid sol2 string interning issues
    static sol::object RawGetLiteral(lua_State *L, sol::table &tbl, const char *key)
    {
        tbl.push(L);
        lua_pushstring(L, key);
        lua_rawget(L, -2);
        sol::object result = sol::stack::pop<sol::object>(L);
        lua_pop(L, 1); // pop table
        return result;
    }

    void ScriptSystem::CollectHooks(ScriptEntry &entry)
    {
        // If the script used hooks{}, read from that table; otherwise fall back to env
        lua_State *L = m_lua.lua_state();
        sol::object hooksObj = RawGetLiteral(L, entry.env, "__hooks");
        bool hasHooksTable = hooksObj.is<sol::table>();
        sol::table hooksTable = hasHooksTable ? hooksObj.as<sol::table>() : sol::table{};

        auto get = [&](const char *name) -> sol::function
        {
            sol::object obj = hasHooksTable ? hooksTable[name] : entry.env[name];
            return obj.is<sol::function>() ? obj.as<sol::function>() : sol::function{};
        };

        entry.initFn = get("init");
        entry.updateFn = get("update");
        entry.updateEditModeFn = get("update_editor");
        entry.backgroundFn = get("background");
        entry.destroyFn = get("destroy");
    }

    void ScriptSystem::CollectExposedVars(ScriptEntry &entry)
    {
        entry.exposedVars.clear();

        sol::object exposedObj = RawGetLiteral(m_lua.lua_state(), entry.env, "__exposed");
        if (!exposedObj.is<sol::table>())
            return;

        sol::table t = exposedObj.as<sol::table>();
        for (auto &[k, v] : t)
        {
            if (!k.is<std::string>())
                continue;

            ExposedVar var;
            var.name = k.as<std::string>();

            // Check bool before number: in sol2 booleans also satisfy is<double>()
            if (v.is<bool>())
                var.type = ExposedVar::Type::Bool;
            else if (v.is<double>())
                var.type = ExposedVar::Type::Number;
            else if (v.is<std::string>())
                var.type = ExposedVar::Type::String;
            else
                continue; // skip unsupported types

            entry.exposedVars.push_back(std::move(var));
        }
        ReadExposedWhen(m_lua.lua_state(), entry.env, entry.exposedVars);
    }

    void ScriptSystem::CollectHooks(NodeScriptInstance &inst)
    {
        lua_State *L = m_lua.lua_state();
        sol::object hooksObj = RawGetLiteral(L, inst.env, "__hooks");
        bool hasHooksTable = hooksObj.is<sol::table>();
        sol::table hooksTable = hasHooksTable ? hooksObj.as<sol::table>() : sol::table{};

        auto get = [&](const char *name) -> sol::function
        {
            sol::object obj = hasHooksTable ? hooksTable[name] : inst.env[name];
            return obj.is<sol::function>() ? obj.as<sol::function>() : sol::function{};
        };

        inst.initFn = get("init");
        inst.updateFn = get("update");
        inst.updateEditModeFn = get("update_editor");
        inst.backgroundFn = get("background");
        inst.destroyFn = get("destroy");
    }

    void ScriptSystem::CollectExposedVars(NodeScriptInstance &inst)
    {
        inst.exposedVars.clear();

        // Release old registry reference
        if (inst.exposedRef != LUA_NOREF)
        {
            luaL_unref(m_lua.lua_state(), LUA_REGISTRYINDEX, inst.exposedRef);
            inst.exposedRef = LUA_NOREF;
        }

        // Retrieve __exposed table via raw Lua C API to avoid sol2 string issues
        lua_State *L = m_lua.lua_state();
        inst.env.push(L);
        lua_pushliteral(L, "__exposed");
        lua_rawget(L, -2);
        if (!lua_istable(L, -1))
        {
            // Fallback: iterate env keys to handle sol2 string interning mismatches
            lua_pop(L, 1); // pop nil result
            bool found = false;
            lua_pushnil(L);
            while (lua_next(L, -2) != 0)
            {
                if (lua_type(L, -2) == LUA_TSTRING)
                {
                    const char *k = lua_tostring(L, -2);
                    if (k && strcmp(k, "__exposed") == 0)
                    {
                        found = true;
                        inst.exposedRef = luaL_ref(L, LUA_REGISTRYINDEX);
                        lua_pop(L, 1); // pop key
                        break;
                    }
                }
                lua_pop(L, 1);
            }
            if (!found)
            {
                lua_pop(L, 1); // pop env
                return;
            }
            lua_pop(L, 1); // pop env
        }
        else
        {
            // Store a registry reference to the exposed table
            inst.exposedRef = luaL_ref(L, LUA_REGISTRYINDEX);
            lua_pop(L, 1); // pop environment
        }

        // Now iterate the table for metadata
        lua_rawgeti(L, LUA_REGISTRYINDEX, inst.exposedRef);
        sol::table t(L, -1);
        lua_pop(L, 1);
        for (auto &[k, v] : t)
        {
            if (!k.is<std::string>())
                continue;

            ExposedVar var;
            var.name = k.as<std::string>();

            if (v.is<bool>())
                var.type = ExposedVar::Type::Bool;
            else if (v.is<double>())
                var.type = ExposedVar::Type::Number;
            else if (v.is<std::string>())
                var.type = ExposedVar::Type::String;
            else
                continue;

            inst.exposedVars.push_back(std::move(var));
        }
        ReadExposedWhen(L, inst.env, inst.exposedVars);
    }

    // Resolve a project-root-relative script path (e.g. "Assets/Scripts/x.lua") to a normalized
    // absolute path against the active PROJECT root, not the process CWD and not the engine root.
    // Resolving against the CWD only works on desktop by accident (the bin dir); Path::Root is the
    // engine/exe dir when an external project is loaded in the editor or desktop player, so a
    // project's scripts would not be found there. The project root is the parent of the active
    // Assets dir; on a packaged player (Android) the bundled Assets sit directly under Path::Root,
    // so this matches. Absolute paths pass through unchanged.
    std::string ScriptSystem::ResolveProjectScriptPath(const std::string &path) const
    {
        std::filesystem::path scriptPath(path);
        if (scriptPath.is_relative())
        {
            std::filesystem::path base(Path::Root);
            if (!Path::Assets.empty())
            {
                std::filesystem::path assets = std::filesystem::path(Path::Assets).lexically_normal();
                if (assets.filename().empty()) // trailing slash leaves an empty leaf component
                    assets = assets.parent_path();
                if (assets.has_parent_path())
                    base = assets.parent_path();
            }
            const std::string projectResolved = NormalizePath((base / scriptPath).string());
            // Fall back to the shared RuntimeAssets tree so a scene can attach an engine-shipped script
            // (e.g. Scripts/fly_camera_play.lua) by relative path from any project. The project copy wins
            // when present, so a project can still override the engine default.
            std::error_code ec;
            if (!std::filesystem::exists(projectResolved, ec) && !HasGamePackAsset(projectResolved) &&
                !Path::RuntimeAssets.empty())
            {
                std::string rel = NormalizeSlashes(path);
                if (rel.rfind("Assets/", 0) == 0 || rel.rfind("assets/", 0) == 0)
                    rel = rel.substr(7); // make it RuntimeAssets-relative (RuntimeAssets has no "Assets/" leaf)
                const std::string runtimeResolved =
                    NormalizePath((std::filesystem::path(Path::RuntimeAssets) / rel).string());
                if (std::filesystem::exists(runtimeResolved, ec) || HasGamePackAsset(runtimeResolved))
                    return runtimeResolved;
            }
            return projectResolved;
        }
        return NormalizePath(scriptPath.string());
    }

    NodeScriptInstance ScriptSystem::CreateNodeInstance(NodeId *node, const std::string &path)
    {
        Scene *scene = GetActiveScene();
        if (!scene)
            return {};

        NodeScriptInstance inst;
        inst.handle = scene->MakeHandle(node);
        inst.sourcePath = NormalizeSlashes(path);
        inst.path = ResolveProjectScriptPath(path);

        // Fresh environment inheriting globals (bindings, pe_log, etc.)
        inst.env = sol::environment(m_lua, sol::create, m_lua.globals());

        // Inject node-local component references before the script runs so top-level
        // code can use them immediately without touching shared global state.
        RefreshNodeInstanceBindings(inst);

        // Execute the script file in this instance's private environment
        auto result = RunScriptFile(m_lua, inst.path, inst.env);
        if (!result.valid())
        {
            sol::error err = result;
            Log::Error(PeFormat("[Lua] node script error in '%s': %s", inst.path.c_str(), err.what()));
            inst.lastError = err.what();
            return inst; // no hooks/vars to collect from a failed script
        }
        else
        {
            inst.lastError.clear();
        }

        CollectHooks(inst);
        CollectExposedVars(inst);
        return inst;
    }

    void ScriptSystem::RefreshNodeInstanceBindings(NodeScriptInstance &inst)
    {
        Scene *scene = GetActiveScene();
        if (!scene)
            return;

        if (!inst.handle.IsValid(*scene))
        {
            if (inst.bindingsValid)
            {
                inst.env["self"] = sol::lua_nil;
                inst.env["transform"] = sol::lua_nil;
                inst.env["mesh"] = sol::lua_nil;
                inst.env["camera"] = sol::lua_nil;
                inst.bindingsValid = false;
                inst.bindingComponentFlags = 0;
                StoreMeshBindingPayload(*scene, inst, -1);
                inst.bindingCamera = nullptr;
            }
            return;
        }

        NodeId *node = inst.handle.nodeId;
        const uint32_t flags = scene->GetComponentFlags(node);
        const int meshRef = scene->GetMeshRef(node);

        Camera *camera = nullptr;
        if (flags & Component_Camera)
            camera = scene->GetCameraForNode(node);

        if (!inst.bindingsValid)
        {
            inst.env["self"] = inst.handle;
            inst.env["transform"] = inst.handle;
        }

        const uint32_t bindingRelevantFlags = flags & (Component_Mesh | Component_Camera);
        const uint32_t previousRelevantFlags = inst.bindingComponentFlags & (Component_Mesh | Component_Camera);
        const bool meshChanged =
            bindingRelevantFlags != previousRelevantFlags || MeshBindingPayloadChanged(*scene, inst, meshRef);
        if (!inst.bindingsValid || meshChanged)
            inst.env["mesh"] = MakeMeshBindingObject(m_lua, *scene, node);

        if (!inst.bindingsValid || bindingRelevantFlags != previousRelevantFlags || camera != inst.bindingCamera)
            inst.env["camera"] = camera;

        inst.bindingComponentFlags = flags;
        StoreMeshBindingPayload(*scene, inst, meshRef);
        inst.bindingCamera = camera;
        inst.bindingsValid = true;
    }

    bool ScriptSystem::NodeInstanceRunsInEditor(const NodeScriptInstance &inst) const
    {
        Scene *scene = GetActiveScene();
        if (!scene || !inst.handle.IsValid(*scene))
            return false;
        ScriptRunMode mode = scene->GetNodeScriptRunMode(inst.handle.nodeId);
        return mode == ScriptRunMode::Editor || mode == ScriptRunMode::Both;
    }

    bool ScriptSystem::NodeInstanceRunsInPlayer(const NodeScriptInstance &inst) const
    {
        Scene *scene = GetActiveScene();
        if (!scene || !inst.handle.IsValid(*scene))
            return false;
        ScriptRunMode mode = scene->GetNodeScriptRunMode(inst.handle.nodeId);
        return mode == ScriptRunMode::Player || mode == ScriptRunMode::Both;
    }

    void ScriptSystem::InitializeNodeInstance(NodeScriptInstance &inst)
    {
        if (inst.initCalled)
            return;
        // PLAY-mode only: in the editor host, scene node scripts must NOT run their
        // init/update/destroy lifecycle while stopped (authoring). Running them would fire
        // game logic over the static authored UI -- building the arena, navigating via
        // button actions, etc. They initialize when Play is pressed and are torn down before
        // Stop restores the editor snapshot; later reconciliation only removes stale instances.
        // update_editor() still runs every frame for editor-only behavior, and the player
        // is never an editor host, so this never gates the shipped game.
        // Component_Script run mode Editor/Both lets the node run its lifecycle while editing.
        if (IsEditorHost() && !IsScriptPlayMode() && !NodeInstanceRunsInEditor(inst))
            return;

        inst.initCalled = true;
        if (!inst.initFn.valid())
            return;

        auto res = CallProtected(inst.initFn);
        if (!res.valid())
        {
            sol::error err = res;
            Log::Error(PeFormat("[Lua] init() error in node script '%s': %s", inst.path.c_str(), err.what()));
            inst.lastError = err.what();
        }
    }

    void ScriptSystem::DestroyNodeInstance(NodeScriptInstance &inst)
    {
        if (!inst.initCalled)
            return;

        inst.initCalled = false;
        if (!inst.destroyFn.valid())
            return;

        auto res = CallProtected(inst.destroyFn);
        if (!res.valid())
        {
            sol::error err = res;
            Log::Error(PeFormat("[Lua] destroy() error in node script '%s': %s", inst.path.c_str(), err.what()));
            inst.lastError = err.what();
        }
    }

    void ScriptSystem::RememberReconcileSnapshot(const Scene *scene)
    {
        if (!scene)
        {
            m_lastReconcileSceneGen = 0;
            m_lastReconcileScriptGen = UINT32_MAX;
            return;
        }
        m_lastReconcileSceneGen = scene->GetGeneration();
        m_lastReconcileScriptGen = scene->GetScriptAttachGeneration();
    }

    void ScriptSystem::ReconcileNodeInstances()
    {
        Scene *scene = GetActiveScene();
        if (!scene)
            return;

        uint32_t nodeCount = scene->GetNodeCount();

        // Remove instances whose handle is stale (scene reloaded / node deleted / script changed)
        for (auto it = m_nodeInstances.begin(); it != m_nodeInstances.end();)
        {
            bool valid = false;
            if (it->handle.IsValid(*scene))
            {
                uint32_t flags = scene->GetComponentFlags(it->handle.nodeId);
                if (flags & Component_Script)
                {
                    const std::string &currentPath = scene->GetNodeScriptPath(it->handle.nodeId);
                    if (MatchesNodeScriptPath(currentPath, *it))
                        valid = true;
                }
            }

            if (!valid)
            {
                DestroyNodeInstance(*it);
                PE_INFO("[ScriptSystem] Removing stale node instance '%s'", it->path.c_str());
                if (it->exposedRef != LUA_NOREF)
                    luaL_unref(m_lua.lua_state(), LUA_REGISTRYINDEX, it->exposedRef);
                it = m_nodeInstances.erase(it);
            }
            else
            {
                ++it;
            }
        }

        std::unordered_set<const NodeId *> existingNodeInstances;
        existingNodeInstances.reserve(m_nodeInstances.size());
        for (const auto &inst : m_nodeInstances)
            existingNodeInstances.insert(inst.handle.nodeId);

        // Create instances for nodes that have a script but no instance yet
        for (uint32_t i = 0; i < nodeCount; i++)
        {
            NodeId *node = scene->GetNodeId(i);
            uint32_t flags = scene->GetComponentFlags(node);
            if (!(flags & Component_Script))
                continue;

            const std::string &scriptPath = scene->GetNodeScriptPath(node);
            if (scriptPath.empty())
                continue;
            // Native scripts share scene references, but never enter the Lua loader.
            if (IsCppScriptPath(scriptPath))
                continue;

            if (existingNodeInstances.find(node) != existingNodeInstances.end())
                continue;

            m_nodeInstances.push_back(CreateNodeInstance(node, scriptPath));
            existingNodeInstances.insert(node);
        }

        RememberReconcileSnapshot(scene);
    }

    NodeScriptInstance *ScriptSystem::FindNodeInstance(const NodeId *node)
    {
        for (auto &inst : m_nodeInstances)
        {
            if (inst.handle.nodeId == node && node && inst.handle.nodeRevision == node->revision)
                return &inst;
        }
        return nullptr;
    }

    bool ScriptSystem::InvokeNodeRuntimeUiAction(NodeId *node,
                                                 const std::string &functionName,
                                                 const std::string &actionName,
                                                 const RuntimeUiWidgetState &state,
                                                 const std::string &screenId,
                                                 const std::string &widgetId)
    {
        if (!m_initialized || !node || functionName.empty())
            return false;
        // Authored-UI actions (button on_click etc.) are play-mode only in the editor:
        // clicking the UI while stopped must not run game logic such as scene navigation.
        // Always fires in the player (not an editor host).
        if (IsEditorHost() && !IsScriptPlayMode())
            return false;

        Scene *scene = GetActiveScene();
        if (!scene || !scene->IsNodeAlive(node))
            return false;

        ReconcileNodeInstances();
        NodeScriptInstance *inst = FindNodeInstance(node);
        if (!inst)
            return false;

        RefreshNodeInstanceBindings(*inst);
        InitializeNodeInstance(*inst);
        if (!inst->lastError.empty())
            return false;

        sol::function callback;
        sol::object hooksObj = RawGetLiteral(m_lua.lua_state(), inst->env, "__hooks");
        if (hooksObj.is<sol::table>())
        {
            sol::object hook = hooksObj.as<sol::table>()[functionName];
            if (hook.is<sol::function>())
                callback = hook.as<sol::function>();
        }
        if (!callback.valid())
        {
            sol::object fn = inst->env[functionName];
            if (fn.is<sol::function>())
                callback = fn.as<sol::function>();
        }

        if (!callback.valid())
        {
            PE_WARN("[Lua] Runtime UI action function '%s' not found in node script '%s'",
                    functionName.c_str(),
                    inst->sourcePath.c_str());
            return false;
        }

        sol::table event = m_lua.create_table();
        event["action"] = actionName.empty() ? "click" : actionName;
        event["screen"] = screenId;
        event["widget"] = widgetId;
        event["node"] = inst->handle;
        event["self"] = inst->handle;
        event["hovered"] = state.hovered;
        event["active"] = state.active;
        event["clicked"] = state.clicked;
        event["down"] = state.down;
        event["dragging"] = state.dragging;
        event["drag_started"] = state.dragStarted;
        event["drag_released"] = state.dragReleased;
        event["mouse_x"] = state.mouseX;
        event["mouse_y"] = state.mouseY;
        event["drag_delta_x"] = state.dragDeltaX;
        event["drag_delta_y"] = state.dragDeltaY;

        sol::table mouse = m_lua.create_table();
        mouse["x"] = state.mouseX;
        mouse["y"] = state.mouseY;
        event["mouse"] = mouse;

        sol::table dragDelta = m_lua.create_table();
        dragDelta["x"] = state.dragDeltaX;
        dragDelta["y"] = state.dragDeltaY;
        event["drag_delta"] = dragDelta;

        auto result = CallProtected(callback, event);
        if (!result.valid())
        {
            sol::error err = result;
            Log::Error(PeFormat("[Lua] Runtime UI action '%s' error in node script '%s': %s",
                                functionName.c_str(),
                                inst->path.c_str(),
                                err.what()));
            inst->lastError = err.what();
            return false;
        }
        return true;
    }

    NodeScriptInstance *ScriptSystem::GetOrCreateZoneInstance(std::vector<NodeScriptInstance> &store, NodeId *node, const std::string &path)
    {
        for (auto &inst : store)
        {
            if (inst.handle.nodeId == node && node && inst.handle.nodeRevision == node->revision)
            {
                if (MatchesNodeScriptPath(path, inst))
                    return &inst;
                // Zone's script path changed -> rebuild this instance in place.
                DestroyNodeInstance(inst);
                if (inst.exposedRef != LUA_NOREF)
                    luaL_unref(m_lua.lua_state(), LUA_REGISTRYINDEX, inst.exposedRef);
                inst = CreateNodeInstance(node, path);
                return &inst;
            }
        }
        store.push_back(CreateNodeInstance(node, path));
        return &store.back();
    }

    void ScriptSystem::InvokeNodeFunction(NodeId *node, const std::string &functionName)
    {
        // Script section: fire the zone's Script-section script (NodeTriggerZoneTag::scriptPath).
        Scene *scene = GetActiveScene();
        NodeTriggerZoneTag *z = (scene && scene->IsNodeAlive(node)) ? scene->GetTriggerZoneForNode(node) : nullptr;
        if (z)
            InvokeZoneScript(m_zoneScriptInstances, node, z->scriptPath, functionName);
    }

    void ScriptSystem::InvokeNodeFunctionForScript(NodeId *node, const std::string &scriptPath,
                                                   const std::string &functionName, NodeId *other)
    {
        // Physics section: fire an explicit script in the separate physics store so it never shares an
        // environment with the Script-section script.
        InvokeZoneScript(m_zonePhysicsScriptInstances, node, scriptPath, functionName, other);
    }

    void ScriptSystem::InvokeZoneScript(std::vector<NodeScriptInstance> &store, NodeId *node, const std::string &path,
                                        const std::string &functionName, NodeId *other)
    {
        if (!m_initialized || !node || functionName.empty() || path.empty())
            return;

        Scene *scene = GetActiveScene();
        if (!scene || !scene->IsNodeAlive(node))
            return;

        NodeScriptInstance *inst = GetOrCreateZoneInstance(store, node, path);
        if (!inst)
            return;

        RefreshNodeInstanceBindings(*inst);
        InitializeNodeInstance(*inst);
        if (!inst->lastError.empty())
            return;

        sol::object fn = inst->env[functionName];
        if (!fn.is<sol::function>())
            return; // optional hook — silently skip when the zone script doesn't define it

        // Second arg = the entering/exiting body handle for physics triggers (nil otherwise).
        sol::object otherObj = (other && scene->IsNodeAlive(other))
                                   ? sol::make_object(m_lua, scene->MakeHandle(other))
                                   : sol::object(sol::lua_nil);
        auto result = CallProtected(fn.as<sol::function>(), inst->handle, otherObj);
        if (!result.valid())
        {
            sol::error err = result;
            Log::Error(PeFormat("[Lua] Trigger function '%s' error in zone script '%s': %s",
                                functionName.c_str(),
                                inst->path.c_str(),
                                err.what()));
            inst->lastError = err.what();
        }
    }

    void ScriptSystem::CallInit(InitScope scope)
    {
        ReconcileNodeInstances();

        if (scope == InitScope::AllScripts)
        {
            const bool inEditor = IsEditorHost();
            const bool playMode = IsScriptPlayMode();
            for (auto &script : m_scripts)
            {
                if (script.lifecycle == ScriptLifecycle::PlayerOnly && inEditor && !playMode)
                    continue;
                if (script.lifecycle == ScriptLifecycle::EditorOnly && !inEditor)
                    continue;
                if (script.initFn.valid() && !HasNodeInstanceForPath(m_nodeInstances, script.path))
                {
                    auto result = CallProtected(script.initFn);
                    if (!result.valid())
                    {
                        sol::error err = result;
                        Log::Error(PeFormat("[Lua] init() error in '%s': %s", script.path.c_str(), err.what()));
                    }
                    else
                    {
                        script.initialized = true;
                    }
                }
            }
        }

        for (auto &inst : m_nodeInstances)
            InitializeNodeInstance(inst);
    }

    void ScriptSystem::OnAppBackgrounded()
    {
        for (auto &script : m_scripts)
        {
            if (!script.initialized || !script.backgroundFn.valid() || HasNodeInstanceForPath(m_nodeInstances, script.path))
                continue;

            auto result = CallProtected(script.backgroundFn);
            if (!result.valid())
            {
                sol::error err = result;
                Log::Error(PeFormat("[Lua] background() error in '%s': %s", script.path.c_str(), err.what()));
            }
        }

        for (auto &inst : m_nodeInstances)
        {
            if (!inst.initCalled || !inst.lastError.empty() || !inst.backgroundFn.valid() || !NodeInstanceRunsInPlayer(inst))
                continue;

            auto result = CallProtected(inst.backgroundFn);
            if (!result.valid())
            {
                sol::error err = result;
                Log::Error(PeFormat("[Lua] background() error in node script '%s': %s", inst.path.c_str(), err.what()));
                inst.lastError = err.what();
            }
        }
    }

    void ScriptSystem::OnPlayModeChanged(bool nowPlay)
    {
        if (!IsEditorHost())
            return;

        if (!nowPlay)
            m_cppScripts.StopPlay();

        for (auto &script : m_scripts)
        {
            if (script.lifecycle != ScriptLifecycle::PlayerOnly)
                continue;

            if (nowPlay && !script.initialized && script.initFn.valid() &&
                !HasNodeInstanceForPath(m_nodeInstances, script.path))
            {
                auto result = CallProtected(script.initFn);
                if (!result.valid())
                {
                    sol::error err = result;
                    Log::Error(PeFormat("[Lua] init() error in '%s': %s", script.path.c_str(), err.what()));
                }
                else
                {
                    script.initialized = true;
                }
            }
            else if (!nowPlay && script.initialized)
            {
                if (script.destroyFn.valid())
                {
                    auto result = CallProtected(script.destroyFn);
                    if (!result.valid())
                    {
                        sol::error err = result;
                        Log::Error(PeFormat("[Lua] destroy() error in '%s': %s", script.path.c_str(), err.what()));
                    }
                }
                script.initialized = false;
            }
        }

        // On Stop, tear down play-only node scripts; Editor/Both keep running while editing.
        if (!nowPlay)
            for (auto &inst : m_nodeInstances)
                if (!NodeInstanceRunsInEditor(inst))
                    DestroyNodeInstance(inst);
    }

    void ScriptSystem::SyncSceneScripts()
    {
        Scene *scene = GetActiveScene();
        const uint32_t gen = scene ? scene->GetGeneration() : UINT32_MAX;
        if (gen == m_sceneScriptGeneration)
            return; // active scene unchanged since the last sync
        m_sceneScriptGeneration = gen;

        // Tear down the previously-registered scene scripts (destroy if they were initialized),
        // then drop them. Action env cache is per-scene, so clear it too.
        for (auto &script : m_scripts)
        {
            if (script.fromScene && script.initialized && script.destroyFn.valid())
            {
                auto result = CallProtected(script.destroyFn);
                if (!result.valid())
                {
                    sol::error err = result;
                    Log::Error(PeFormat("[Lua] destroy() error in scene script '%s': %s", script.path.c_str(), err.what()));
                }
            }
        }
        m_scripts.erase(std::remove_if(m_scripts.begin(), m_scripts.end(),
                                       [](const ScriptEntry &s)
                                       { return s.fromScene; }),
                        m_scripts.end());
        m_actionEnvs.clear();

        if (!scene)
            return;

        // Register the new scene's on_play scripts as PlayerOnly entries. In the player (or when
        // already playing in the editor) they init immediately; in the editor authoring state they
        // wait for play-mode entry (OnPlayModeChanged) like any PlayerOnly script.
        const bool shouldInitNow = !IsEditorHost() || IsScriptPlayMode();
        for (const std::string &relPath : scene->GetScriptManifest().onPlay)
        {
            if (relPath.empty())
                continue;
            std::string absPath = ResolveProjectScriptPath(relPath);
            if (HasLoadedScriptPath(m_scripts, absPath))
                continue; // also loaded from a directory scan (e.g. Scripts/Player) — don't double-run

            sol::environment env(m_lua, sol::create, m_lua.globals());
            auto result = RunScriptFile(m_lua, absPath, env);
            if (!result.valid())
            {
                sol::error err = result;
                Log::Error(PeFormat("[Lua] scene on_play script error in '%s': %s", absPath.c_str(), err.what()));
                continue;
            }

            ScriptEntry entry;
            entry.path = absPath;
            entry.env = std::move(env);
            entry.lifecycle = ScriptLifecycle::PlayerOnly;
            entry.fromScene = true;
            CollectHooks(entry);
            CollectExposedVars(entry);

            if (shouldInitNow && entry.initFn.valid())
            {
                auto initResult = CallProtected(entry.initFn);
                if (!initResult.valid())
                {
                    sol::error err = initResult;
                    Log::Error(PeFormat("[Lua] init() error in scene script '%s': %s", absPath.c_str(), err.what()));
                }
                else
                {
                    entry.initialized = true;
                }
            }

            m_scripts.push_back(std::move(entry));
            PE_INFO("Loaded scene on_play script: %s", absPath.c_str());
        }
    }

    namespace
    {
        bool IsSceneSettingName(const std::string &name)
        {
            double number = 0.0;
            return SceneSettingString(name) || GetSceneSettingNumber(name, number);
        }

        // A scene setting as the exposed value's type; nil for a name that is not one.
        sol::object SceneSettingObject(lua_State *L, const ExposedVar &var)
        {
            if (const std::string *text = SceneSettingString(var.name))
                return sol::make_object(L, *text);
            if (double number = 0.0; GetSceneSettingNumber(var.name, number))
                return var.type == ExposedVar::Type::Bool ? sol::make_object(L, number != 0.0) : sol::make_object(L, number);
            return sol::lua_nil;
        }

        void SetSceneSettingObject(const ExposedVar &var, const sol::object &value)
        {
            if (std::string *text = SceneSettingString(var.name))
            {
                if (value.is<std::string>())
                    *text = value.as<std::string>();
            }
            else if (value.is<bool>()) // before number: sol2 booleans also satisfy is<double>()
            {
                SetSceneSettingNumber(var.name, value.as<bool>() ? 1.0 : 0.0);
            }
            else if (value.is<double>())
            {
                SetSceneSettingNumber(var.name, value.as<double>());
            }
        }
    } // namespace

    void ScriptSystem::SyncPipelineScript()
    {
        Scene *scene = GetActiveScene();
        if ((scene ? scene->GetGeneration() : UINT32_MAX) != m_pipelineSceneGeneration ||
            (!m_cppPipeline.empty() && m_cppScripts.ModuleLoads() != m_pipelineModuleLoads))
            LoadPipelineScript(false);
    }

    sol::object ScriptSystem::ExposePipelineValue(const ExposedVar &var, const sol::object &fallback)
    {
        if (std::none_of(m_pipelineVars.begin(), m_pipelineVars.end(), [&](const ExposedVar &v)
                         { return v.name == var.name; }))
        {
            m_pipelineVars.push_back(var);
            m_pipelineDefaults[var.name] = fallback;
        }
        lua_State *L = m_lua.lua_state();
        if (IsSceneSettingName(var.name))
        {
            if (m_pipelineApplyDefaults)
                SetSceneSettingObject(var, fallback);
            return SceneSettingObject(L, var);
        }
        const auto &values = Settings::Get<SceneSettings>().pipeline_values;
        if (const auto saved = values.find(var.name); saved != values.end())
        {
            if (const auto *flag = std::get_if<bool>(&saved->second); flag && var.type == ExposedVar::Type::Bool)
                return sol::make_object(L, *flag);
            if (const auto *number = std::get_if<double>(&saved->second); number && var.type == ExposedVar::Type::Number)
                return sol::make_object(L, *number);
            if (const auto *text = std::get_if<std::string>(&saved->second); text && var.type == ExposedVar::Type::String)
                return sol::make_object(L, *text);
        }
        return fallback;
    }

    void ScriptSystem::ExposeDefaultPipelineValues()
    {
        ScriptEntry base;
        base.env = sol::environment(m_lua, sol::create, m_lua.globals());
        const std::string path = Path::RuntimeAssetsPath() + kDefaultPipelineScript;
        if (auto result = RunScriptFile(m_lua, path, base.env); !result.valid())
        {
            sol::error err = result;
            Log::Error(PeFormat("[Lua] default pipeline script error in '%s': %s", path.c_str(), err.what()));
            return;
        }
        CollectExposedVars(base);
        lua_State *L = m_lua.lua_state();
        sol::object exposedObj = RawGetLiteral(L, base.env, "__exposed");
        if (!exposedObj.is<sol::table>())
            return;
        sol::table exposed = exposedObj.as<sol::table>();
        for (const ExposedVar &var : base.exposedVars)
        {
            const sol::object literal = exposed[var.name];
            ExposePipelineValue(var, literal);
        }
    }

    bool ScriptSystem::SwitchPipelineScript(const std::string &script)
    {
        auto &gs = Settings::Get<SceneSettings>();
        const PipelineSettingsSnapshot previous = CapturePipelineSettingsSnapshot();

        gs.pipeline_script = script;
        if (LoadPipelineScript(true))
            return true;

        Log::Error(PeFormat("[Pipeline] '%s' did not load; keeping '%s'",
                            script.c_str(),
                            previous.pipelineScript.empty() ? kDefaultPipelineScript : previous.pipelineScript.c_str()));
        RestorePipelineSettingsSnapshot(previous);
        LoadPipelineScript(false);
        return false;
    }

    bool ScriptSystem::LoadPipelineScript(bool applyScriptDefaults)
    {
        UnloadPipelineScript();
        Scene *scene = GetActiveScene();
        m_pipelineSceneGeneration = scene ? scene->GetGeneration() : UINT32_MAX;
        if (!scene)
            return true;

        bool loaded = true;

        // Values named after a scene setting: a loaded scene keeps its own, a newly picked script sets its
        // literals. The script's own values come back from pipeline_values (a new script starts from its literals).
        auto &gs = Settings::Get<SceneSettings>();
        if (applyScriptDefaults)
            gs.pipeline_values.clear();
        m_pipelineApplyDefaults = applyScriptDefaults;
        const std::string &script = gs.pipeline_script.empty() ? std::string(kDefaultPipelineScript) : gs.pipeline_script;
        if (IsCppScriptPath(script))
        {
            m_cppPipeline = script;
            m_pipelineModuleLoads = m_cppScripts.ModuleLoads();
            if (m_cppScripts.HasModule()) // without one it is created when the module loads
            {
                m_pipelineLoaded = true;
                loaded = m_cppScripts.CreatePipeline(script, &m_pipeline);
                if (!loaded)
                {
                    Log::Error(PeFormat("[CppScript] pipeline script '%s' is not a pipeline script in the game module", script.c_str()));
                    UnloadPipelineScript();
                    m_cppPipeline = script; // SyncPipelineScript retries it at the next module load
                    m_pipelineApplyDefaults = false;
                    return false;
                }

                PE_INFO("Loaded pipeline script: %s", script.c_str());
            }
        }
        else
        {
            const std::string path = Path::ResolveAsset(script);
            sol::environment env(m_lua, sol::create, m_lua.globals());
            SetLuaRenderPassOwner(&m_pipeline);
            auto result = RunScriptFile(m_lua, path, env);
            SetLuaRenderPassOwner(nullptr);
            if (!result.valid())
            {
                sol::error err = result;
                Log::Error(PeFormat("[Lua] pipeline script error in '%s': %s", path.c_str(), err.what()));
                UnloadPipelineScript();
                m_pipelineApplyDefaults = false;
                return false;
            }
            m_pipeline.path = path;
            m_pipeline.env = std::move(env);
            m_pipeline.lifecycle = ScriptLifecycle::Always;
            CollectHooks(m_pipeline);
            CollectExposedVars(m_pipeline);
            if (sol::object exposedObj = RawGetLiteral(m_lua.lua_state(), m_pipeline.env, "__exposed"); exposedObj.is<sol::table>())
            {
                sol::table exposed = exposedObj.as<sol::table>();
                for (const ExposedVar &var : m_pipeline.exposedVars)
                {
                    const sol::object literal = exposed[var.name];
                    exposed[var.name] = ExposePipelineValue(var, literal);
                }
            }
            m_pipelineLoaded = true;
            loaded = RunPipeline();
            if (!loaded)
            {
                UnloadPipelineScript();
                m_pipelineApplyDefaults = false;
                return false;
            }

            PE_INFO("Loaded pipeline script: %s", path.c_str());
        }
        m_pipelineApplyDefaults = false;
        std::sort(m_pipelineVars.begin(), m_pipelineVars.end(), [](const ExposedVar &a, const ExposedVar &b)
                  { return a.name < b.name; });
        return loaded;
    }

    bool ScriptSystem::RunPipeline()
    {
        if (!m_pipelineLoaded)
            return false;
        if (!m_cppPipeline.empty())
            return m_cppScripts.CreatePipeline(m_cppPipeline, &m_pipeline);
        if (!m_pipeline.initFn.valid())
            return true;
        SetLuaRenderPassOwner(&m_pipeline);
        auto result = CallProtected(m_pipeline.initFn);
        SetLuaRenderPassOwner(nullptr);
        if (!result.valid())
        {
            sol::error err = result;
            Log::Error(PeFormat("[Lua] init() error in pipeline script '%s': %s", m_pipeline.path.c_str(), err.what()));
            return false;
        }
        m_pipeline.initialized = true;
        return true;
    }

    void ScriptSystem::UnloadPipelineScript()
    {
        if (m_pipelineLoaded && m_pipeline.initialized && m_pipeline.destroyFn.valid())
        {
            auto result = CallProtected(m_pipeline.destroyFn);
            if (!result.valid())
            {
                sol::error err = result;
                Log::Error(PeFormat("[Lua] destroy() error in pipeline script '%s': %s", m_pipeline.path.c_str(), err.what()));
            }
        }
        m_cppScripts.DestroyPipeline();
        ClearScriptRenderPasses(&m_pipeline);
        ClearFullscreenPasses(&m_pipeline);
        m_pipeline = ScriptEntry{};
        m_cppPipeline.clear();
        m_pipelineVars.clear();
        m_pipelineDefaults.clear();
        m_pipelineLoaded = false;
    }

    sol::object ScriptSystem::GetPipelineValue(const ExposedVar &var)
    {
        if (!m_pipelineLoaded)
            return sol::lua_nil;
        lua_State *L = m_lua.lua_state();
        if (IsSceneSettingName(var.name))
            return SceneSettingObject(L, var);
        const auto defaults = m_pipelineDefaults.find(var.name);
        return ExposePipelineValue(var, defaults != m_pipelineDefaults.end() ? defaults->second : sol::object(sol::lua_nil));
    }

    void ScriptSystem::SetPipelineValue(const ExposedVar &var, const sol::object &value)
    {
        if (!m_pipelineLoaded)
            return;
        if (m_cppPipeline.empty())
            if (sol::object exposedObj = RawGetLiteral(m_lua.lua_state(), m_pipeline.env, "__exposed"); exposedObj.is<sol::table>())
                exposedObj.as<sol::table>()[var.name] = value;
        if (IsSceneSettingName(var.name))
        {
            SetSceneSettingObject(var, value);
            return;
        }
        auto &stored = Settings::Get<SceneSettings>().pipeline_values[var.name];
        if (value.is<bool>())
            stored = value.as<bool>();
        else if (value.is<double>())
            stored = value.as<double>();
        else if (value.is<std::string>())
            stored = value.as<std::string>();
        RunPipeline();
    }

    bool ScriptSystem::InvokeSceneAction(const std::string &id)
    {
        Scene *scene = GetActiveScene();
        if (!scene)
        {
            PE_WARN("[Lua] scene.run_action('%s'): no active scene", id.c_str());
            return false;
        }
        const SceneScriptAction *action = scene->GetScriptManifest().FindAction(id);
        if (!action)
        {
            Log::Error(PeFormat("[Lua] scene.run_action('%s'): no such action in scene manifest", id.c_str()));
            return false;
        }
        if (action->script.empty() || action->function.empty())
        {
            Log::Error(PeFormat("[Lua] scene.run_action('%s'): action missing script or function", id.c_str()));
            return false;
        }

        const std::string absPath = ResolveProjectScriptPath(action->script);
        auto it = m_actionEnvs.find(absPath);
        if (it == m_actionEnvs.end())
        {
            sol::environment env(m_lua, sol::create, m_lua.globals());
            auto result = RunScriptFile(m_lua, absPath, env);
            if (!result.valid())
            {
                sol::error err = result;
                Log::Error(PeFormat("[Lua] scene.run_action('%s'): script error in '%s': %s",
                                    id.c_str(), absPath.c_str(), err.what()));
                return false;
            }
            it = m_actionEnvs.emplace(absPath, std::move(env)).first;
        }

        // Look up the function in the action script's environment; fall back to a promoted global.
        sol::object fnObj = it->second[action->function];
        if (!fnObj.is<sol::function>())
            fnObj = m_lua.globals()[action->function];
        if (!fnObj.is<sol::function>())
        {
            Log::Error(PeFormat("[Lua] scene.run_action('%s'): function '%s' not found in '%s'",
                                id.c_str(), action->function.c_str(), absPath.c_str()));
            return false;
        }

        auto result = CallProtected(fnObj.as<sol::function>());
        if (!result.valid())
        {
            sol::error err = result;
            Log::Error(PeFormat("[Lua] scene.run_action('%s') error: %s", id.c_str(), err.what()));
            return false;
        }
        return true;
    }

    void ScriptSystem::AddPendingAsyncLoad(PendingAsyncLoad load)
    {
        m_pendingAsyncLoads.push_back(std::move(load));
    }

    void ScriptSystem::AddPendingSceneLoad(PendingSceneLoad load)
    {
        m_pendingSceneLoads.push_back(std::move(load));
    }

    void ScriptSystem::RegisterUpdateCallback(const std::string &id, sol::function fn, const std::string &mode)
    {
        if (id.empty())
        {
            PE_WARN("[Lua] script.on_update requires a non-empty id");
            return;
        }
        if (!fn.valid())
        {
            PE_WARN("[Lua] script.on_update('%s') requires a valid function", id.c_str());
            return;
        }

        const ScriptUpdateMode parsedMode = ParseScriptUpdateMode(mode);
        for (RegisteredScriptUpdate &registered : m_registeredUpdates)
        {
            if (registered.id == id)
            {
                registered.fn = std::move(fn);
                registered.mode = parsedMode;
                registered.disabled = false;
                return;
            }
        }

        RegisteredScriptUpdate registered{};
        registered.id = id;
        registered.fn = std::move(fn);
        registered.mode = parsedMode;
        m_registeredUpdates.push_back(std::move(registered));
    }

    void ScriptSystem::UnregisterUpdateCallback(const std::string &id)
    {
        m_registeredUpdates.erase(
            std::remove_if(m_registeredUpdates.begin(), m_registeredUpdates.end(),
                           [&id](const RegisteredScriptUpdate &registered)
                           { return registered.id == id; }),
            m_registeredUpdates.end());
    }

    void ScriptSystem::RunRegisteredUpdateCallbacks()
    {
        const bool playMode = IsScriptPlayMode();
        const bool paused = IsScriptPaused();

        std::vector<std::string> callbackIds;
        callbackIds.reserve(m_registeredUpdates.size());
        for (const RegisteredScriptUpdate &registered : m_registeredUpdates)
        {
            if (registered.disabled || !registered.fn.valid())
                continue;

            callbackIds.push_back(registered.id);
        }

        for (const std::string &id : callbackIds)
        {
            auto it = std::find_if(m_registeredUpdates.begin(), m_registeredUpdates.end(),
                                   [&id](const RegisteredScriptUpdate &registered)
                                   { return registered.id == id; });
            if (it == m_registeredUpdates.end() || it->disabled || !it->fn.valid())
                continue;

            const ScriptUpdateMode mode = it->mode;
            sol::function fn = it->fn;

            bool shouldRun = false;
            switch (mode)
            {
            case ScriptUpdateMode::Always:
                shouldRun = !playMode || !paused;
                break;
            case ScriptUpdateMode::Editor:
                shouldRun = !playMode;
                break;
            case ScriptUpdateMode::Play:
                shouldRun = playMode && !paused;
                break;
            }
            if (!shouldRun)
                continue;

            auto result = CallProtected(fn);
            if (!result.valid())
            {
                sol::error err = result;
                Log::Error(PeFormat("[Lua] script.on_update('%s', mode='%s') error: %s",
                                    id.c_str(), ScriptUpdateModeName(mode), err.what()));
                auto disableIt = std::find_if(m_registeredUpdates.begin(), m_registeredUpdates.end(),
                                              [&id](const RegisteredScriptUpdate &registered)
                                              { return registered.id == id; });
                if (disableIt != m_registeredUpdates.end())
                    disableIt->disabled = true;
            }
        }
    }

    void ScriptSystem::ProcessAsyncLoads()
    {
        struct CompletedLoad
        {
            ModelAsset *model;
            SceneNodeHandle handle;
            sol::function callback;
            std::shared_ptr<BatchLoadState> batchState;
            sol::function batchCallback;
            uint32_t sceneGeneration;
        };
        std::vector<CompletedLoad> completed;

        for (auto it = m_pendingAsyncLoads.begin(); it != m_pendingAsyncLoads.end();)
        {
            if (it->future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            {
                ++it;
                continue;
            }

            CompletedLoad c;
            c.model = it->future.get();
            c.callback = it->callback;
            c.batchState = it->batchState;
            c.batchCallback = it->batchCallback;
            c.sceneGeneration = it->sceneGeneration;
            completed.push_back(std::move(c));
            it = m_pendingAsyncLoads.erase(it);
        }

        if (completed.empty())
            return;

        Scene *scene = GetActiveScene();
        if (!scene)
            return;

        for (auto &c : completed)
        {
            if (!c.model)
                continue;

            // Discard if scene changed since request
            if (c.sceneGeneration != scene->GetGeneration())
            {
                delete c.model;
                c.model = nullptr;
                continue;
            }

            // GPU upload on main thread (textures were only decoded on the background thread)
#if defined(PE_ENABLE_ASSIMP)
            if (auto *assimp = dynamic_cast<ModelAssetAssimp *>(c.model))
                assimp->UploadGpu();
#endif

            c.handle = scene->AddModelDeferred(c.model);
        }

        // Callbacks
        for (auto &c : completed)
        {
            if (c.callback.valid())
            {
                sol::protected_function_result res;
                if (c.model)
                    res = CallProtected(c.callback, c.handle, sol::nil);
                else
                    res = CallProtected(c.callback, sol::nil, std::string("load failed or scene changed"));

                if (!res.valid())
                {
                    sol::error err = res;
                    Log::Error(PeFormat("[Lua] async callback error: %s", err.what()));
                }
            }

            if (c.batchState)
            {
                if (c.handle.nodeId)
                    c.batchState->models.push_back(c.handle);
                c.batchState->completed++;

                if (c.batchState->completed == c.batchState->total && c.batchCallback.valid())
                {
                    // Pass the models vector directly — sol::as_table wraps it with proper usertype info
                    auto res = CallProtected(c.batchCallback, sol::as_table(c.batchState->models));
                    if (!res.valid())
                    {
                        sol::error err = res;
                        Log::Error(PeFormat("[Lua] batch load callback error: %s", err.what()));
                    }
                }
            }
        }

        if (m_pendingAsyncLoads.empty())
            SetScriptModelLoading(false);
    }

    void ScriptSystem::ProcessSceneLoads()
    {
        if (m_pendingSceneLoads.empty())
            return;

        Scene *scene = GetActiveScene();
        if (!scene)
            return;

        for (auto it = m_pendingSceneLoads.begin(); it != m_pendingSceneLoads.end();)
        {
            if (it->future.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            {
                ++it;
                continue;
            }

            std::unique_ptr<ScenePreloadHandle> preload(it->future.get());

            if (it->sceneGeneration != scene->GetGeneration())
            {
                // Scene changed since request — discard
                if (it->callback.valid())
                {
                    auto res = CallProtected(it->callback, std::string("scene changed during load"));
                    if (!res.valid())
                    {
                        sol::error err = res;
                        Log::Error(PeFormat("[Lua] scene load callback error: %s", err.what()));
                    }
                }
                it = m_pendingSceneLoads.erase(it);
                continue;
            }

            LoadSceneApply(std::move(*preload));

            SetScriptModelLoading(false);

            if (it->callback.valid())
            {
                auto res = CallProtected(it->callback, sol::nil); // nil = no error
                if (!res.valid())
                {
                    sol::error err = res;
                    Log::Error(PeFormat("[Lua] scene load callback error: %s", err.what()));
                }
            }

            it = m_pendingSceneLoads.erase(it);
        }
    }

    void ScriptSystem::Update()
    {
        PE_PROFILE_SCOPE("Script System");

        if (IsEditorHost() && !IsScriptPlayMode() && !IsScriptViewportFocused())
            InputState::SetRelativeMouse(false);

        // Frame delta (seconds), forwarded as the first argument to every Lua
        // update()/update_editor() hook. These were previously called with no args, so
        // scripts' `function update(dt)` received nil and any `dt` arithmetic threw every
        // frame. Passing it here makes dt reliable engine-wide (no per-script workaround).
        // Play-mode dt honors SceneSettings::time_scale so `settings.set("time_scale", 0)`
        // freezes gameplay scripts + (via Scene/Anim/Particles) visuals without needing
        // engine.set_paused (which would also stop UI/console updates).
        const double realDt = FrameTimer::Instance().GetDelta();
        const double playScale = IsScriptPlayMode() ? static_cast<double>(Settings::Get<SceneSettings>().time_scale) : 1.0;
        const double dt = realDt * playScale;

        // Advance active tweens (tween.to + native camera focus) every frame,
        // in edit and play mode. Play-mode tweens follow time_scale.
        TickTweens(dt);

        // Process completed async model loads
        ProcessAsyncLoads();
        // Process completed async scene loads
        ProcessSceneLoads();

        // Periodically scan for new .lua files
        ScanForNewScripts();

        // Re-register the active scene's on_play scripts when the scene changes
        SyncSceneScripts();
        SyncPipelineScript();

        // Reconcile per-node script instances with the scene. Skip the full node
        // scan when script membership + scene identity are unchanged (ATH combat
        // creates hundreds of non-script nodes every second; those never bump the
        // script generation, so they no longer trigger a rescan).
        Scene *activeScene = GetActiveScene();
        const bool needReconcile = !activeScene || activeScene->GetGeneration() != m_lastReconcileSceneGen || activeScene->GetScriptAttachGeneration() != m_lastReconcileScriptGen;
        if (needReconcile)
            ReconcileNodeInstances();

        for (auto &inst : m_nodeInstances)
        {
            RefreshNodeInstanceBindings(inst);
            InitializeNodeInstance(inst);
        }

        // Skip file-level hooks for scripts that have per-node instances
        // (those hooks run per-node instead)
        auto isNodeScript = [this](const ScriptEntry &s) -> bool
        {
            return HasNodeInstanceForPath(m_nodeInstances, s.path);
        };

        RunRegisteredUpdateCallbacks();

        // update_editor() runs every frame when not in play mode,
        // so scripts can provide edit-mode behavior without entering play mode.
        if (!IsScriptPlayMode())
        {
            for (auto &script : m_scripts)
            {
                if (script.updateEditModeFn.valid() && !isNodeScript(script))
                {
                    auto result = CallProtected(script.updateEditModeFn, dt);
                    if (!result.valid())
                    {
                        sol::error err = result;
                        Log::Error(PeFormat("[Lua] update_editor() error in '%s': %s", script.path.c_str(), err.what()));
                    }
                }
            }
            for (auto &inst : m_nodeInstances)
            {
                if (!inst.lastError.empty())
                    continue;
                if (inst.updateEditModeFn.valid())
                {
                    auto result = CallProtected(inst.updateEditModeFn, dt);
                    if (!result.valid())
                    {
                        sol::error err = result;
                        Log::Error(PeFormat("[Lua] update_editor() error in node script '%s': %s", inst.path.c_str(), err.what()));
                        inst.lastError = err.what();
                    }
                }
                // Component_Script run mode Editor/Both also runs the regular update() while editing.
                if (inst.lastError.empty() && inst.updateFn.valid() && NodeInstanceRunsInEditor(inst))
                {
                    auto result = CallProtected(inst.updateFn, dt);
                    if (!result.valid())
                    {
                        sol::error err = result;
                        Log::Error(PeFormat("[Lua] update() error in node script '%s': %s", inst.path.c_str(), err.what()));
                        inst.lastError = err.what();
                    }
                }
            }
        }

        if (IsScriptPlayMode() && !IsScriptPaused())
        {
            // update() runs only in play mode.
            //
            // A script's update() may exit play mode mid-loop (e.g. play_controls.lua maps
            // Escape -> engine.set_play_mode(false), which synchronously runs
            // OnPlayModeChanged(false) and tears down the PlayerOnly scripts / node instances).
            // Re-check the flag every iteration so we stop dispatching update() the instant
            // play mode ends: continuing would (a) call update() on a just-destroyed script,
            // re-running its lazy init and corrupting persistent state that survives the
            // snapshot restore (breaking the next Play), and (b) update destroyed node
            // instances. IsScriptPlayMode() is the gate; pausing does not tear down, so we
            // don't break on a mid-loop pause.
            for (auto &script : m_scripts)
            {
                if (!IsScriptPlayMode())
                    break;
                if (script.updateFn.valid() && !isNodeScript(script))
                {
                    auto result = CallProtected(script.updateFn, dt);
                    if (!result.valid())
                    {
                        sol::error err = result;
                        Log::Error(PeFormat("[Lua] update() error in '%s': %s", script.path.c_str(), err.what()));
                    }
                }
            }
            for (auto &inst : m_nodeInstances)
            {
                if (!IsScriptPlayMode())
                    break;
                if (!inst.lastError.empty())
                    continue;
                if (inst.updateFn.valid() && NodeInstanceRunsInPlayer(inst))
                {
                    auto result = CallProtected(inst.updateFn, dt);
                    if (!result.valid())
                    {
                        sol::error err = result;
                        Log::Error(PeFormat("[Lua] update() error in node script '%s': %s", inst.path.c_str(), err.what()));
                        inst.lastError = err.what();
                    }
                }
            }
        }

        m_cppScripts.Update(dt);
    }

    void ScriptSystem::Destroy()
    {
        if (!m_initialized)
            return;

        m_cppScripts.Destroy();
        DestroyLua();
    }

    void ScriptSystem::DestroyLua()
    {
#if defined(PE_PLAYER_MCP)
        // Drop Lua-registered MCP tools before the Lua state dies so their sol handles never dangle
        // (on Reload, scripts re-register from init()). C++ scripts' tools survive with their scripts.
        AgentToolRegistry::Instance().ClearLua();
#endif

        for (auto &script : m_scripts)
        {
            if (script.destroyFn.valid() && !HasNodeInstanceForPath(m_nodeInstances, script.path))
            {
                auto result = CallProtected(script.destroyFn);
                if (!result.valid())
                {
                    sol::error err = result;
                    Log::Error(PeFormat("[Lua] destroy() error in '%s': %s", script.path.c_str(), err.what()));
                }
            }
        }

        for (auto &inst : m_nodeInstances)
            DestroyNodeInstance(inst);
        for (auto &inst : m_nodeInstances)
        {
            if (inst.exposedRef != LUA_NOREF)
                luaL_unref(m_lua.lua_state(), LUA_REGISTRYINDEX, inst.exposedRef);
        }
        m_nodeInstances.clear();

        for (auto &inst : m_zoneScriptInstances)
        {
            DestroyNodeInstance(inst);
            if (inst.exposedRef != LUA_NOREF)
                luaL_unref(m_lua.lua_state(), LUA_REGISTRYINDEX, inst.exposedRef);
        }
        m_zoneScriptInstances.clear();

        for (auto &inst : m_zonePhysicsScriptInstances)
        {
            DestroyNodeInstance(inst);
            if (inst.exposedRef != LUA_NOREF)
                luaL_unref(m_lua.lua_state(), LUA_REGISTRYINDEX, inst.exposedRef);
        }
        m_zonePhysicsScriptInstances.clear();

        // Wait for any pending async loads before destroying Lua state
        for (auto &load : m_pendingAsyncLoads)
            load.future.wait();
        m_pendingAsyncLoads.clear();

        // Wait for any pending async scene loads
        for (auto &load : m_pendingSceneLoads)
        {
            if (load.future.valid())
            {
                ScenePreloadHandle *p = load.future.get();
                delete p;
            }
        }
        m_pendingSceneLoads.clear();

        m_registeredUpdates.clear();
        m_scripts.clear();
        // Script render passes capture sol functions; release them before the state.
        UnloadPipelineScript();
        m_pipelineSceneGeneration = UINT32_MAX; // the reloaded state runs it again
        ClearFullscreenPasses(nullptr);
        SetCutaway({});
        ClearScriptRenderPasses();
        m_lua = sol::state();
        m_initialized = false;
    }

    void ScriptSystem::Reload()
    {
        // A Lua reload must not unload PhasmaGame or reset C++ script state.
        if (m_initialized)
            DestroyLua();
        Init(nullptr);
        CallInit();
    }

    void ScriptSystem::AddBindings(LuaBindingFunc func)
    {
        GetBindings().push_back(std::move(func));
    }

    std::vector<LuaBindingFunc> &ScriptSystem::GetBindings()
    {
        static std::vector<LuaBindingFunc> bindings;
        return bindings;
    }

    std::vector<std::string> ScriptSystem::ListLuaFunctions()
    {
        std::vector<std::string> functions;
        if (!m_initialized)
            return functions;

        lua_State *L = m_lua.lua_state();
        lua_getglobal(L, "_G");

        std::unordered_set<const void *> visitedTables;
        CollectLuaFunctions(L, -1, "", 3, functions, visitedTables);

        lua_pop(L, 1);

        std::sort(functions.begin(), functions.end());
        functions.erase(std::unique(functions.begin(), functions.end()), functions.end());
        return functions;
    }

    std::string ScriptSystem::ExecuteLua(const std::string &code)
    {
        if (!m_initialized)
            return "error: ScriptSystem not initialized";

        // Temporarily redirect pe_log output to capture buffer
        std::string captured;
        sol::function originalLog = m_lua["pe_log"];

        m_lua.set_function("pe_log", [&captured](const std::string &msg)
                           {
            if (!captured.empty()) captured += "\n";
            captured += msg; });

        auto result = m_lua.safe_script(code, sol::script_pass_on_error);

        // Restore original pe_log
        m_lua["pe_log"] = originalLog;

        if (!result.valid())
        {
            sol::error err = result;
            return "error: " + std::string(err.what());
        }

        // Append return value if any
        if (result.get_type() != sol::type::none && result.get_type() != sol::type::nil)
        {
            std::string retVal;
            try
            {
                sol::object obj = result;
                if (obj.is<std::string>())
                    retVal = obj.as<std::string>();
                else if (obj.is<double>())
                    retVal = std::to_string(obj.as<double>());
                else if (obj.is<bool>())
                    retVal = obj.as<bool>() ? "true" : "false";
                else
                    retVal = "(value)";
            }
            catch (...)
            {
                retVal = "(value)";
            }

            if (!captured.empty())
                captured += "\nreturn: " + retVal;
            else
                captured = retVal;
        }

        if (captured.empty())
            captured = "ok";

        return captured;
    }

    bool ScriptSystem::IsTestScriptPath(const std::string &path)
    {
        const std::string normalized = NormalizePath(path);
        return normalized.find("/tests/") != std::string::npos || normalized.find("\\tests\\") != std::string::npos;
    }

    std::vector<std::string> ScriptSystem::GetTestScriptPaths() const
    {
        std::vector<std::string> paths;
        const std::filesystem::path testsDir = std::filesystem::path(Path::Assets) / "Scripts" / "tests";
        if (!std::filesystem::exists(testsDir))
            return paths;

        for (const auto &file : std::filesystem::recursive_directory_iterator(testsDir))
        {
            if (file.path().extension() != ".lua")
                continue;

            const std::string filePath = NormalizePath(file.path().string());
            if (IsSupportTestScriptPath(filePath))
                continue;

            paths.push_back(filePath);
        }

        std::sort(paths.begin(), paths.end());
        return paths;
    }

    std::string ScriptSystem::RunScriptTests(const std::vector<std::string> &paths)
    {
        if (!m_initialized)
            return "error: ScriptSystem not initialized";
        if (paths.empty())
            return "No script tests found.";

        std::vector<std::string> normalizedPaths;
        normalizedPaths.reserve(paths.size());
        for (const auto &path : paths)
        {
            if (path.empty())
                continue;

            const std::string normalizedPath = NormalizePath(path);
            if (!std::filesystem::exists(normalizedPath))
                return "error: missing test script: " + normalizedPath;

            normalizedPaths.push_back(normalizedPath);
        }

        if (normalizedPaths.empty())
            return "No script tests found.";

        std::sort(normalizedPaths.begin(), normalizedPaths.end());
        normalizedPaths.erase(std::unique(normalizedPaths.begin(), normalizedPaths.end()), normalizedPaths.end());

        std::string captured;
        auto appendLine = [&captured](const std::string &line)
        {
            if (line.empty())
                return;
            if (!captured.empty())
                captured += "\n";
            captured += line;
        };

        sol::function originalLog = m_lua["pe_log"];
        sol::function originalWarn = m_lua["pe_warn"];
        sol::function originalError = m_lua["pe_error"];

        m_lua.set_function("pe_log", [&appendLine](const std::string &msg)
                           { appendLine(msg); });
        m_lua.set_function("pe_warn", [&appendLine](const std::string &msg)
                           { appendLine("[WARN] " + msg); });
        m_lua.set_function("pe_error", [&appendLine](const std::string &msg)
                           { appendLine("[ERROR] " + msg); });

        const auto restoreLogging = [&]()
        {
            m_lua["pe_log"] = originalLog;
            m_lua["pe_warn"] = originalWarn;
            m_lua["pe_error"] = originalError;
        };

        sol::environment env(m_lua, sol::create, m_lua.globals());

        const std::string supportPath = NormalizePath((std::filesystem::path(Path::Assets) / "Scripts" / "tests" / "test_utils.lua").string());
        if (std::filesystem::exists(supportPath))
        {
            auto supportResult = RunScriptFile(m_lua, supportPath, env);
            if (!supportResult.valid())
            {
                sol::error err = supportResult;
                restoreLogging();
                return "error: test_utils.lua: " + std::string(err.what());
            }
        }

        for (const auto &filePath : normalizedPaths)
        {
            auto loadResult = RunScriptFile(m_lua, filePath, env);
            if (!loadResult.valid())
            {
                sol::error err = loadResult;
                appendLine("error: " + filePath + ": " + std::string(err.what()));
                continue;
            }

            const std::string runnerName = MakeTestRunnerName(filePath);
            sol::object runnerObj = env[runnerName];
            if (!runnerObj.is<sol::function>())
                continue;

            auto runnerResult = CallProtected(runnerObj.as<sol::function>());
            if (!runnerResult.valid())
            {
                sol::error err = runnerResult;
                appendLine("error: " + runnerName + "(): " + std::string(err.what()));
            }
        }

        restoreLogging();

        if (captured.empty())
            captured = "ok";

        return captured;
    }

    void ScriptSystem::LoadScripts()
    {
        if (IsEditorHost())
        {
            const std::string &editorAssetsRoot = GetEditorScriptAssetsRoot();
            LoadScriptsFromDir(MakeScriptDir(editorAssetsRoot, "global"), ScriptLifecycle::EditorOnly);
            LoadScriptsFromDir(MakeScriptDir(editorAssetsRoot, "Editor"), ScriptLifecycle::EditorOnly);
        }

        LoadScriptsFromDir(MakeScriptDir(Path::Assets, "global"), ScriptLifecycle::Always);
        if (IsEditorHost())
            LoadScriptsFromDir(MakeScriptDir(Path::Assets, "Editor"), ScriptLifecycle::EditorOnly);
        // PlayerOnly scripts auto-load always (so their globals exist), but their init is
        // deferred to play-mode entry in the editor; in the player they fire as normal.
        LoadScriptsFromDir(MakeScriptDir(Path::Assets, "Player"), ScriptLifecycle::PlayerOnly);
    }

    void ScriptSystem::LoadScriptsFromDir(const std::string &dir, ScriptLifecycle lifecycle)
    {
        if (dir.empty())
            return;

        std::vector<std::string> scriptPaths;
        if (IsGamePackManagedAsset(dir))
        {
            for (const std::string &relative : ListGamePackAssets(dir))
            {
                if (std::filesystem::path(relative).extension() == ".lua")
                    scriptPaths.push_back(NormalizePath((std::filesystem::path(Path::Assets) / relative).string()));
            }
        }
        else if (std::filesystem::exists(dir))
        {
            for (const auto &file : std::filesystem::recursive_directory_iterator(dir))
            {
                if (file.path().extension() == ".lua")
                    scriptPaths.push_back(NormalizePath(file.path().string()));
            }
        }

        for (const std::string &filePath : scriptPaths)
        {
            if (HasLoadedScriptPath(m_scripts, filePath))
                continue;

            if (lifecycle == ScriptLifecycle::Always && !HasGamePackAsset(filePath) &&
                !ShouldLoadGlobalScript(filePath, filePath, true))
                continue;

            sol::environment env(m_lua, sol::create, m_lua.globals());

            auto result = RunScriptFile(m_lua, filePath, env);
            if (!result.valid())
            {
                sol::error err = result;
                Log::Error(PeFormat("[Lua] script error in '%s': %s", filePath.c_str(), err.what()));
                continue;
            }

            static const std::set<std::string> hookNames = {"init", "update", "update_editor", "destroy"};
            for (auto &[key, val] : env)
            {
                if (key.is<std::string>())
                {
                    std::string name = key.as<std::string>();
                    if (hookNames.find(name) != hookNames.end())
                        continue;
                    if (name.size() >= 2 && name[0] == '_' && name[1] == '_')
                        continue;
                    // Per-env LuaJIT _ENV mirror from RunScriptFile — not a real global export.
                    if (name == "_ENV")
                        continue;
                    sol::object existing = m_lua.globals().raw_get<sol::object>(name);
                    if (existing.valid() && existing.get_type() != sol::type::lua_nil)
                        PE_WARN("[Lua] global '%s' redefined by '%s'", name.c_str(), filePath.c_str());
                    m_lua.globals()[name] = val;
                }
            }

            ScriptEntry entry;
            entry.path = filePath;
            entry.env = std::move(env);
            entry.lifecycle = lifecycle;
            CollectHooks(entry);
            CollectExposedVars(entry);
            m_scripts.push_back(std::move(entry));

            PE_INFO("Loaded Lua script: %s", filePath.c_str());
        }
    }

    void ScriptSystem::ScanForNewScripts()
    {
        if (!FileWatcher::IsEnabled())
            return;

        // Scan every 2 seconds
        double dt = FrameTimer::Instance().GetDelta();
        m_scanTimer += dt;
        if (m_scanTimer < 2.0)
            return;
        m_scanTimer = 0.0;

        bool foundNew = false;
        std::vector<std::string> globalDirs;
        if (IsEditorHost())
            globalDirs.push_back(MakeScriptDir(GetEditorScriptAssetsRoot(), "global"));
        globalDirs.push_back(MakeScriptDir(Path::Assets, "global"));

        for (const std::string &globalDir : globalDirs)
        {
            if (globalDir.empty() || !std::filesystem::exists(globalDir))
                continue;

            for (auto &file : std::filesystem::recursive_directory_iterator(globalDir))
            {
                if (file.path().extension() != ".lua")
                    continue;

                std::string filePath = NormalizePath(file.path().string());
                if (!ShouldLoadGlobalScript(file.path(), filePath, false))
                    continue;

                if (!HasLoadedScriptPath(m_scripts, filePath))
                {
                    FileWatcher::Add(filePath, [](size_t fileEvent)
                                     {
                        EventSystem::PushEvent(fileEvent);
                        EventSystem::PushEvent(EventType::CompileScripts); });

                    foundNew = true;
                    PE_INFO("New Lua script detected: %s", filePath.c_str());
                }
            }
        }

        if (foundNew)
            Reload();
    }
} // namespace pe
