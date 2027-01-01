#include "CppScript.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Image.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/Shader.h"
#include "API/Surface.h"
#include "Base/EventSystem.h"
#include "Base/GamePack.h"
#include "Base/Log.h"
#include "Base/Path.h"
#include "Camera/Camera.h"
#include "Navigation/NavScriptApi.h"
#include "Particles/ParticleManager.h"
#include "Render/FullscreenPasses.h"
#include "RenderPasses/DepthPass.h" // the cutaway
#include "Render/ScriptRenderPasses.h"
#include "Render/SceneRendererHost.h"
#include "Scene/Material.h"
#include "Scene/Primitives.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Scene/SceneHost.h"
#include "Script/Bindings/Filesystem/FilesystemBindings.h"
#include "Script/Bindings/Material/MaterialBindings.h"
#include "Script/Bindings/Settings/SettingsBindings.h"
#include "Script/NativeScriptGuard.h"
#include "Script/NativeTrs.h"
#include "Script/ScriptRuntimeHooks.h"
#include "Script/Bindings/Input/InputState.h"
#include "Systems/AnimationSystem.h"
#if defined(PE_PLAYER_MCP)
#include "Agent/AgentToolRegistry.h"
#endif
#ifdef PE_AUDIO
#include "Systems/AudioSystem.h"
#endif
#include "UI/RuntimeUi.h"
#include <cmath>
#include <unordered_set>

#if defined(PE_PROJECT_NATIVE_STATIC)
extern "C" const phasma::ScriptModule *PhasmaGetScriptModule(uint32_t version) noexcept;
#endif

namespace pe
{
    namespace
    {
        template <class F>
        auto GuardApi(F &&call) noexcept -> decltype(call())
        {
            try
            {
                return call();
            }
            catch (...)
            {
                return {};
            }
        }

        // phasma::PresentMode / WindowMode order.
        constexpr PePresentMode kPresentModes[] = {PE_PRESENT_MODE_FIFO, PE_PRESENT_MODE_IMMEDIATE,
                                                   PE_PRESENT_MODE_MAILBOX, PE_PRESENT_MODE_FIFO_RELAXED};
        constexpr const char *kWindowModes[] = {"windowed", "borderless", "fullscreen"};

        bool ToAbiPresentMode(PePresentMode mode, phasma::PresentMode &out)
        {
            for (uint32_t i = 0; i < std::size(kPresentModes); ++i)
                if (kPresentModes[i] == mode)
                {
                    out = static_cast<phasma::PresentMode>(i);
                    return true;
                }
            return false;
        }

        bool Finite(phasma::Vec3 v)
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        // Runs fn on the audio system; false when the build has no audio (fn is never instantiated then).
        template <class Fn>
        uint32_t WithAudio(Fn &&fn)
        {
#ifdef PE_AUDIO
            if (AudioSystem *audio = GetGlobalSystem<AudioSystem>())
            {
                fn(*audio);
                return 1;
            }
#endif
            return 0;
        }

        // Rebuilds the local TRS, replacing rotation (degrees) or scale.
        void SetLocalTrs(Scene &scene, NodeId *node, const vec3 *rotationDegrees, const vec3 *scale)
        {
            scene.SetLocalMatrix(node, ReplaceTrs(scene.GetLocalMatrix(node), rotationDegrees, scale));
        }

        bool PlayTree(Scene &scene, AnimationSystem &animation, NodeId *node, const std::string &clip, bool loop, float fadeSeconds = 0.0f)
        {
            bool played = false;
            for (const auto &candidate : scene.GetAnimationClipsForNode(node))
                if (candidate.name == clip)
                {
                    animation.PlayAnimation(scene, node, clip, loop, fadeSeconds);
                    played = true;
                    break;
                }
            for (NodeId *child : scene.GetChildren(node))
                played |= PlayTree(scene, animation, child, clip, loop, fadeSeconds);
            return played;
        }

        bool PlayLayerTree(Scene &scene, AnimationSystem &animation, NodeId *node, const std::string &clip,
                           const std::vector<std::string> &bones, bool loop, float speed, const std::string &anchor = {}, float fadeSeconds = 0.0f)
        {
            bool played = false;
            for (const auto &candidate : scene.GetAnimationClipsForNode(node))
                if (candidate.name == clip)
                {
                    played |= animation.PlayLayer(scene, node, clip, bones, loop, speed, 0.0, anchor, fadeSeconds);
                    break;
                }
            for (NodeId *child : scene.GetChildren(node))
                played |= PlayLayerTree(scene, animation, child, clip, bones, loop, speed, anchor, fadeSeconds);
            return played;
        }

        bool LayerSpeedTree(Scene &scene, AnimationSystem &animation, NodeId *node, float speed)
        {
            bool any = animation.SetLayerSpeed(node, speed);
            for (NodeId *child : scene.GetChildren(node))
                any |= LayerSpeedTree(scene, animation, child, speed);
            return any;
        }

        bool StopLayerTree(Scene &scene, AnimationSystem &animation, NodeId *node)
        {
            bool any = animation.GetAnimationState(node) != nullptr;
            if (any)
                animation.StopLayer(scene, node);
            for (NodeId *child : scene.GetChildren(node))
                any |= StopLayerTree(scene, animation, child);
            return any;
        }

        // The first node of the tree, depth first, that animates (with `clip`, when one is named).
        NodeId *FirstAnimated(Scene &scene, AnimationSystem &animation, NodeId *node, const char *clip)
        {
            bool fits = animation.GetAnimationState(node) != nullptr;
            if (clip)
            {
                fits = false;
                for (const auto &candidate : scene.GetAnimationClipsForNode(node))
                    fits = fits || candidate.name == clip;
            }
            if (fits)
                return node;
            for (NodeId *child : scene.GetChildren(node))
                if (NodeId *found = FirstAnimated(scene, animation, child, clip))
                    return found;
            return nullptr;
        }

        // animation.play_layer's bone mask as one string: names separated by ',', none empty.
        bool ReadMask(const char *mask, std::vector<std::string> &bones)
        {
            if (!mask)
                return false;
            std::string_view rest(mask);
            while (!rest.empty())
            {
                const size_t comma = rest.find(',');
                std::string_view name = rest.substr(0, comma);
                while (!name.empty() && name.front() == ' ')
                    name.remove_prefix(1);
                while (!name.empty() && name.back() == ' ')
                    name.remove_suffix(1);
                if (name.empty())
                    return false;
                bones.emplace_back(name);
                if (comma == std::string_view::npos)
                    break;
                rest.remove_prefix(comma + 1);
            }
            return !bones.empty();
        }

        bool OwnedBy(const Scene &scene, const NodeId *light, const NodeId *node)
        {
            for (const NodeId *at = light; at; at = scene.GetParent(at))
                if (at == node)
                    return true;
            return false;
        }

        bool SetSpeedTree(Scene &scene, AnimationSystem &animation, NodeId *node, float speed)
        {
            bool animated = animation.GetAnimationState(node) != nullptr;
            animation.SetSpeed(node, speed);
            for (NodeId *child : scene.GetChildren(node))
                animated |= SetSpeedTree(scene, animation, child, speed);
            return animated;
        }

        bool GetClipDurationTree(Scene &scene, NodeId *node, const std::string &clip, float &seconds)
        {
            for (const auto &candidate : scene.GetAnimationClipsForNode(node))
                if (candidate.name == clip)
                {
                    seconds = candidate.duration / (candidate.ticksPerSecond > 0.0f ? candidate.ticksPerSecond : 25.0f);
                    return true;
                }
            for (NodeId *child : scene.GetChildren(node))
                if (GetClipDurationTree(scene, child, clip, seconds))
                    return true;
            return false;
        }

        NodeId *FindChildTree(Scene &scene, NodeId *node, const char *name)
        {
            if (scene.GetNodeName(node) == name)
                return node;
            for (NodeId *child : scene.GetChildren(node))
                if (NodeId *found = FindChildTree(scene, child, name))
                    return found;
            return nullptr;
        }

        void ScriptError(const char *name, uint32_t fault = 0)
        {
            if (!fault)
            {
                Log::Error(std::string("[CppScript] callback failed; instance disabled: ") + name);
                return;
            }
            char code[16];
            std::snprintf(code, sizeof(code), "0x%08X", fault);
            Log::Error(std::string("[CppScript] fault ") + code + " in " + name + "; instance disabled and its state leaked");
        }

        bool MatchesScript(const phasma::ScriptDesc &script, const std::string &path)
        {
            return MatchesCppScript(path, script.name, script.sourceFile);
        }

        // v25 profile scopes: names are interned (the profiler keeps them for a frame or more, past a
        // module reload), and the open count keeps an unmatched End off the engine's own scopes.
        struct ProfileNameHash
        {
            using is_transparent = void;
            size_t operator()(std::string_view name) const noexcept { return std::hash<std::string_view>{}(name); }
        };
        std::unordered_set<std::string, ProfileNameHash, std::equal_to<>> s_profileNames;
        uint32_t s_openProfileScopes = 0;

        void CloseScriptProfileScopes()
        {
            for (; s_openProfileScopes > 0; --s_openProfileScopes)
                Profiler::EndScope();
        }

        // v29 tools of one instance (0: every C++ tool), dropped before its state or module can go away.
        void DropTools(uint64_t owner)
        {
#if defined(PE_PLAYER_MCP)
            AgentToolRegistry::Instance().ClearNative(owner);
#else
            (void)owner;
#endif
        }
    } // namespace

    CppScriptSystem::~CppScriptSystem()
    {
        Destroy();
    }

    bool CppScriptSystem::LiveNode::operator()(const SceneNodeHandle &handle) const
    {
        Scene *scene = GetActiveScene();
        return scene && handle.IsValid(*scene);
    }

    phasma::Node CppScriptSystem::Handle(NodeId *node)
    {
        Scene *scene = GetActiveScene();
        if (!scene || !node || !scene->IsNodeAlive(node))
            return 0;
        return m_handles.Issue(node, scene->MakeHandle(node));
    }

    NodeId *CppScriptSystem::Resolve(phasma::Node handle)
    {
        const SceneNodeHandle *node = m_handles.Resolve(handle);
        return node ? node->nodeId : nullptr;
    }

    void CppScriptSystem::Init()
    {
        // ScriptSystem::Reload re-runs Init for Lua; the native module and its instances must survive that.
        if (m_initialized)
            return;
        m_initialized = true;
#if defined(PE_PROJECT_NATIVE_STATIC)
        if (m_module.StageLinked(PhasmaGetScriptModule(phasma::ScriptAbiVersion)))
            m_module.Commit();
        else
            Log::Error("[CppScript] linked module rejected: " + m_module.Error());
        m_loggedAttempts = m_module.Status().attempts;
#endif
        m_api = {phasma::ScriptAbiVersion, sizeof(phasma::ScriptApi), this,
                 [](void *, const char *message) noexcept
                 { try { if (message) Log::Info(std::string("[CppScript] ") + message); } catch (...) {} },
                 [](void *ctx, const char *name) noexcept -> phasma::Node
                 { return GuardApi([&]
                                   { Scene *scene = GetActiveScene(); return scene && name ? static_cast<CppScriptSystem *>(ctx)->Handle(scene->FindNodeByName(name)) : 0; }); },
                 [](void *ctx, const char *name, float size) noexcept -> phasma::Node
                 {
                     return GuardApi([&]() -> phasma::Node
                                     {
                         Scene *scene = GetActiveScene();
                         if (!scene || !name || !*name || !std::isfinite(size) || size <= 0.0f)
                             return 0;
                         NodeId *node = scene->CreateNode(name);
                         try { scene->AttachPrimitiveToNode(node, Primitives::CreateCube(size)); }
                         catch (...) { scene->DeleteNode(node); throw; }
                         return static_cast<CppScriptSystem *>(ctx)->Handle(node); });
                 },
                 [](void *ctx, phasma::Node node) noexcept -> uint32_t
                 { return GuardApi([&]() -> uint32_t
                                   { return static_cast<CppScriptSystem *>(ctx)->Resolve(node) != nullptr; }); },
                 [](void *ctx, phasma::Node handle, phasma::Vec3 *value) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node || !value) return 0;
                         const auto &pos = GetActiveScene()->GetLocalMatrix(node)[3];
                         *value = {pos.x, pos.y, pos.z};
                         return 1; });
                 },
                 [](void *ctx, phasma::Node handle, phasma::Vec3 value) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node || !std::isfinite(value.x) || !std::isfinite(value.y) || !std::isfinite(value.z)) return 0;
                         Scene *scene = GetActiveScene();
                         // Cameras own their transform and overwrite the node every frame.
                         if (Camera *camera = scene->GetCameraForNode(node))
                             camera->SetPosition(vec3(value.x, value.y, value.z));
                         mat4 matrix = scene->GetLocalMatrix(node);
                         matrix[3] = vec4(value.x, value.y, value.z, 1.0f);
                         scene->SetLocalMatrix(node, matrix);
                         return 1; });
                 },
                 [](void *, const char *name) noexcept -> uint32_t
                 { return GuardApi([&]() -> uint32_t
                                   { return InputState::IsKeyDown(name); }); },
                 [](void *ctx, const char *path) noexcept -> phasma::Node
                 {
                     PE_PROFILE_SCOPE("Script API Instantiate");
                     return GuardApi([&]() -> phasma::Node
                                     {
                         Scene *scene = GetActiveScene();
                         if (!scene || !path || !*path)
                             return 0;
                         std::filesystem::path resolved = path;
                         if (!AssetFileExists(resolved))
                             resolved = Path::ResolveAsset(path);
                         const SceneNodeHandle root = scene->InstantiatePrefab(resolved, nullptr);
                         return root.nodeId ? static_cast<CppScriptSystem *>(ctx)->Handle(root.nodeId) : 0; });
                 },
                 [](void *ctx, phasma::Node handle) noexcept -> uint32_t
                 {
                     PE_PROFILE_SCOPE("Script API Destroy");
                     return GuardApi([&]() -> uint32_t
                                     {
                         auto *self = static_cast<CppScriptSystem *>(ctx);
                         NodeId *node = self->Resolve(handle);
                         if (!node) return 0;
                         GetActiveScene()->DeleteNode(node);
                         self->m_handles.MarkStale(); // the whole subtree died
                         return 1; });
                 },
                 [](void *ctx, phasma::Node handle, phasma::Vec3 value) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node || !Finite(value)) return 0;
                         const vec3 rotation(value.x, value.y, value.z);
                         if (Camera *camera = GetActiveScene()->GetCameraForNode(node))
                             camera->SetEuler(glm::radians(rotation));
                         SetLocalTrs(*GetActiveScene(), node, &rotation, nullptr);
                         return 1; });
                 },
                 [](void *ctx, phasma::Node handle, phasma::Vec3 value) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node || !Finite(value) || value.x == 0.0f || value.y == 0.0f || value.z == 0.0f) return 0;
                         const vec3 scale(value.x, value.y, value.z);
                         SetLocalTrs(*GetActiveScene(), node, nullptr, &scale);
                         return 1; });
                 },
                 [](void *ctx, phasma::Node handle, const char *clip, uint32_t loop) noexcept -> uint32_t
                 {
                     PE_PROFILE_SCOPE("Script API Animation");
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         auto *animation = GetGlobalSystem<AnimationSystem>();
                         return node && clip && animation && PlayTree(*GetActiveScene(), *animation, node, clip, loop != 0); });
                 },
                 // UI calls run every frame: no active UI returns 0 without logging.
                 [](void *, const char *screen, uint32_t visible, uint32_t overlay) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         RuntimeUiSystem *ui = GetActiveRuntimeUi();
                         if (!ui || !screen || !*screen) return 0;
                         ui->SetScreenOverlay(screen, overlay != 0);
                         ui->SetScreenVisible(screen, visible != 0);
                         return 1; });
                 },
                 [](void *ctx, const char *screen, const char *id, const phasma::UiQuad *q) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         RuntimeUiSystem *ui = GetActiveRuntimeUi();
                         if (!ui || !screen || !*screen || !id || !*id || !q) return 0;
                         const auto color = [](phasma::Color c) { return RuntimeUiColor{c.r, c.g, c.b, c.a}; };
                         RuntimeUiQuadDesc d{};
                         d.label = q->label;
                         d.title = q->title;
                         d.subtitle = q->subtitle;
                         d.body = q->body;
                         d.footer = q->footer;
                         d.x = q->x;
                         d.y = q->y;
                         d.z = q->z;
                         d.width = q->width;
                         d.height = q->height;
                         d.fillColor = color(q->fill);
                         d.borderColor = color(q->border);
                         d.accentColor = color(q->accent);
                         d.textColor = color(q->textColor);
                         d.imageTint = color(q->imageTint);
                         d.backgroundImageTint = color(q->backgroundImageTint);
                         d.imageColorize = q->imageColorize;
                         d.useBackgroundTint = q->useBackgroundTint;
                         d.imageWhiten = q->imageWhiten;
                         d.cornerRadius = q->cornerRadius;
                         d.radialSegments = q->radialSegments;
                         d.radialFilled = q->radialFilled;
                         d.draggable = q->draggable;
                         d.selected = q->selected;
                         d.visible = q->visible;
                         d.bringToFront = q->bringToFront;
                         d.noInput = q->noInput;
                         d.fontScale = q->fontScale;
                         d.fit = q->fit;
                         d.textOffsetX = q->offsetX;
                         d.textOffsetY = q->offsetY;
                         d.textInsetRight = q->textInsetRight;
                         // Out-of-range enums from a module fall back to the defaults.
                         if (static_cast<uint32_t>(q->style) < static_cast<uint32_t>(RuntimeUiQuadVisualStyle::Count))
                             d.visualStyle = static_cast<RuntimeUiQuadVisualStyle>(q->style);
                         if (static_cast<uint32_t>(q->alignH) <= static_cast<uint32_t>(RuntimeUiTextAlignH::Right))
                             d.textAlignH = static_cast<RuntimeUiTextAlignH>(q->alignH);
                         if (static_cast<uint32_t>(q->alignV) <= static_cast<uint32_t>(RuntimeUiTextAlignV::Bottom))
                             d.textAlignV = static_cast<RuntimeUiTextAlignV>(q->alignV);
                         if (q->node)
                         {
                             NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(q->node);
                             if (!node) return 0;
                             GetActiveScene()->AddComponentFlag(node, Component_RuntimeUi);
                             d.node = node;
                         }
                         ui->SetQuad(screen, id, d, q->image ? q->image : "");
                         return 1; });
                 },
                 [](void *, const char *screen, const char *id) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         RuntimeUiSystem *ui = GetActiveRuntimeUi();
                         if (!ui || !screen || !id) return 0;
                         ui->RemoveWidget(screen, id);
                         return 1; });
                 },
                 [](void *, phasma::UiSurface *surface) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (!surface) return 0;
                         *surface = {};
                         RuntimeUiSystem *ui = GetActiveRuntimeUi();
                         if (!ui) return 0;
                         ui->GetFrameSurfaceSize(surface->width, surface->height);
                         surface->uiScale = ui->GetFrameUiScale();
                         surface->safeValid = ui->GetFrameSafeArea(surface->safeX, surface->safeY, surface->safeWidth, surface->safeHeight);
                         return surface->width > 0 && surface->height > 0; });
                 },
                 [](void *, const char *screen, const char *id, phasma::UiWidgetState *state) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (!state) return 0;
                         *state = {};
                         RuntimeUiSystem *ui = GetActiveRuntimeUi();
                         RuntimeUiWidgetState s{};
                         if (!ui || !screen || !id || !ui->GetWidgetState(screen, id, s)) return 0;
                         *state = {s.hovered, s.active, s.clicked, s.rightClicked, s.down, s.dragging, s.dragStarted,
                                   s.dragReleased, s.mouseX, s.mouseY, s.dragDeltaX, s.dragDeltaY};
                         return 1; });
                 },
                 [](void *) noexcept -> uint32_t
                 { return GuardApi([]() -> uint32_t
                                   { return InputState::IsLeftMouseDown(); }); },
                 [](void *ctx, phasma::Node handle, float speed) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         auto *animation = GetGlobalSystem<AnimationSystem>();
                         return node && std::isfinite(speed) && animation && SetSpeedTree(*GetActiveScene(), *animation, node, speed); });
                 },
                 [](void *ctx, phasma::Node handle, const char *clip, float *out) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         return node && clip && out && GetClipDurationTree(*GetActiveScene(), node, clip, *out); });
                 },
                 [](void *ctx, phasma::Node handle, uint32_t visible) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node) return 0;
                         GetActiveScene()->SetNodeRenderVisible(node, visible != 0);
                         return 1; });
                 },
                 [](void *ctx, phasma::Node handle, const char *boneName, phasma::Vec3 *out) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node || !boneName || !out) return 0;
                         Scene *scene = GetActiveScene();
                         // Same math as Lua animation.get_bone_position.
                         const auto &skeleton = scene->GetSkeletonForNode(node);
                         const int bone = skeleton.GetBoneIndex(boneName);
                         const auto &matrices = scene->GetNodeRuntime(node).jointMatrices;
                         if (bone < 0 || bone >= static_cast<int>(matrices.size())) return 0;
                         const vec3 p((matrices[bone] * glm::inverse(skeleton.bones[bone].offsetMatrix))[3]);
                         *out = {p.x, p.y, p.z};
                         return 1; });
                 },
                 [](void *ctx, phasma::Node handle, const char *name) noexcept -> phasma::Node
                 {
                     return GuardApi([&]() -> phasma::Node
                                     {
                         auto *self = static_cast<CppScriptSystem *>(ctx);
                         NodeId *root = self->Resolve(handle);
                         if (!root || !name || !*name) return 0;
                         return self->Handle(FindChildTree(*GetActiveScene(), root, name)); });
                 },
                 [](void *ctx, const char *name, float radius) noexcept -> phasma::Node
                 {
                     return GuardApi([&]() -> phasma::Node
                                     {
                         Scene *scene = GetActiveScene();
                         if (!scene || !name || !*name || !std::isfinite(radius) || radius <= 0.0f)
                             return 0;
                         NodeId *node = scene->CreateNode(name);
                         try { scene->AttachPrimitiveToNode(node, Primitives::CreateSphere(radius)); }
                         catch (...) { scene->DeleteNode(node); throw; }
                         return static_cast<CppScriptSystem *>(ctx)->Handle(node); });
                 },
                 [](void *ctx, phasma::Node handle, phasma::Color base, phasma::Vec3 emissive) noexcept -> uint32_t
                 {
                     PE_PROFILE_SCOPE("Script API Material Color");
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node || !Finite({base.r, base.g, base.b}) || !std::isfinite(base.a) || !Finite(emissive)) return 0;
                         Scene *scene = GetActiveScene();
                         const int meshIdx = scene->GetMeshRef(node);
                         if (meshIdx < 0) return 0;
                         // Same path as Lua material.set: a per-mesh instance over the shared material.
                         Mesh &mesh = scene->GetMesh(meshIdx);
                         if (!mesh.material) return 0;
                         MaterialInstance *inst = mesh.materialInstance ? mesh.materialInstance : scene->CreateMaterialInstance(mesh);
                         if (!inst) return 0;
                         const bool baseChanged = inst->SetBaseColorFactor(vec4(base.r, base.g, base.b, base.a));
                         if (inst->SetEmissiveFactor(vec3(emissive.x, emissive.y, emissive.z)) || baseChanged) scene->SetMaterialDirty(mesh);
                         return 1; });
                 },
                 [](void *, const char *clip) noexcept -> uint32_t
                 {
                     PE_PROFILE_SCOPE("Script API Sound");
                     return GuardApi([&]() -> uint32_t
                                     { return clip && *clip ? WithAudio([&](auto &audio)
                                                                        { audio.PlaySound(clip); })
                                                            : 0; });
                 },
                 [](void *, const char *clip) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     { return clip && *clip ? WithAudio([&](auto &audio)
                                                                        { audio.PlayMusic(clip); })
                                                            : 0; });
                 },
                 [](void *) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     { return WithAudio([](auto &audio)
                                                        { audio.StopMusic(); }); });
                 },
                 [](void *, const char *name, char *out, uint32_t capacity) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (!name || !out || capacity == 0) return 0;
                         out[0] = '\0';
                         const std::optional<std::string> value = ReadScriptLaunchOption(name);
                         if (!value || value->size() >= capacity) return 0;
                         std::memcpy(out, value->c_str(), value->size() + 1);
                         return 1; });
                 },
                 [](void *ctx, const phasma::ParticleBurst *b) noexcept -> uint32_t
                 {
                     PE_PROFILE_SCOPE("Script API Particles");
                     return GuardApi([&]() -> uint32_t
                                     {
                         Scene *scene = GetActiveScene();
                         ParticleManager *pm = scene ? scene->GetParticleManager() : nullptr;
                         if (!pm || !b || !Finite(b->position) || !Finite(b->velocity) || !Finite(b->gravity))
                             return 0;
                         const float scalars[] = {b->sizeMin, b->sizeMax, b->lifeMin, b->lifeMax, b->spawnRadius,
                                                  b->noiseStrength, b->drag, b->cleanupDelay, b->colorStart.r,
                                                  b->colorStart.g, b->colorStart.b, b->colorStart.a, b->colorEnd.r,
                                                  b->colorEnd.g, b->colorEnd.b, b->colorEnd.a};
                         for (float f : scalars)
                             if (!std::isfinite(f)) return 0;
                         // particles.emit_burst: the preset, then each field that is set.
                         ParticleBurstDesc desc{};
                         if (b->preset) ParticleManager::FillBurstPreset(b->preset, desc);
                         desc.position = vec3(b->position.x, b->position.y, b->position.z);
                         const uint32_t set = b->set;
                         if (set & phasma::BurstCount) desc.count = b->count;
                         if (set & phasma::BurstSizeMin) desc.sizeMin = b->sizeMin;
                         if (set & phasma::BurstSizeMax) desc.sizeMax = b->sizeMax;
                         if (set & phasma::BurstLifeMin) desc.lifeMin = b->lifeMin;
                         if (set & phasma::BurstLifeMax) desc.lifeMax = b->lifeMax;
                         if (set & phasma::BurstSpawnRadius) desc.spawnRadius = b->spawnRadius;
                         if (set & phasma::BurstNoise) desc.noiseStrength = b->noiseStrength;
                         if (set & phasma::BurstDrag) desc.drag = b->drag;
                         if (set & phasma::BurstCleanupDelay) desc.cleanupDelay = b->cleanupDelay;
                         if (set & phasma::BurstVelocity) desc.velocity = vec3(b->velocity.x, b->velocity.y, b->velocity.z);
                         if (set & phasma::BurstGravity) desc.gravity = vec3(b->gravity.x, b->gravity.y, b->gravity.z);
                         if (set & phasma::BurstColorStart)
                             desc.colorStart = vec4(b->colorStart.r, b->colorStart.g, b->colorStart.b, b->colorStart.a);
                         if (set & phasma::BurstColorEnd)
                             desc.colorEnd = vec4(b->colorEnd.r, b->colorEnd.g, b->colorEnd.b, b->colorEnd.a);
                         if (set & phasma::BurstStretch)
                         {
                             const auto *module = static_cast<CppScriptSystem *>(ctx)->m_module.Active();
                             if (!module || module->version < 24) return 0;
                             if (b->size < sizeof(phasma::ParticleBurst) || !std::isfinite(b->stretch) || b->stretch < 0.f) return 0;
                             desc.stretch = b->stretch;
                         }
                         return pm->EmitBurst(desc) >= 0; });
                 },
                 [](void *ctx, phasma::Node handle, const char *type) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node || !type) return 0;
                         Scene *scene = GetActiveScene();
                         return SetNodeRenderTypeByName(scene, node, scene->GetMeshRef(node), type); });
                 },
                 [](void *, const char *path, char *out, uint32_t capacity, uint32_t *size) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (size) *size = 0;
                         if (!path || !size) return 0;
                         const std::optional<std::string> content = ReadAssetsFile(path);
                         if (!content || content->empty() || content->size() > UINT32_MAX) return 0;
                         *size = static_cast<uint32_t>(content->size());
                         if (!out || content->size() > capacity) return 0;
                         std::memcpy(out, content->data(), content->size());
                         return 1; });
                 },
                 [](void *, const char *path, const char *data, uint32_t size) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     { return path && data && WriteAssetsFile(path, std::string_view(data, size), false) ? 1u : 0u; });
                 },
                 [](void *ctx, const char *name, float majorRadius, float minorRadius, uint32_t majorSegments,
                    uint32_t minorSegments) noexcept -> phasma::Node
                 {
                     return GuardApi([&]() -> phasma::Node
                                     {
                         Scene *scene = GetActiveScene();
                         if (!scene || !name || !*name || !std::isfinite(majorRadius) || !std::isfinite(minorRadius) ||
                             majorRadius <= 0.0f || minorRadius <= 0.0f || majorSegments < 3 || minorSegments < 3 ||
                             majorSegments > 512 || minorSegments > 512)
                             return 0;
                         NodeId *node = scene->CreateNode(name);
                         try
                         {
                             scene->AttachPrimitiveToNode(node, Primitives::CreateTorus(majorRadius, minorRadius,
                                                                                        static_cast<int>(majorSegments),
                                                                                        static_cast<int>(minorSegments)));
                         }
                         catch (...)
                         {
                             scene->DeleteNode(node);
                             throw;
                         }
                         return static_cast<CppScriptSystem *>(ctx)->Handle(node); });
                 },
                 [](void *ctx, const char *name, const phasma::FullscreenPass *pass) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (!name || !*name || !pass || !pass->shader || !*pass->shader ||
                             !std::isfinite(pass->thicknessAt1080) || !std::isfinite(pass->minThickness))
                             return 0;
                         for (float f : pass->params)
                             if (!std::isfinite(f)) return 0;
                         return static_cast<CppScriptSystem *>(ctx)->AddFullscreenPass(name, *pass); });
                 },
                 [](void *ctx, const char *name) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (!name || !*name) return 0;
                         return static_cast<CppScriptSystem *>(ctx)->RemoveFullscreenPass(name); });
                 },
                 [](void *, phasma::AudioBus bus, float value) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (static_cast<uint32_t>(bus) > static_cast<uint32_t>(phasma::AudioBus::Ambient) ||
                             !std::isfinite(value))
                             return 0;
                         value = std::clamp(value, 0.0f, 1.0f);
                         return WithAudio([&](auto &audio)
                                          {
                             switch (bus)
                             {
                             case phasma::AudioBus::Master: audio.SetMasterVolume(value); break;
                             case phasma::AudioBus::Music: audio.SetMusicVolume(value); break;
                             case phasma::AudioBus::Sfx: audio.SetSFXVolume(value); break;
                             case phasma::AudioBus::Ambient: audio.SetAmbientVolume(value); break;
                             } }); });
                 },
                 [](void *, phasma::AudioBus bus, float *value) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (!value || static_cast<uint32_t>(bus) > static_cast<uint32_t>(phasma::AudioBus::Ambient))
                             return 0;
                         return WithAudio([&](auto &audio)
                                          {
                             const float volumes[] = {audio.GetMasterVolume(), audio.GetMusicVolume(),
                                                      audio.GetSFXVolume(), audio.GetAmbientVolume()};
                             *value = volumes[static_cast<uint32_t>(bus)]; }); });
                 },
                 [](void *, phasma::UiStyle style, const char *image) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         RuntimeUiSystem *ui = GetActiveRuntimeUi();
                         if (!ui || !image ||
                             static_cast<uint32_t>(style) >= static_cast<uint32_t>(RuntimeUiQuadVisualStyle::Count))
                             return 0;
                         ui->SetStyleBackground(static_cast<RuntimeUiQuadVisualStyle>(style), image);
                         return 1; });
                 },
                 [](void *ctx, phasma::Node handle, const phasma::NodeUi *in) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         NodeRuntimeUiTag *ui = node ? GetActiveScene()->GetRuntimeUiComponent(node) : nullptr;
                         if (!ui || !in) return 0;
                         const phasma::NodeUi &u = *in;
                         const auto has = [&](uint32_t bit) { return (u.set & bit) != 0; };
                         const auto finite = [](const phasma::Color &c)
                         { return std::isfinite(c.r) && std::isfinite(c.g) && std::isfinite(c.b) && std::isfinite(c.a); };
                         // Validate everything first so a refused call changes nothing.
                         const struct { uint32_t bit; const char *text; } strings[] = {
                             {phasma::NodeUiBody, u.body},       {phasma::NodeUiTitle, u.title},
                             {phasma::NodeUiSubtitle, u.subtitle}, {phasma::NodeUiFooter, u.footer},
                             {phasma::NodeUiLabel, u.label},     {phasma::NodeUiImage, u.image}};
                         for (const auto &s : strings)
                             if (has(s.bit) && !s.text) return 0;
                         const struct { uint32_t bit; const phasma::Color *color; vec4 *dst; } colors[] = {
                             {phasma::NodeUiFill, &u.fill, &ui->fillColor},
                             {phasma::NodeUiBorder, &u.border, &ui->borderColor},
                             {phasma::NodeUiAccent, &u.accent, &ui->accentColor},
                             {phasma::NodeUiTextColor, &u.textColor, &ui->textColor},
                             {phasma::NodeUiImageTint, &u.imageTint, &ui->imageTint},
                             {phasma::NodeUiBackgroundImageTint, &u.backgroundImageTint, &ui->backgroundImageTint}};
                         for (const auto &c : colors)
                             if (has(c.bit) && !finite(*c.color)) return 0;
                         if ((has(phasma::NodeUiFontScale) && !std::isfinite(u.fontScale)) ||
                             (has(phasma::NodeUiImageWhiten) && !std::isfinite(u.imageWhiten)) ||
                             (has(phasma::NodeUiOffset) && !(std::isfinite(u.offsetX) && std::isfinite(u.offsetY))) ||
                             (has(phasma::NodeUiAlignH) && static_cast<uint32_t>(u.alignH) > 3u) ||
                             (has(phasma::NodeUiAlignV) && static_cast<uint32_t>(u.alignV) > 3u))
                             return 0;
                         if (has(phasma::NodeUiBody)) ui->body = u.body;
                         if (has(phasma::NodeUiTitle)) ui->title = u.title;
                         if (has(phasma::NodeUiSubtitle)) ui->subtitle = u.subtitle;
                         if (has(phasma::NodeUiFooter)) ui->footer = u.footer;
                         if (has(phasma::NodeUiLabel)) ui->label = u.label;
                         if (has(phasma::NodeUiImage)) ui->imagePath = u.image;
                         for (const auto &c : colors)
                             if (has(c.bit)) *c.dst = vec4(c.color->r, c.color->g, c.color->b, c.color->a);
                         if (has(phasma::NodeUiFontScale)) ui->fontScale = u.fontScale;
                         if (has(phasma::NodeUiImageWhiten)) ui->imageWhiten = std::clamp(u.imageWhiten, -1.0f, 1.0f);
                         if (has(phasma::NodeUiAlignH)) ui->textAlignH = static_cast<uint8_t>(u.alignH);
                         if (has(phasma::NodeUiAlignV)) ui->textAlignV = static_cast<uint8_t>(u.alignV);
                         if (has(phasma::NodeUiOffset)) ui->textOffset = vec2(u.offsetX, u.offsetY);
                         if (has(phasma::NodeUiVisible)) ui->visible = u.visible;
                         if (has(phasma::NodeUiNoInput)) ui->noInput = u.noInput;
                         if (has(phasma::NodeUiUseBackgroundTint)) ui->useBackgroundTint = u.useBackgroundTint;
                         return 1; });
                 },
                 [](void *ctx, phasma::Node handle, uint32_t enabled) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node) return 0;
                         GetActiveScene()->SetNodeEnabled(node, enabled != 0);
                         return 1; });
                 },
                 [](void *ctx, phasma::Node handle) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         return node && GetActiveScene()->IsNodeEnabled(node) ? 1u : 0u; });
                 },
                 [](void *ctx, phasma::Node handle, phasma::UiRect *rect) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         RuntimeUiSystem *ui = GetActiveRuntimeUi();
                         if (!node || !rect || !ui) return 0;
                         float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
                         if (!ui->GetNodeRect(node, x, y, w, h)) return 0;
                         *rect = {x, y, w, h};
                         return 1; });
                 },
                 [](void *ctx, phasma::Node handle, phasma::Vec3 *scale) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node || !scale) return 0;
                         const mat4 m = GetActiveScene()->GetLocalMatrix(node);
                         *scale = {glm::length(vec3(m[0])), glm::length(vec3(m[1])), glm::length(vec3(m[2]))};
                         return 1; });
                 },
                 [](void *, const char *name, double *value) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     { return name && value && GetSceneSettingNumber(name, *value) ? 1u : 0u; });
                 },
                 [](void *, const char *name, double value) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     { return name && SetSceneSettingNumber(name, value) ? 1u : 0u; });
                 },
                 [](void *, phasma::PresentMode *mode) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         Surface *surface = RHII.GetSurface();
                         return mode && surface && ToAbiPresentMode(surface->GetPresentMode(), *mode) ? 1u : 0u; });
                 },
                 [](void *, phasma::PresentMode mode, phasma::PresentMode *applied) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         const uint32_t i = static_cast<uint32_t>(mode);
                         if (!applied || i >= std::size(kPresentModes)) return 0;
                         const std::optional<PePresentMode> effective = RequestPresentModeChange(kPresentModes[i]);
                         return effective && ToAbiPresentMode(*effective, *applied) ? 1u : 0u; });
                 },
                 [](void *, phasma::WindowMode *mode) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (!mode) return 0;
                         const std::string_view token = GetWindowModeToken();
                         for (uint32_t i = 0; i < std::size(kWindowModes); ++i)
                             if (token == kWindowModes[i])
                             {
                                 *mode = static_cast<phasma::WindowMode>(i);
                                 return 1;
                             }
                         return 0; });
                 },
                 [](void *, phasma::WindowMode mode) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         const uint32_t i = static_cast<uint32_t>(mode);
                         return i < std::size(kWindowModes) && SetWindowModeToken(kWindowModes[i]) ? 1u : 0u; });
                 },
                 [](void *, float *scale) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         RuntimeUiSystem *ui = GetActiveRuntimeUi();
                         if (!ui || !scale) return 0;
                         *scale = ui->GetTextScale();
                         return 1; });
                 },
                 [](void *, float scale) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         RuntimeUiSystem *ui = GetActiveRuntimeUi();
                         if (!ui || !std::isfinite(scale)) return 0;
                         ui->SetTextScale(scale);
                         return 1; });
                 },
                 [](void *, double *seconds) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (!seconds) return 0;
                         *seconds = FrameTimer::Instance().GetDelta();
                         return 1; });
                 },
                 [](void *ctx, const char *name) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (!name || !*name) return 0;
                         static_cast<CppScriptSystem *>(ctx)->m_pendingScene = name;
                         return 1; });
                 },
                 [](void *) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         // Lua's quit button (on_quit_app): the editor and the Player leave play mode (the Player
                         // then exits); outside play mode the engine quits.
                         if (IsScriptPlayMode())
                             SetScriptPlayMode(false);
                         else
                             EventSystem::PushEvent(EventType::Quit);
                         return 1; });
                 },
                 [](void *, float *x, float *y) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (!x || !y) return 0;
                         const InputState::MouseDelta wheel = InputState::GetMouseWheel();
                         *x = static_cast<float>(wheel.x);
                         *y = static_cast<float>(wheel.y);
                         return 1; });
                 },
                 [](void *, float *x, float *y) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (!x || !y) return 0;
                         const InputState::MouseDelta p = InputState::GetMousePosition();
                         *x = static_cast<float>(p.x);
                         *y = static_cast<float>(p.y);
                         return 1; });
                 },
                 [](void *, uint32_t *width, uint32_t *height) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (!width || !height) return 0;
                         int w = 0, h = 0;
                         GetWindowSize(w, h);
                         *width = static_cast<uint32_t>(std::max(0, w));
                         *height = static_cast<uint32_t>(std::max(0, h));
                         return 1; });
                 },
                 [](void *ctx, phasma::Node handle, const char *clip, const char *mask, uint32_t loop,
                    float speed) noexcept -> uint32_t
                 {
                     PE_PROFILE_SCOPE("Script API Animation");
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         auto *animation = GetGlobalSystem<AnimationSystem>();
                         std::vector<std::string> bones;
                         if (!node || !clip || !animation || !std::isfinite(speed) || !ReadMask(mask, bones)) return 0;
                         return PlayLayerTree(*GetActiveScene(), *animation, node, clip, bones, loop != 0, speed); });
                 },
                 [](void *ctx, phasma::Node handle, float speed) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         auto *animation = GetGlobalSystem<AnimationSystem>();
                         return node && animation && std::isfinite(speed) &&
                                LayerSpeedTree(*GetActiveScene(), *animation, node, speed); });
                 },
                 [](void *ctx, phasma::Node handle) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         auto *animation = GetGlobalSystem<AnimationSystem>();
                         return node && animation && StopLayerTree(*GetActiveScene(), *animation, node); });
                 },
                 [](void *ctx, phasma::Node handle, uint32_t *active, float *seconds, float *duration) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (!active || !seconds || !duration) return 0;
                         *active = 0;
                         *seconds = *duration = 0.0f;
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         auto *animation = GetGlobalSystem<AnimationSystem>();
                         if (!node || !animation) return 0;
                         Scene &scene = *GetActiveScene();
                         NodeId *first = FirstAnimated(scene, *animation, node, nullptr);
                         if (!first) return 0;
                         const auto *state = animation->GetAnimationState(first);
                         const auto &clips = scene.GetAnimationClipsForNode(first);
                         if (state && state->layer.clipIndex >= 0 && state->layer.clipIndex < static_cast<int>(clips.size()))
                         {
                             const auto &clip = clips[state->layer.clipIndex];
                             *active = 1;
                             *seconds = static_cast<float>(state->layer.time / clip.ticksPerSecond);
                             *duration = static_cast<float>(clip.duration / clip.ticksPerSecond);
                         }
                         return 1; });
                 },
                 [](void *ctx, phasma::Node handle, const char *clip, const char *marker, float *seconds) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         auto *animation = GetGlobalSystem<AnimationSystem>();
                         if (!node || !clip || !marker || !seconds || !animation) return 0;
                         Scene &scene = *GetActiveScene();
                         NodeId *first = FirstAnimated(scene, *animation, node, clip);
                         if (!first) return 0;
                         const auto lower = [](std::string s)
                         {
                             for (char &c : s)
                                 c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                             return s;
                         };
                         const std::string want = lower(marker);
                         for (const auto &candidate : scene.GetAnimationClipsForNode(first))
                         {
                             if (candidate.name != clip) continue;
                             const float tps = candidate.ticksPerSecond > 0.f ? candidate.ticksPerSecond : 25.f;
                             for (const ClipMarker &m : candidate.markers)
                                 if (lower(m.name) == want)
                                 {
                                     *seconds = static_cast<float>(m.time / tps);
                                     return 1;
                                 }
                         }
                         return 0; });
                 },
                 [](void *ctx, phasma::Node handle, float intensity) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node || !std::isfinite(intensity)) return 0;
                         Scene &scene = *GetActiveScene();
                         uint32_t set = 0;
                         const auto apply = [&](auto &lights)
                         {
                             for (auto &light : lights)
                                 if (light.nodeId && OwnedBy(scene, light.nodeId, node))
                                 {
                                     light.color.w = intensity;
                                     set = 1;
                                 }
                         };
                         apply(scene.GetPointLights());
                         apply(scene.GetSpotLights());
                         apply(scene.GetAreaLights());
                         return set; });
                 },
                 [](void *, int32_t ms) noexcept -> uint32_t
                 { return GuardApi([&]() -> uint32_t
                                   { return InputState::Vibrate(ms) ? 1 : 0; }); },
                 [](void *ctx, const char *name, float width, float height) noexcept -> phasma::Node
                 {
                     return GuardApi([&]() -> phasma::Node
                                     {
                         Scene *scene = GetActiveScene();
                         if (!scene || !name || !*name || !std::isfinite(width) || !std::isfinite(height) ||
                             width <= 0.0f || height <= 0.0f)
                             return 0;
                         NodeId *node = scene->CreateNode(name);
                         try { scene->AttachPrimitiveToNode(node, Primitives::CreateQuad(width, height)); }
                         catch (...) { scene->DeleteNode(node); throw; }
                         return static_cast<CppScriptSystem *>(ctx)->Handle(node); });
                 },
                 [](void *ctx, phasma::Node handle, const char *slot, const char *path) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node || !slot || !path) return 0;
                         Scene *scene = GetActiveScene();
                         return SetNodeTextureByName(scene, node, scene->GetMeshRef(node), slot, path); });
                 },
                 [](void *ctx, phasma::Node handle, uint32_t doubleSided) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node) return 0;
                         Scene *scene = GetActiveScene();
                         return SetNodeDoubleSidedFlag(scene, node, scene->GetMeshRef(node), doubleSided != 0); });
                 },
                 [](void *ctx, phasma::Node handle, float cutoff) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node) return 0;
                         Scene *scene = GetActiveScene();
                         return SetNodeAlphaCutoff(scene, node, scene->GetMeshRef(node), cutoff); });
                 },
                 [](void *ctx, phasma::Node handle, const char *clip, const char *mask, uint32_t loop, float speed,
                    const char *anchor) noexcept -> uint32_t
                 {
                     PE_PROFILE_SCOPE("Script API Animation");
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         auto *animation = GetGlobalSystem<AnimationSystem>();
                         std::vector<std::string> bones;
                         if (!node || !clip || !anchor || !*anchor || !animation || !std::isfinite(speed) ||
                             !ReadMask(mask, bones))
                             return 0;
                         return PlayLayerTree(*GetActiveScene(), *animation, node, clip, bones, loop != 0, speed,
                                              anchor); });
                 },
                 [](void *, uint32_t index, int64_t *id, float *x, float *y) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         long long finger = 0;
                         float u = 0.0f, v = 0.0f;
                         int w = 0, h = 0;
                         if (!id || !x || !y || index > 1 || !InputState::GetTouch(static_cast<int>(index), finger, u, v))
                             return 0;
                         GetWindowSize(w, h);
                         *id = finger;
                         *x = u * static_cast<float>(w);
                         *y = v * static_cast<float>(h);
                         return 1; });
                 },
                 [](void *ctx, phasma::Node handle, const char *clip, uint32_t loop, float fadeSeconds) noexcept -> uint32_t
                 {
                     PE_PROFILE_SCOPE("Script API Animation");
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         auto *animation = GetGlobalSystem<AnimationSystem>();
                         if (!node || !clip || !*clip || !animation || !std::isfinite(fadeSeconds) || fadeSeconds < 0.f) return 0;
                         return PlayTree(*GetActiveScene(), *animation, node, clip, loop != 0, fadeSeconds); });
                 },
                 [](void *ctx, phasma::Node handle, const char *clip, const char *mask, uint32_t loop, float speed,
                    const char *anchor, float fadeSeconds) noexcept -> uint32_t
                 {
                     PE_PROFILE_SCOPE("Script API Animation");
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         auto *animation = GetGlobalSystem<AnimationSystem>();
                         std::vector<std::string> bones;
                         if (!node || !clip || !*clip || !animation || !std::isfinite(speed) ||
                             !std::isfinite(fadeSeconds) || fadeSeconds < 0.f || !ReadMask(mask, bones)) return 0;
                         return PlayLayerTree(*GetActiveScene(), *animation, node, clip, bones, loop != 0, speed,
                                              anchor ? anchor : "", fadeSeconds); });
                 },
                 [](void *, const char *clip, float volume, float pitch) noexcept -> uint32_t
                 {
                     PE_PROFILE_SCOPE("Script API Sound");
                     return GuardApi([&]() -> uint32_t
                                     {
                         if (!clip || !*clip || !std::isfinite(volume) || volume < 0.f ||
                             !std::isfinite(pitch) || pitch <= 0.f) return 0;
                         return WithAudio([&](auto &audio) { audio.PlaySound(clip, volume, pitch); }); });
                 },
                 [](void *, const char *name) noexcept
                 {
                     try
                     {
                         const std::string_view key = name && *name ? name : "Script Scope";
                         auto it = s_profileNames.find(key);
                         if (it == s_profileNames.end())
                             it = s_profileNames.emplace(key).first;
                         Profiler::BeginScope(it->c_str());
                         ++s_openProfileScopes;
                     }
                     catch (...)
                     {
                     }
                 },
                 [](void *) noexcept
                 {
                     if (s_openProfileScopes == 0)
                         return;
                     --s_openProfileScopes;
                     Profiler::EndScope();
                 },
                 [](void *ctx, phasma::Node handle, phasma::Vec3 position, phasma::Vec3 rotation) noexcept -> uint32_t
                 {
                     return GuardApi([&]() -> uint32_t
                                     {
                         NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                         if (!node || !Finite(position) || !Finite(rotation)) return 0;
                         Scene *scene = GetActiveScene();
                         const vec3 degrees(rotation.x, rotation.y, rotation.z);
                         // Cameras own their transform and overwrite the node every frame.
                         if (Camera *camera = scene->GetCameraForNode(node))
                         {
                             camera->SetPosition(vec3(position.x, position.y, position.z));
                             camera->SetEuler(glm::radians(degrees));
                         }
                         // The rotation keeps the node's scale; the translation is then replaced, as setPosition does.
                         mat4 matrix = ReplaceTrs(scene->GetLocalMatrix(node), &degrees, nullptr);
                         matrix[3] = vec4(position.x, position.y, position.z, 1.0f);
                         scene->SetLocalMatrix(node, matrix);
                         return 1; });
                 }};
        navscript::Fill(m_api);
        m_api.exposeNumber = [](void *ctx, const char *name, double fallback, const char *shownWhen) noexcept -> double
        {
            auto *self = static_cast<CppScriptSystem *>(ctx);
            if (!name || !*name || !self->m_pipelineOwner || !self->pipelineExpose || !std::isfinite(fallback))
                return fallback;
            const double value = GuardApi([&]() -> double
                                          { return self->pipelineExpose(name, fallback, shownWhen, false); });
            return std::isfinite(value) ? value : fallback;
        };
        m_api.exposeBool = [](void *ctx, const char *name, uint32_t fallback, const char *shownWhen) noexcept -> uint32_t
        {
            auto *self = static_cast<CppScriptSystem *>(ctx);
            if (!name || !*name || !self->m_pipelineOwner || !self->pipelineExpose)
                return fallback ? 1u : 0u;
            return GuardApi([&]() -> uint32_t
                            { return self->pipelineExpose(name, fallback ? 1.0 : 0.0, shownWhen, true) != 0.0 ? 1u : 0u; });
        };
        m_api.exposeBase = [](void *ctx) noexcept
        {
            auto *self = static_cast<CppScriptSystem *>(ctx);
            if (self->m_pipelineOwner && self->pipelineExposeBase)
                GuardApi([&]() -> uint32_t
                         {
                    self->pipelineExposeBase();
                    return 1; });
        };
#if defined(PE_PLAYER_MCP)
        m_api.registerTool = [](void *ctx, const char *name, const char *description, const char *schema,
                                phasma::ToolHandler handler, void *user) noexcept -> uint32_t
        {
            auto *self = static_cast<CppScriptSystem *>(ctx);
            const uint64_t owner = self->m_dispatchOwner;
            const bool named = name && *name;
            if (!owner || !named || !handler)
                return 0;

            return GuardApi([&]() -> uint32_t
                            {
                nlohmann::json inputSchema; // null: any object
                if (schema && *schema)
                {
                    inputSchema = nlohmann::json::parse(schema, nullptr, false);
                    if (!inputSchema.is_object())
                        return 0;
                }

                auto call = [self, owner, handler, user](const nlohmann::json &args, bool &ok, std::string &error)
                {
                    const std::string text = args.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                    std::string out;
                    ok = self->CallTool(owner, handler, user, text, out) != 0;
                    if (!ok)
                    {
                        error = out.empty() ? "the tool failed" : out;
                        return nlohmann::json();
                    }

                    nlohmann::json result = nlohmann::json::parse(out, nullptr, false);
                    if (result.is_discarded())
                    {
                        ok = false;
                        error = "the tool returned invalid JSON";
                        return nlohmann::json();
                    }
                    return result;
                };
                AgentToolRegistry::Instance().RegisterNative(name,
                                                             description ? description : "",
                                                             std::move(inputSchema),
                                                             std::move(call),
                                                             owner);
                return 1; });
        };
        m_api.unregisterTool = [](void *ctx, const char *name) noexcept -> uint32_t
        {
            const uint64_t owner = static_cast<CppScriptSystem *>(ctx)->m_dispatchOwner;
            if (!owner || !name)
                return 0;

            return GuardApi([&]() -> uint32_t
                            { return AgentToolRegistry::Instance().UnregisterNative(name, owner); });
        };
#else
        m_api.registerTool = [](void *, const char *, const char *, const char *, phasma::ToolHandler,
                                void *) noexcept -> uint32_t
        {
            return 0;
        };
        m_api.unregisterTool = [](void *, const char *) noexcept -> uint32_t
        {
            return 0;
        };
#endif
        m_api.setCastShadows = [](void *ctx, phasma::Node handle, uint32_t castShadows) noexcept -> uint32_t
        {
            return GuardApi([&]() -> uint32_t
                            {
                NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                if (!node) return 0;
                Scene *scene = GetActiveScene();
                return SetNodeCastShadows(scene, node, scene->GetMeshRef(node), castShadows != 0); });
        };
        m_api.setCutaway = [](void *ctx, phasma::Node handle, uint32_t cutaway) noexcept -> uint32_t
        {
            return GuardApi([&]() -> uint32_t
                            {
                NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                if (!node) return 0;
                return SetNodeCutaway(GetActiveScene(), node, cutaway != 0); });
        };
        m_api.setCutawayVolume = [](void *, phasma::Vec3 a, float radiusA, phasma::Vec3 b, float radiusB,
                                    float feather) noexcept -> uint32_t
        {
            return GuardApi([&]() -> uint32_t
                            {
                const float values[] = {a.x, a.y, a.z, b.x, b.y, b.z, radiusA, radiusB, feather};
                for (float value : values)
                {
                    if (!std::isfinite(value))
                        return 0;
                }

                if (radiusA < 0.0f || radiusB < 0.0f || feather < 0.0f)
                    return 0;

                SetCutaway({vec3(a.x, a.y, a.z), vec3(b.x, b.y, b.z), radiusA, radiusB, feather});
                return 1; });
        };
        m_api.playAmbient = [](void *, const char *clip, float volume) noexcept -> uint32_t
        {
            return GuardApi([&]() -> uint32_t
                            { return clip && *clip && std::isfinite(volume) && volume >= 0.0f
                                         ? WithAudio([&](auto &audio)
                                                     { audio.PlayAmbient(clip, volume); })
                                         : 0; });
        };
        m_api.stopAmbient = [](void *) noexcept -> uint32_t
        {
            return GuardApi([&]() -> uint32_t
                            { return WithAudio([](auto &audio)
                                               { audio.StopAmbient(); }); });
        };
        m_api.getGamepad = [](void *, phasma::GamepadState *out) noexcept -> uint32_t
        {
            return GuardApi([&]() -> uint32_t
                            {
                if (!out)
                    return 0;
                *out = {};
                InputState::GamepadSnapshot snap{};
                if (!InputState::GetGamepad(snap))
                    return 1;
                out->connected = snap.connected ? 1u : 0u;
                out->buttons = snap.buttons;
                out->lx = snap.lx;
                out->ly = snap.ly;
                out->rx = snap.rx;
                out->ry = snap.ry;
                out->lt = snap.lt;
                out->rt = snap.rt;
                return 1; });
        };
        m_api.rumble = [](void *, float lowFreq, float highFreq, int32_t ms) noexcept -> uint32_t
        {
            return GuardApi([&]() -> uint32_t
                            {
                if (!std::isfinite(lowFreq) || !std::isfinite(highFreq) || lowFreq < 0.0f || highFreq < 0.0f ||
                    ms <= 0)
                    return 0;
                return InputState::Rumble(lowFreq, highFreq, ms) ? 1u : 0u; });
        };
        m_api.setCutawaySubject = [](void *ctx, phasma::Node handle, uint32_t enabled) noexcept -> uint32_t
        {
            return GuardApi([&]() -> uint32_t
                            {
                NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                return node && GetActiveScene()->SetCutawaySubject(node, enabled != 0); });
        };
        m_api.setLightPath = [](void *ctx,
                                phasma::Node handle,
                                const phasma::Vec3 *points,
                                const float *reaches,
                                const float *strengths,
                                uint32_t count) noexcept -> uint32_t
        {
            return GuardApi([&]() -> uint32_t
                            {
                NodeId *node = static_cast<CppScriptSystem *>(ctx)->Resolve(handle);
                if (!node || count > MaxLightPathPoints || (count && (!points || !reaches || !strengths)))
                    return 0;

                std::vector<LightPathPoint> path;
                for (uint32_t i = 0; count > 1 && i < count; ++i)
                {
                    const vec3 position(points[i].x, points[i].y, points[i].z);
                    const bool finite = std::isfinite(position.x + position.y + position.z) &&
                                        std::isfinite(reaches[i]) &&
                                        std::isfinite(strengths[i]);
                    if (!finite || reaches[i] < 0.0f || strengths[i] < 0.0f)
                        return 0;

                    path.push_back({vec4(position, reaches[i]), vec4(strengths[i], 0.0f, 0.0f, 0.0f)});
                }

                Scene &scene = *GetActiveScene();
                uint32_t set = 0;
                for (SceneAreaLight &light : scene.GetAreaLights())
                {
                    if (light.nodeId && OwnedBy(scene, light.nodeId, node))
                    {
                        light.path = path;
                        set = 1;
                    }
                }

                return set; });
        };
        m_api.setQuadCrop = [](void *, const char *screen, const char *id, float u0, float v0, float u1, float v1) noexcept -> uint32_t
        {
            return GuardApi([&]() -> uint32_t
                            {
                RuntimeUiSystem *ui = GetActiveRuntimeUi();
                const float crop[] = {u0, v0, u1, v1};
                for (const float value : crop)
                    if (!std::isfinite(value)) return 0;
                return ui && screen && id && ui->SetQuadCrop(screen, id, crop); });
        };
    }

    bool CppScriptSystem::HasModule() const
    {
        return m_module.Active() != nullptr;
    }

    bool CppScriptSystem::CreatePipeline(const std::string &name, const void *owner)
    {
        DestroyPipeline();
        const auto *module = m_module.Active();
        if (!module)
            return false;
        for (uint32_t i = 0; i < module->scriptCount; ++i)
        {
            const phasma::ScriptDesc &desc = module->scripts[i];
            if (desc.kind != phasma::ScriptKind::Pipeline || !MatchesCppScript(name, desc.name, desc.sourceFile))
                continue;
            m_pipeline = {&desc};
            m_pipeline.started = true;
            m_pipeline.id = ++m_nextInstanceId;
            m_pipelineOwner = owner;
            m_dispatchOwner = m_pipeline.id;
            uint32_t fault = 0;
            const uint32_t created = GuardedCreate(desc.create, &m_api, 0, &m_pipeline.state, &fault);
            m_dispatchOwner = 0;
            if (!created)
            {
                Fail(m_pipeline, fault);
                m_pipeline = {};
            }

            m_pipelineOwner = nullptr;
            CloseScriptProfileScopes();
            return created != 0;
        }
        return false;
    }

    void CppScriptSystem::DestroyPipeline()
    {
        if (m_pipeline.script)
            Stop(m_pipeline);
        m_pipeline = {};
    }

    void CppScriptSystem::Stop(Instance &instance)
    {
        // Even failed instances own state that must die while their module is loaded; faulted state is leaked.
        uint32_t fault = 0;
        if (instance.started && !instance.faulted)
        {
            m_dispatchOwner = instance.id; // its destructor may unregister its tools
            GuardedDestroy(instance.script->destroy, instance.state, &fault);
            m_dispatchOwner = 0;
        }
        if (fault)
            ScriptError(instance.script->name, fault);

        if (instance.id)
            DropTools(instance.id);
        instance.state = nullptr;
        instance.started = instance.failed = instance.faulted = false;
        instance.id = 0;
    }

    void CppScriptSystem::Fail(Instance &instance, uint32_t fault)
    {
        instance.failed = true;
        instance.faulted = fault != 0;
        DropTools(instance.id); // a disabled instance answers no tool calls
        ScriptError(instance.script->name, fault);
    }

    CppScriptSystem::Instance *CppScriptSystem::FindInstance(uint64_t id)
    {
        Instance *found = m_pipeline.id == id ? &m_pipeline : nullptr;
        for (auto &instance : m_instances)
        {
            if (instance.id == id)
                found = &instance;
        }
        return found && !found->failed ? found : nullptr;
    }

    uint32_t CppScriptSystem::CallTool(uint64_t owner, phasma::ToolHandler handler, void *user, const std::string &args,
                                       std::string &out)
    {
        Instance *instance = FindInstance(owner);
        if (!instance)
        {
            out = "the tool's C++ script is not running";
            return 0;
        }

        const char *result = nullptr;
        uint32_t size = 0;
        uint32_t fault = 0;
        const uint64_t caller = std::exchange(m_dispatchOwner, owner);
        const uint32_t ok = GuardedTool(handler, user, args.c_str(), &result, &size, &fault);
        m_dispatchOwner = caller;
        CloseScriptProfileScopes();

        if (fault)
        {
            Fail(*instance, fault);
            out = "the tool's C++ script faulted";
            return 0;
        }

        out.assign(result ? result : "", result ? size : 0);
        return ok;
    }

    void CppScriptSystem::ClearInstances()
    {
        for (auto &instance : m_instances)
            Stop(instance);
        m_instances.clear();
    }

    void CppScriptSystem::Destroy()
    {
        DestroyPipeline();
        ClearInstances();
        if (m_initialized) // not again from the destructor, which may run after the registry is gone
            DropTools(0);
        ClearFullscreenPasses();
        SetCutaway({});
        navscript::DestroyAll();
        m_module.Reset();
        m_handles.Clear();
        m_sceneGeneration = m_scriptGeneration = UINT32_MAX;
        m_initialized = false;
    }

    uint32_t CppScriptSystem::AddFullscreenPass(const std::string &name, const phasma::FullscreenPass &cfg)
    {
        FullscreenPassDesc desc;
        desc.shader = cfg.shader;
        desc.order = cfg.order;
        desc.thicknessAt1080 = cfg.thicknessAt1080;
        desc.minThickness = cfg.minThickness;
        std::memcpy(desc.params, cfg.params, sizeof(desc.params));
        pe::AddFullscreenPass(name, desc, m_pipelineOwner ? m_pipelineOwner : this);
        return 1;
    }

    uint32_t CppScriptSystem::RemoveFullscreenPass(const std::string &name)
    {
        return pe::RemoveFullscreenPass(name) ? 1 : 0;
    }

    void CppScriptSystem::ClearFullscreenPasses()
    {
        pe::ClearFullscreenPasses(this);
    }

    std::vector<std::string> CppScriptSystem::ListScripts(phasma::ScriptKind kind) const
    {
        std::vector<std::string> names;
        if (const auto *module = m_module.Active())
            for (uint32_t i = 0; i < module->scriptCount; ++i)
                if (module->scripts[i].kind == kind)
                    names.emplace_back(module->scripts[i].name);
        return names;
    }

    std::string CppScriptSystem::SourceFile(const std::string &path) const
    {
        if (const auto *module = m_module.Active())
            for (uint32_t i = 0; i < module->scriptCount; ++i)
                if (module->scripts[i].sourceFile && MatchesScript(module->scripts[i], path))
                    return module->scripts[i].sourceFile;
        return {};
    }

    CppScriptStatus CppScriptSystem::Status() const
    {
        return m_module.Status();
    }

    bool CppScriptSystem::Eligible(const Instance &instance) const
    {
        const bool play = !IsEditorHost() || IsScriptPlayMode();
        if (instance.script->kind == phasma::ScriptKind::Global)
            return instance.script->mode == phasma::ScriptMode::Always ||
                   instance.script->mode == (play ? phasma::ScriptMode::Play : phasma::ScriptMode::Editor);
        Scene *scene = GetActiveScene();
        if (!scene || !instance.node.IsValid(*scene))
            return false;
        const auto mode = scene->GetNodeScriptRunMode(instance.node.nodeId);
        return mode == ScriptRunMode::Both || mode == (play ? ScriptRunMode::Player : ScriptRunMode::Editor);
    }

    void CppScriptSystem::StopPlay()
    {
        // Called before the editor restores its scene snapshot; passes a script registered must not
        // survive the snapshot restore, so they are cleared here too (not just on full teardown).
        ClearFullscreenPasses();
        SetCutaway({});
        m_pendingScene.clear();
        for (auto &instance : m_instances)
        {
            bool playOnly = instance.script->mode == phasma::ScriptMode::Play;
            if (instance.script->kind == phasma::ScriptKind::Node)
            {
                Scene *scene = GetActiveScene();
                playOnly = !scene || !instance.node.IsValid(*scene) ||
                           scene->GetNodeScriptRunMode(instance.node.nodeId) == ScriptRunMode::Player;
            }
            if (playOnly)
                Stop(instance);
        }
        navscript::DestroyAll(); // a world a script left behind; the next play builds its own
    }

    void CppScriptSystem::Reconcile()
    {
        Scene *scene = GetActiveScene();
        const auto generation = scene ? scene->GetGeneration() : 0;
        if (generation != m_sceneGeneration)
        {
            ClearInstances();
            m_handles.Clear();
            m_sceneGeneration = generation;
            m_scriptGeneration = UINT32_MAX;
            if (const auto *module = m_module.Active())
                for (uint32_t i = 0; i < module->scriptCount; ++i)
                    if (module->scripts[i].kind == phasma::ScriptKind::Global)
                        m_instances.push_back({&module->scripts[i]});
        }
        if (!scene || scene->GetScriptAttachGeneration() == m_scriptGeneration)
            return;
        m_scriptGeneration = scene->GetScriptAttachGeneration();
        std::unordered_set<NodeId *> attached;
        for (auto it = m_instances.begin(); it != m_instances.end();)
        {
            if (it->script->kind == phasma::ScriptKind::Global)
            {
                ++it;
                continue;
            }
            if (!it->node.IsValid(*scene) ||
                !MatchesScript(*it->script, scene->GetNodeScriptPath(it->node.nodeId)))
            {
                Stop(*it);
                it = m_instances.erase(it);
            }
            else
            {
                attached.insert(it->node.nodeId);
                ++it;
            }
        }
        std::unordered_map<std::string, const phasma::ScriptDesc *> scripts;
        if (const auto *module = m_module.Active())
            for (uint32_t i = 0; i < module->scriptCount; ++i)
                if (module->scripts[i].kind == phasma::ScriptKind::Node)
                {
                    scripts.emplace(module->scripts[i].name, &module->scripts[i]);
                    if (module->scripts[i].sourceFile)
                        scripts.emplace(CppSourceName(module->scripts[i].sourceFile), &module->scripts[i]);
                }
        for (uint32_t i = 0; i < scene->GetNodeCount(); ++i)
        {
            NodeId *node = scene->GetNodeId(i);
            if (attached.count(node) || !(scene->GetComponentFlags(node) & Component_Script))
                continue;
            const auto &path = scene->GetNodeScriptPath(node);
            if (!IsCppScriptPath(path))
                continue;
            const auto script = scripts.find(CppScriptKey(path));
            if (script != scripts.end())
                m_instances.push_back({script->second, scene->MakeHandle(node)});
        }
    }

    void CppScriptSystem::Update(double dt)
    {
#if !defined(PE_PROJECT_NATIVE_STATIC)
        // Editors and build-folder Players live-reload; exported Players load the installed module in place once.
        const bool liveReload = ProjectNativeModule::LiveReloadEnabled(IsEditorHost(), Path::Executable);
        // This runs between dispatches, never while module code is on the stack.
        const bool loaded = m_module.Sync(std::filesystem::path(Path::Executable) / ProjectNativeModule::ModuleFileName(), liveReload);
        if (m_module.NoticeCount() != m_loggedNotices && !m_module.Notice().empty()) // repeats are logged too
            Log::Warn("[CppScript] " + m_module.Notice());
        m_loggedNotices = m_module.NoticeCount();
        const auto status = m_module.Status();
        if (loaded)
        {
            DestroyPipeline(); // with its module still loaded; ScriptSystem creates it again from the new one
            ClearInstances();
            DropTools(0); // nothing may call into the old module once Commit unloads it
            m_module.Commit();
            ++m_moduleLoads;
            m_sceneGeneration = UINT32_MAX;
            Log::Info(status.liveReload && liveReload ? "[CppScript] module reloaded; private script state reset" : "[CppScript] module loaded");
        }
        else if (status.attempts != m_loggedAttempts && !m_module.Error().empty()) // every rejected attempt, even with an identical error
            Log::Error(std::string(m_module.Active() ? "[CppScript] replacement rejected; keeping current module: "
                                                     : "[CppScript] module rejected: ") +
                       m_module.Error());
        m_loggedAttempts = status.attempts;
#endif
        if (!m_module.Active())
            return;
        Reconcile();
        for (auto &instance : m_instances)
        {
            if (!Eligible(instance))
            {
                if (instance.started)
                    Stop(instance);
                continue;
            }
            if (instance.failed || (IsScriptPlayMode() && IsScriptPaused()))
                continue;
            if (!instance.started)
            {
                const auto node = instance.script->kind == phasma::ScriptKind::Node ? Handle(instance.node.nodeId) : 0;
                instance.started = true;
                instance.id = ++m_nextInstanceId;
                uint32_t fault = 0;
                m_dispatchOwner = instance.id;
                const uint32_t created = GuardedCreate(instance.script->create, &m_api, node, &instance.state, &fault);
                m_dispatchOwner = 0;
                if (!created)
                {
                    Fail(instance, fault);
                    continue;
                }
            }
            uint32_t fault = 0;
            m_dispatchOwner = instance.id;
            const uint32_t updated = GuardedUpdate(instance.script->update, instance.state, dt, &fault);
            m_dispatchOwner = 0;
            if (!updated)
                Fail(instance, fault);
            CloseScriptProfileScopes(); // a fault or a missing End leaves none open
        }
        CloseScriptProfileScopes(); // and a create that faulted before its update
        m_handles.Maintain();
        if (!m_pendingScene.empty())
        {
            // Never with a script's update on the stack; the next Reconcile sees the new scene's generation.
            const std::string name = std::exchange(m_pendingScene, {});
            LoadScene(Path::Assets + "Scenes/" + name);
        }
    }
} // namespace pe
