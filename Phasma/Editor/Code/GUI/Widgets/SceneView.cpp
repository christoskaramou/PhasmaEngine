#include "SceneView.h"
#include "API/Image.h"
#include "Camera/Camera.h"
#include "FileBrowser.h"
#include "GUI/GUI.h"
#include "GUI/GUIState.h"
#include "GUI/Helpers.h"
#include "GUI/IconsFontAwesome.h"
#include "GUI/OrientationGizmo.h"
#include "GUI/RuntimeUiAuthoring.h"
#include "GUI/SkinnedStrip2DEditor.h"
#include "GUI/UndoRedo.h"
#include "Particles/ParticleManager.h"
#include "RenderPasses/GlobalIlluminationPass.h"
#include "Systems/AudioSystem.h"
#include "Systems/Physics2DSystem.h"
#include "Scene/ModelAsset.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Scene/SceneHost.h"
#include "Scene/SceneNode.h"
#include "Scene/SelectionManager.h"
#include "Script/Bindings/Input/InputState.h"
#include "Systems/AnimationSystem.h"
#include "Systems/NavigationSystem.h"
#include "Systems/PhysicsSystem.h"
#include "TerrainBrush.h"
#include "Systems/RendererSystem.h"
#include "UI/RuntimeUi.h"
#include "imgui/ImGuizmo.h"
#include "imgui/imgui_internal.h"

namespace pe
{
    namespace
    {
        bool s_orientationGizmoHovered = false;
        bool s_orientationGizmoActive = false;
        bool s_stripIkGizmoHovered = false;
        bool s_stripIkGizmoActive = false;
    } // namespace

    static void HandleViewportDocking(GUI *gui)
    {
        if (GUIState::s_sceneViewFloating)
        {
            ImGui::SetNextWindowDockID(0, ImGuiCond_Always);
            return;
        }

        if (GUIState::s_sceneViewRedockQueued && gui->GetDockspaceId() != 0)
        {
            ImGui::DockBuilderDockWindow("Viewport", gui->GetDockspaceId());
            GUIState::s_sceneViewRedockQueued = false;
        }
    }

    static bool BeginViewportWindow(bool floating)
    {
        // gizmo handles are ImGui items at projected positions; the viewport must never scroll
        ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
        if (floating)
            flags |= ImGuiWindowFlags_NoDocking;

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        const bool open = ImGui::Begin("Viewport", nullptr, flags);
        ImGui::PopStyleVar();

        GUIState::s_sceneViewFocused = ImGui::IsWindowFocused();
        return open;
    }

    static void DestroyViewportTextureId(GUI *gui)
    {
        if (!GUIState::s_viewportTextureId)
            return;

        if (gui)
            gui->ReleaseImageTexture(GUIState::s_viewportTextureId);
        else
            GUIState::s_viewportTextureId = nullptr;
    }

    static void RecreateSceneViewImage(GUI *gui, RendererSystem *renderer, Image *displayRT)
    {
        if (!displayRT)
            return;

        Image::Destroy(GUIState::s_sceneViewImage);
        GUIState::s_sceneViewImage = renderer->CreateFSSampledImage(displayRT);

        DestroyViewportTextureId(gui);
    }

    static bool EnsureSceneViewImageMatchesDisplay(GUI *gui, RendererSystem *renderer, Image *displayRT)
    {
        if (!displayRT)
            return false;

        if (!GUIState::s_sceneViewImage)
        {
            RecreateSceneViewImage(gui, renderer, displayRT);
            return true;
        }

        if (GUIState::s_sceneViewImage->GetWidth() != displayRT->GetWidth() ||
            GUIState::s_sceneViewImage->GetHeight() != displayRT->GetHeight())
        {
            RecreateSceneViewImage(gui, renderer, displayRT);
            return true;
        }

        return true;
    }

    static Image *GetSceneTexture(Image *displayRT)
    {
        return GUIState::s_sceneViewImage ? GUIState::s_sceneViewImage : displayRT;
    }

    static bool EnsureViewportTextureId(GUI *gui, Image *sceneTexture)
    {
        if (!gui || !sceneTexture || !sceneTexture->HasSRV())
            return false;

        if (GUIState::s_viewportTextureId)
            return true;

        GUIState::s_viewportTextureId = gui->RegisterImageTexture(sceneTexture);
        return GUIState::s_viewportTextureId != nullptr;
    }

    static ImVec2 ComputeAspectFitSize(ImVec2 panel, float targetAspect)
    {
        if (panel.x <= 0.0f || panel.y <= 0.0f)
            return ImVec2(0, 0);

        const float panelAspect = panel.x / panel.y;

        ImVec2 size;
        if (panelAspect > targetAspect)
        {
            size.y = panel.y;
            size.x = size.y * targetAspect;
        }
        else
        {
            size.x = panel.x;
            size.y = size.x / targetAspect;
        }
        return size;
    }

    static void CenterCursorForImage(ImVec2 panel, ImVec2 imageSize)
    {
        ImVec2 cursor = ImGui::GetCursorPos();
        cursor.x += (panel.x - imageSize.x) * 0.5f;
        cursor.y += (panel.y - imageSize.y) * 0.5f;
        ImGui::SetCursorPos(cursor);
    }

    static bool IsRuntimeUiNode(Scene &scene, NodeId *node)
    {
        return node &&
               scene.IsNodeAlive(node) &&
               scene.IsNodeHierarchyEnabled(node) &&
               (scene.GetComponentFlags(node) & Component_RuntimeUi) != 0;
    }

    static bool GetRuntimeUiSurfaceSize(float &surfaceWidth, float &surfaceHeight)
    {
        RuntimeUiSystem *runtimeUi = GetActiveRuntimeUi();
        if (!runtimeUi)
            return false;

        uint32_t width = 0;
        uint32_t height = 0;
        runtimeUi->GetFrameSurfaceSize(width, height);
        if (width == 0 || height == 0)
            return false;

        surfaceWidth = static_cast<float>(width);
        surfaceHeight = static_cast<float>(height);
        return true;
    }

    static mat4 ComputeNodeWorldMatrix(Scene &scene, NodeId *node)
    {
        if (!node || !scene.IsNodeAlive(node))
            return mat4(1.0f);

        NodeId *parent = scene.GetParent(node);
        if (!parent)
            return scene.GetLocalMatrix(node);

        return ComputeNodeWorldMatrix(scene, parent) * scene.GetLocalMatrix(node);
    }

    static bool ProjectWorldToViewport(const vec3 &world,
                                       const mat4 &viewProj,
                                       const ImVec2 &imageMin,
                                       const ImVec2 &imageSize,
                                       ImVec2 &screen)
    {
        return ProjectWorldToViewportRect(world, viewProj, imageMin.x, imageMin.y, imageSize.x, imageSize.y, screen.x,
                                          screen.y);
    }

    static bool BuildViewportRay(Camera *camera, float normalizedX, float normalizedY, vec3 &rayOrigin, vec3 &rayDir)
    {
        if (!camera)
            return false;
        return camera->BuildWorldRayFromNdc(normalizedX * 2.0f - 1.0f, normalizedY * 2.0f - 1.0f, rayOrigin, rayDir);
    }

    static bool BuildViewportRay(Camera *camera,
                                 const ImVec2 &mouse,
                                 const ImVec2 &imageMin,
                                 const ImVec2 &imageSize,
                                 vec3 &rayOrigin,
                                 vec3 &rayDir)
    {
        if (imageSize.x <= 0.0f || imageSize.y <= 0.0f)
            return false;

        const float normalizedX = (mouse.x - imageMin.x) / imageSize.x;
        const float normalizedY = (mouse.y - imageMin.y) / imageSize.y;
        return BuildViewportRay(camera, normalizedX, normalizedY, rayOrigin, rayDir);
    }

    static bool ScreenPointToStripLocalXY(Scene &scene,
                                          NodeId *node,
                                          Camera *camera,
                                          const ImVec2 &mouse,
                                          const ImVec2 &imageMin,
                                          const ImVec2 &imageSize,
                                          vec2 &localXY)
    {
        vec3 rayOrigin(0.0f);
        vec3 rayDir(0.0f);
        if (!BuildViewportRay(camera, mouse, imageMin, imageSize, rayOrigin, rayDir))
            return false;

        const mat4 nodeWorld = ComputeNodeWorldMatrix(scene, node);
        const float det = glm::determinant(nodeWorld);
        if (std::abs(det) < 1e-6f)
            return false;

        const vec3 planePoint = vec3(nodeWorld[3]);
        const vec3 planeNormal = normalize(mat3(nodeWorld) * vec3(0.0f, 0.0f, 1.0f));
        const float denom = dot(rayDir, planeNormal);
        if (std::abs(denom) < 1e-6f)
            return false;

        const float t = dot(planePoint - rayOrigin, planeNormal) / denom;
        if (t < 0.0f)
            return false;

        const vec3 worldPoint = rayOrigin + rayDir * t;
        const vec4 localPoint = inverse(nodeWorld) * vec4(worldPoint, 1.0f);
        if (std::abs(localPoint.w) < 1e-6f)
            return false;

        localXY = vec2(localPoint) / localPoint.w;
        return std::isfinite(localXY.x) && std::isfinite(localXY.y);
    }

    static bool DecomposeRuntimeUiRect(const mat4 &matrix, float &x, float &y, float &w, float &h)
    {
        float t[3] = {};
        float r[3] = {};
        float s[3] = {};
        ImGuizmo::DecomposeMatrixToComponents(value_ptr(matrix), t, r, s);
        x = t[0];
        y = t[1];
        w = s[0];
        h = s[1];
        return std::isfinite(x) && std::isfinite(y) && std::isfinite(w) && std::isfinite(h) &&
               w > 0.0f && h > 0.0f;
    }

    static bool MergeRuntimeUiRect(float srcX, float srcY, float srcW, float srcH,
                                   bool &found, float &x, float &y, float &w, float &h)
    {
        if (srcW <= 0.0f || srcH <= 0.0f)
            return false;

        if (!found)
        {
            x = srcX;
            y = srcY;
            w = srcW;
            h = srcH;
            found = true;
            return true;
        }

        const float minX = std::min(x, srcX);
        const float minY = std::min(y, srcY);
        const float maxX = std::max(x + w, srcX + srcW);
        const float maxY = std::max(y + h, srcY + srcH);
        x = minX;
        y = minY;
        w = maxX - minX;
        h = maxY - minY;
        return true;
    }

    static bool GetRuntimeUiDescendantRect(Scene &scene, NodeId *node, float &x, float &y, float &w, float &h)
    {
        bool found = false;
        RuntimeUiSystem *runtimeUi = GetActiveRuntimeUi();
        if (runtimeUi)
        {
            float directX = 0.0f;
            float directY = 0.0f;
            float directW = 0.0f;
            float directH = 0.0f;
            if (runtimeUi->GetNodeRect(node, directX, directY, directW, directH))
                MergeRuntimeUiRect(directX, directY, directW, directH, found, x, y, w, h);
        }

        for (NodeId *child : scene.GetChildren(node))
        {
            if (!IsRuntimeUiNode(scene, child))
                continue;

            float childX = 0.0f;
            float childY = 0.0f;
            float childW = 0.0f;
            float childH = 0.0f;
            if (GetRuntimeUiDescendantRect(scene, child, childX, childY, childW, childH))
                MergeRuntimeUiRect(childX, childY, childW, childH, found, x, y, w, h);
        }

        return found;
    }

    static bool GetRuntimeUiNodeRect(Scene &scene, NodeId *node, float &x, float &y, float &w, float &h)
    {
        if (!IsRuntimeUiNode(scene, node))
            return false;

        if (GetRuntimeUiDescendantRect(scene, node, x, y, w, h))
            return true;

        return DecomposeRuntimeUiRect(ComputeNodeWorldMatrix(scene, node), x, y, w, h);
    }

    static bool HasDirectRuntimeUiNodeRect(NodeId *node)
    {
        RuntimeUiSystem *runtimeUi = GetActiveRuntimeUi();
        if (!runtimeUi)
            return false;

        float x = 0.0f;
        float y = 0.0f;
        float w = 0.0f;
        float h = 0.0f;
        return runtimeUi->GetNodeRect(node, x, y, w, h);
    }

    static void SetRuntimeUiNodeWorldMatrix(Scene &scene, NodeId *node, const mat4 &world)
    {
        NodeId *parent = scene.GetParent(node);
        const mat4 parentWorld = parent ? ComputeNodeWorldMatrix(scene, parent) : mat4(1.0f);
        const float det = glm::determinant(parentWorld);
        if (std::abs(det) < 1e-6f)
            return;

        scene.SetLocalMatrix(node, glm::inverse(parentWorld) * world);
    }

    static void SetRuntimeUiNodeRect(Scene &scene, NodeId *node,
                                     float previousX, float previousY, float previousW, float previousH,
                                     float x, float y, float w, float h)
    {
        if (!IsRuntimeUiNode(scene, node))
            return;

        w = std::max(w, 1.0f);
        h = std::max(h, 1.0f);

        if (HasDirectRuntimeUiNodeRect(node))
        {
            // (x,y) is the desired rendered TOP-LEFT. The node translation stores the
            // offset from the screen anchor to the element pivot, so invert:
            //   translation = topLeft - anchor*surface + pivot*size
            float surfaceWidth = 0.0f;
            float surfaceHeight = 0.0f;
            GetRuntimeUiSurfaceSize(surfaceWidth, surfaceHeight);
            vec2 anchor(0.0f, 0.0f);
            vec2 pivot(0.5f, 0.5f);
            if (const NodeRuntimeUiTag *ui = scene.GetRuntimeUiComponent(node))
            {
                anchor = ui->anchor;
                pivot = ui->pivot;
            }
            const float tx = x - anchor.x * surfaceWidth + pivot.x * w;
            const float ty = y - anchor.y * surfaceHeight + pivot.y * h;
            const mat4 world = glm::translate(mat4(1.0f), vec3(tx, ty, 0.0f)) *
                               glm::scale(mat4(1.0f), vec3(w, h, 1.0f));
            SetRuntimeUiNodeWorldMatrix(scene, node, world);
            return;
        }

        mat4 world = ComputeNodeWorldMatrix(scene, node);
        float t[3] = {};
        float r[3] = {};
        float s[3] = {};
        ImGuizmo::DecomposeMatrixToComponents(value_ptr(world), t, r, s);
        if (!std::isfinite(t[0]) || !std::isfinite(t[1]))
            return;

        const float dx = x - previousX;
        const float dy = y - previousY;
        float sx = s[0];
        float sy = s[1];
        if (previousW > 0.0f && previousH > 0.0f)
        {
            sx *= w / previousW;
            sy *= h / previousH;
        }

        world = glm::translate(mat4(1.0f), vec3(t[0] + dx, t[1] + dy, t[2])) *
                glm::rotate(mat4(1.0f), glm::radians(r[2]), vec3(0.0f, 0.0f, 1.0f)) *
                glm::scale(mat4(1.0f), vec3(sx, sy, s[2]));
        SetRuntimeUiNodeWorldMatrix(scene, node, world);
    }

    static NodeId *PickRuntimeUiNodeAt(const ImVec2 &mouse, const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        RuntimeUiSystem *runtimeUi = GetActiveRuntimeUi();
        if (!runtimeUi || imageSize.x <= 0.0f || imageSize.y <= 0.0f)
            return nullptr;

        float surfaceWidth = 0.0f;
        float surfaceHeight = 0.0f;
        if (!GetRuntimeUiSurfaceSize(surfaceWidth, surfaceHeight))
            return nullptr;

        const float surfaceX = (mouse.x - imageMin.x) * surfaceWidth / imageSize.x;
        const float surfaceY = (mouse.y - imageMin.y) * surfaceHeight / imageSize.y;
        NodeId *node = runtimeUi->PickNode(surfaceX, surfaceY);
        if (!node)
            return nullptr;

        Scene *scene = GetActiveScene();
        return scene && IsRuntimeUiNode(*scene, node) ? node : nullptr;
    }

    // -----------------------------
    // Gizmo Utils
    // -----------------------------
    namespace GizmoUtils
    {
        static glm::mat4 ZFlipMatrix()
        {
            static const glm::mat4 s = []()
            {
                glm::mat4 m(1.0f);
                m[2][2] = -1.0f;
                return m;
            }();
            return s;
        }

        static glm::mat4 FlipHandedness(const glm::mat4 &m)
        {
            const glm::mat4 &s = ZFlipMatrix();
            return s * m * s;
        }

        static bool IsFinite(const glm::vec3 &v)
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        static void ApplyCameraOrientationFromDirection(Camera *camera, const glm::vec3 &direction)
        {
            if (!camera)
                return;

            const float len = glm::length(direction);
            if (!std::isfinite(len) || len < 1e-6f)
                return;

            glm::vec3 front = direction / len;
            if (!IsFinite(front))
                return;

            const float pitch = -std::asin(glm::clamp(front.y, -1.0f, 1.0f));
            float yaw = camera->GetEuler().y;
            if (std::abs(front.x) > 1e-5f || std::abs(front.z) > 1e-5f)
                yaw = std::atan2(front.x, front.z);

            camera->SetEuler(glm::vec3(pitch, yaw, 0.0f));
        }

        struct SelectionContext
        {
            glm::mat4 matrix = glm::mat4(1.0f);
            bool valid = false;
            bool useLight = false;
            LightType lightType = LightType::Point;
            int lightIndex = -1;
            int cameraIndex = -1;
            int emitterIndex = -1;
            NodeId *node = nullptr;
        };

        static SelectionContext GetSelectionContext()
        {
            SelectionContext ctx;
            auto &selection = SelectionManager::Instance();

            if (!selection.HasSelection())
                return ctx;

            if (selection.GetSelectionType() == SelectionType::Node)
            {
                ctx.node = selection.GetSelectedNode();
                if (ctx.node)
                {
                    Scene &scene = *GetActiveScene();
                    if (!scene.IsNodeAlive(ctx.node))
                    {
                        selection.ClearSelection();
                        ctx.node = nullptr;
                        return ctx;
                    }
                    if (!scene.IsNodeHierarchyEnabled(ctx.node))
                        return ctx;
                    ctx.matrix = scene.GetWorldMatrix(ctx.node);
                    ctx.valid = true;
                }
            }
            else if (selection.GetSelectionType() == SelectionType::Light)
            {
                ctx.lightType = selection.GetSelectedLightType();
                ctx.lightIndex = selection.GetSelectedLightIndex();
                ctx.useLight = true;

                Scene &scene = *GetActiveScene();
                if (ctx.lightType == LightType::Point && ctx.lightIndex >= 0 && ctx.lightIndex < (int)scene.GetPointLights().size())
                {
                    const auto &pointLight = scene.GetPointLights()[ctx.lightIndex];
                    if (!scene.IsNodeHierarchyEnabled(pointLight.nodeId))
                        return ctx;
                    ctx.matrix = glm::translate(glm::mat4(1.0f), glm::vec3(pointLight.position));
                    ctx.valid = true;
                }
                else if (ctx.lightType == LightType::Spot && ctx.lightIndex >= 0 && ctx.lightIndex < (int)scene.GetSpotLights().size())
                {
                    const auto &spot = scene.GetSpotLights()[ctx.lightIndex];
                    if (!scene.IsNodeHierarchyEnabled(spot.nodeId))
                        return ctx;
                    glm::vec3 start = glm::vec3(spot.position);
                    glm::quat rot = glm::quat(spot.rotation.w, spot.rotation.x, spot.rotation.y, spot.rotation.z);
                    ctx.matrix = glm::translate(glm::mat4(1.0f), start) * glm::mat4_cast(rot);
                    ctx.valid = true;
                }
                else if (ctx.lightType == LightType::Directional && ctx.lightIndex >= 0 && ctx.lightIndex < (int)scene.GetDirectionalLights().size())
                {
                    const auto &dirLight = scene.GetDirectionalLights()[ctx.lightIndex];
                    if (!scene.IsNodeHierarchyEnabled(dirLight.nodeId))
                        return ctx;
                    glm::vec3 pos = glm::vec3(dirLight.position);
                    glm::quat rot = glm::quat(dirLight.rotation.w, dirLight.rotation.x, dirLight.rotation.y, dirLight.rotation.z);
                    ctx.matrix = glm::translate(glm::mat4(1.0f), pos) * glm::mat4_cast(rot);
                    ctx.valid = true;
                }
                else if (ctx.lightType == LightType::Area && ctx.lightIndex >= 0 && ctx.lightIndex < (int)scene.GetAreaLights().size())
                {
                    const auto &area = scene.GetAreaLights()[ctx.lightIndex];
                    if (!scene.IsNodeHierarchyEnabled(area.nodeId))
                        return ctx;
                    glm::vec3 start = glm::vec3(area.position);
                    glm::quat rot = glm::quat(area.rotation.w, area.rotation.x, area.rotation.y, area.rotation.z);
                    ctx.matrix = glm::translate(glm::mat4(1.0f), start) * glm::mat4_cast(rot);
                    ctx.valid = true;
                }
            }
            else if (selection.GetSelectionType() == SelectionType::Camera)
            {
                ctx.cameraIndex = selection.GetSelectedCameraIndex();
                auto cameras = GetActiveScene()->GetCameras();
                if (ctx.cameraIndex >= 0 && ctx.cameraIndex < (int)cameras.size())
                {
                    Camera *c = cameras[ctx.cameraIndex];
                    Scene &scene = *GetActiveScene();
                    NodeId *camNode = c->GetNodeId();
                    if (camNode && !scene.IsNodeHierarchyEnabled(camNode))
                        return ctx;
                    glm::vec3 pos = c->GetPosition();
                    glm::quat rot = glm::quat(c->GetEuler());
                    ctx.matrix = glm::translate(glm::mat4(1.0f), pos) * glm::mat4_cast(rot);
                    ctx.valid = true;
                }
            }
            else if (selection.GetSelectionType() == SelectionType::Emitter)
            {
                ctx.emitterIndex = selection.GetSelectedEmitterIndex();
                ParticleManager *pm = GetActiveScene()->GetParticleManager();
                if (pm)
                {
                    auto &emitters = pm->GetEmitters();
                    if (ctx.emitterIndex >= 0 && ctx.emitterIndex < (int)emitters.size())
                    {
                        glm::vec3 pos = glm::vec3(emitters[ctx.emitterIndex].position);
                        glm::vec3 vel = glm::vec3(emitters[ctx.emitterIndex].velocity);
                        float speed = glm::length(vel);

                        glm::quat rot = glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
                        if (speed > 1e-6f)
                        {
                            glm::vec3 dir = vel / speed;
                            // Rotation from +Y to velocity direction
                            glm::vec3 up(0.0f, 1.0f, 0.0f);
                            float d = glm::dot(up, dir);
                            if (d < -0.9999f)
                                rot = glm::angleAxis(glm::pi<float>(), glm::vec3(0.0f, 0.0f, 1.0f));
                            else if (d < 0.9999f)
                                rot = glm::rotation(up, dir);
                        }

                        ctx.matrix = glm::translate(glm::mat4(1.0f), pos) * glm::mat4_cast(rot);
                        ctx.valid = true;
                    }
                }
            }
            return ctx;
        }

        static void DrawRing(const glm::vec3 &center, float radius, const glm::vec3 &axis,
                             const glm::mat4 &viewProj, const ImVec2 &viewMin, const ImVec2 &viewSize,
                             ImU32 color, int segments = 32)
        {
            ImDrawList *drawList = ImGui::GetWindowDrawList();

            glm::vec3 tangent;
            if (glm::abs(axis.y) < 0.99f)
                tangent = glm::normalize(glm::cross(axis, glm::vec3(0, 1, 0)));
            else
                tangent = glm::normalize(glm::cross(axis, glm::vec3(1, 0, 0)));

            glm::vec3 bitangent = glm::normalize(glm::cross(axis, tangent));

            bool hasPrev = false;
            ImVec2 prevPoint = ImVec2(0, 0);

            for (int i = 0; i <= segments; i++)
            {
                float angle = (float)i / (float)segments * 2.0f * 3.14159265f;
                const glm::vec3 pos = center + (tangent * cos(angle) + bitangent * sin(angle)) * radius;

                const glm::vec4 clipPos = viewProj * glm::vec4(pos, 1.0f);

                if (clipPos.w <= 1e-6f)
                {
                    hasPrev = false;
                    continue;
                }

                const glm::vec2 ndcPos = glm::vec2(clipPos) / clipPos.w;

                if (ndcPos.x < -2.0f || ndcPos.x > 2.0f || ndcPos.y < -2.0f || ndcPos.y > 2.0f)
                {
                    hasPrev = false;
                    continue;
                }

                ImVec2 screenPos;
                screenPos.x = (ndcPos.x * 0.5f + 0.5f) * viewSize.x + viewMin.x;
                screenPos.y = (ndcPos.y * 0.5f + 0.5f) * viewSize.y + viewMin.y;

                if (hasPrev)
                    drawList->AddLine(prevPoint, screenPos, color, 2.0f);

                prevPoint = screenPos;
                hasPrev = true;
            }
        }

        static void ApplySelectionContext(const SelectionContext &ctx, const glm::mat4 &newMatrix)
        {
            if (!ctx.valid)
                return;

            // Decompose logic
            glm::vec3 pos, scale, skew;
            glm::quat rot;
            glm::vec4 persp;
            glm::decompose(newMatrix, scale, rot, pos, skew, persp);

            // NAN Check
            if (glm::any(glm::isnan(pos)) || glm::any(glm::isinf(pos)) ||
                glm::any(glm::isnan(rot)) || glm::any(glm::isinf(rot)))
                return;

            if (ctx.useLight)
            {
                Scene &scene = *GetActiveScene();

                if (ctx.lightType == LightType::Point)
                {
                    scene.GetPointLights()[ctx.lightIndex].position = glm::vec4(pos, scene.GetPointLights()[ctx.lightIndex].position.w);
                }
                else if (ctx.lightType == LightType::Spot)
                {
                    auto &spot = scene.GetSpotLights()[ctx.lightIndex];
                    spot.position = glm::vec4(pos, spot.position.w);
                    spot.rotation = glm::vec4(rot.x, rot.y, rot.z, rot.w);
                }
                else if (ctx.lightType == LightType::Directional && ctx.lightIndex >= 0 && ctx.lightIndex < (int)scene.GetDirectionalLights().size())
                {
                    auto &dirLight = scene.GetDirectionalLights()[ctx.lightIndex];
                    dirLight.position = glm::vec4(pos, dirLight.position.w);
                    dirLight.rotation = glm::vec4(rot.x, rot.y, rot.z, rot.w);
                }
                else if (ctx.lightType == LightType::Area)
                {
                    auto &area = scene.GetAreaLights()[ctx.lightIndex];
                    area.position = glm::vec4(pos, area.position.w);
                    area.rotation = glm::vec4(rot.x, rot.y, rot.z, rot.w);
                }
            }
            else if (ctx.cameraIndex != -1)
            {
                auto cameras = GetActiveScene()->GetCameras();
                if (ctx.cameraIndex >= 0 && ctx.cameraIndex < (int)cameras.size())
                {
                    auto &selection = SelectionManager::Instance();
                    if (selection.GetGizmoOperation() == GizmoOperation::Translate)
                        cameras[ctx.cameraIndex]->SetPosition(pos);
                    else if (selection.GetGizmoOperation() == GizmoOperation::Rotate)
                    {
                        float translation[3], rotation[3], scale[3];
                        ImGuizmo::DecomposeMatrixToComponents(glm::value_ptr(newMatrix), translation, rotation, scale);
                        cameras[ctx.cameraIndex]->SetEuler(glm::radians(glm::vec3(rotation[0], rotation[1], rotation[2])));
                    }
                }
            }
            else if (ctx.emitterIndex != -1)
            {
                ParticleManager *pm = GetActiveScene()->GetParticleManager();
                if (pm)
                {
                    auto &emitters = pm->GetEmitters();
                    if (ctx.emitterIndex >= 0 && ctx.emitterIndex < (int)emitters.size())
                    {
                        auto &emitter = emitters[ctx.emitterIndex];
                        emitter.position = glm::vec4(pos, emitter.position.w);

                        // Rotate velocity direction: new direction = rot * +Y, preserve speed
                        float speed = glm::length(glm::vec3(emitter.velocity));
                        if (speed > 1e-6f)
                        {
                            glm::vec3 newDir = rot * glm::vec3(0.0f, 1.0f, 0.0f);
                            emitter.velocity = glm::vec4(newDir * speed, emitter.velocity.w);
                        }

                        pm->UpdateEmitterBuffer();
                    }
                }
            }
            else if (ctx.node)
            {
                // Guard against NaN
                for (int i = 0; i < 4; ++i)
                    for (int j = 0; j < 4; ++j)
                        if (std::isnan(newMatrix[i][j]) || std::isinf(newMatrix[i][j]))
                            return;

                Scene &scene = *GetActiveScene();
                NodeId *parent = scene.GetParent(ctx.node);
                glm::mat4 parentWorldMatrix = parent ? scene.GetWorldMatrix(parent) : glm::mat4(1.0f);

                // Guard against singular matrix
                float det = glm::determinant(parentWorldMatrix);
                if (std::abs(det) < 1e-6f)
                    return;

                mat4 localMatrix = glm::inverse(parentWorldMatrix) * newMatrix;
                scene.SetLocalMatrix(ctx.node, localMatrix);

                // If this node is a camera, sync position/euler so Scene::Update doesn't overwrite
                if (scene.GetComponentFlags(ctx.node) & Component_Camera)
                {
                    Camera *cam = scene.GetCameraForNode(ctx.node);
                    if (cam)
                    {
                        cam->SetPosition(vec3(localMatrix[3]));
                        cam->SetEuler(glm::eulerAngles(quat_cast(mat3(localMatrix))));
                    }
                }
            }
        }
    } // namespace GizmoUtils

    // -----------------------------
    // SceneView
    // -----------------------------
    void SceneView::Init(GUI *gui)
    {
        Widget::Init(gui);
    }

    void SceneView::Update()
    {
        HandleViewportDocking(m_gui);

        if (!BeginViewportWindow(GUIState::s_sceneViewFloating))
        {
            ImGui::End();
            return;
        }

        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        Image *displayRT = renderer ? renderer->GetDisplayRT() : nullptr;

        if (!EnsureSceneViewImageMatchesDisplay(m_gui, renderer, displayRT))
        {
            ImGui::TextDisabled("Initializing viewport...");
            ImGui::End();
            return;
        }

        Image *sceneTexture = GetSceneTexture(displayRT);
        if (!sceneTexture)
        {
            ImGui::TextDisabled("Initializing viewport...");
            ImGui::End();
            return;
        }

        if (!EnsureViewportTextureId(m_gui, sceneTexture))
        {
            ImGui::TextDisabled("Initializing viewport...");
            ImGui::End();
            return;
        }

        // Draw image (aspect fit + centered)
        const ImVec2 panel = ImGui::GetContentRegionAvail();
        if (panel.x <= 0.0f || panel.y <= 0.0f)
        {
            ImGui::End();
            return;
        }

        const ImVec2 panelMin = ImGui::GetCursorScreenPos();
        const ImVec2 panelMax(panelMin.x + panel.x, panelMin.y + panel.y);
        ImGui::GetWindowDrawList()->AddRectFilled(panelMin, panelMax, IM_COL32(0, 0, 0, 255));

        GUIState::s_sceneViewPanelAspect = panel.x / panel.y;
        const float sourceAspect = (float)sceneTexture->GetWidth() / (float)sceneTexture->GetHeight();
        const float targetAspect = GUIState::GetSceneViewAspectRatio(sourceAspect);
        const ImVec2 imageSize = ComputeAspectFitSize(panel, targetAspect);

        CenterCursorForImage(panel, imageSize);
        const ImVec2 uv0(0.0f, 0.0f);
        const ImVec2 uv1(1.0f, 1.0f);
        ImGui::Image((ImTextureID)(intptr_t)GUIState::s_viewportTextureId, imageSize, uv0, uv1);

        const ImVec2 imageMin = ImGui::GetItemRectMin();
        const ImVec2 imageMax = ImGui::GetItemRectMax();
        const bool imageHovered = ImGui::IsItemHovered();
        const ImGuiViewport *imageViewport = ImGui::GetWindowViewport();
        const ImVec2 viewportOrigin = imageViewport ? imageViewport->Pos : ImVec2(0.0f, 0.0f);
        GUIState::s_sceneViewImageRectValid = true;
        GUIState::s_sceneViewImageMinX = imageMin.x - viewportOrigin.x;
        GUIState::s_sceneViewImageMinY = imageMin.y - viewportOrigin.y;
        GUIState::s_sceneViewImageAbsMinX = imageMin.x;
        GUIState::s_sceneViewImageAbsMinY = imageMin.y;
        GUIState::s_sceneViewImageWidth = imageMax.x - imageMin.x;
        GUIState::s_sceneViewImageHeight = imageMax.y - imageMin.y;

        const bool playMode = GUIState::s_playMode;
        if (!playMode)
            DrawGizmos(imageMin, imageSize);

        const bool overGizmo = !playMode && (ImGuizmo::IsOver() || s_orientationGizmoHovered || s_stripIkGizmoHovered);
        const bool usingGizmo = !playMode && (ImGuizmo::IsUsing() || s_orientationGizmoActive || s_stripIkGizmoActive);
        const bool runtimeUiMouseCaptured = InputState::IsMouseCapturedByUi();

        // Terrain Brush viewport tool: while armed and over terrain it draws its decal and applies
        // strokes, owning the left mouse button (object picking below is skipped).
        bool terrainBrushCaptured = false;
        if (!playMode && !overGizmo && !usingGizmo && !runtimeUiMouseCaptured)
            if (TerrainBrush *brush = m_gui ? m_gui->GetWidget<TerrainBrush>() : nullptr; brush && brush->Active())
                if (Scene *brushScene = GetActiveScene())
                    terrainBrushCaptured = brush->HandleViewport(brushScene->GetActiveCamera(), ImGui::GetMousePos(),
                                                                 imageMin, imageSize, imageHovered);

        // Input (picking / focus) only when not interacting with gizmos
        if (!playMode && !overGizmo && !usingGizmo && !terrainBrushCaptured)
        {
            if (imageHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
            {
                const ImVec2 mouse = ImGui::GetMousePos();
                if (NodeId *uiNode = PickRuntimeUiNodeAt(mouse, imageMin, imageSize))
                {
                    SelectionManager::Instance().Select(uiNode, SelectionType::Node);
                }
                else if (!runtimeUiMouseCaptured)
                {
                    const float nx = (mouse.x - imageMin.x) / (imageMax.x - imageMin.x);
                    const float ny = (mouse.y - imageMin.y) / (imageMax.y - imageMin.y);
                    PerformObjectPicking(nx, ny);
                }
            }

            if (imageHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
            {
                ImGui::SetWindowFocus();
            }

            // A quick, still right-click opens the agent menu; holding or dragging right is camera look/fly.
            const ImGuiIO &io = ImGui::GetIO();
            const float dragThreshold = io.MouseDragThreshold;
            const bool rightTap = ImGui::IsMouseReleased(ImGuiMouseButton_Right) &&
                                  io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Right] < dragThreshold * dragThreshold &&
                                  io.MouseDownDurationPrev[ImGuiMouseButton_Right] < 0.3f;
            if (imageHovered && rightTap)
            {
                const ImVec2 mouse = ImGui::GetMousePos();
                OpenAgentContextMenu((mouse.x - imageMin.x) / (imageMax.x - imageMin.x),
                                     (mouse.y - imageMin.y) / (imageMax.y - imageMin.y));
            }
        }

        DrawAgentContextMenu();

        // Drag&drop
        if (!playMode)
            HandleViewportDragDrop(imageMin, imageMax, imageSize);

        ImGui::End();
    }

    static bool IsPathInsideAssets(const std::string &pathStr)
    {
        if (Path::Assets.empty() || pathStr.empty())
            return false;

        static std::string lastAssetsRoot;
        static std::string lastPath;
        static bool lastResult = false;
        if (lastAssetsRoot == Path::Assets && lastPath == pathStr)
            return lastResult;

        std::error_code ec;
        std::filesystem::path assetsRoot = std::filesystem::weakly_canonical(std::filesystem::path(Path::Assets), ec);
        if (ec)
            assetsRoot = std::filesystem::path(Path::Assets).lexically_normal();

        ec.clear();
        const std::filesystem::path path(pathStr);
        std::filesystem::path target = std::filesystem::weakly_canonical(path, ec);
        if (ec)
            target = path.lexically_normal();

        const std::filesystem::path rel = target.lexically_relative(assetsRoot);
        bool inside = !rel.empty() && !rel.is_absolute();
        if (inside)
        {
            const auto u8rel = rel.generic_u8string();
            const std::string relStr(reinterpret_cast<const char *>(u8rel.data()), u8rel.size());
            if (relStr == ".." || relStr.rfind("../", 0) == 0)
                inside = false;
        }

        lastAssetsRoot = Path::Assets;
        lastPath = pathStr;
        lastResult = inside;
        return lastResult;
    }

    static void DrawViewportDropOverlay(const ImVec2 &imageMin,
                                        const ImVec2 &imageMax,
                                        bool valid,
                                        const std::string &message)
    {
        ImDrawList *drawList = ImGui::GetWindowDrawList();
        const ImVec4 toneColor = ui::StatusColor(valid ? ui::StatusTone::Accent : ui::StatusTone::Warning);
        const ImU32 borderColor = ui::U32(toneColor);
        const ImU32 tintColor = ImGui::GetColorU32(ImVec4(toneColor.x, toneColor.y, toneColor.z, 0.08f));

        drawList->AddRectFilled(imageMin, imageMax, tintColor);
        drawList->AddRect(imageMin, imageMax, borderColor, 0.0f, 0, 3.0f);

        const ImVec2 textSize = ImGui::CalcTextSize(message.c_str());
        const ImVec2 padding(14.0f, 8.0f);
        const ImVec2 center((imageMin.x + imageMax.x) * 0.5f, (imageMin.y + imageMax.y) * 0.5f);
        const ImVec2 pillMin(center.x - textSize.x * 0.5f - padding.x, center.y - textSize.y * 0.5f - padding.y);
        const ImVec2 pillMax(center.x + textSize.x * 0.5f + padding.x, center.y + textSize.y * 0.5f + padding.y);

        const ImU32 pillBg = ImGui::GetColorU32(ImVec4(0.08f, 0.09f, 0.11f, 0.88f));
        const ImU32 textCol = ImGui::GetColorU32(ImVec4(0.96f, 0.97f, 0.99f, 1.0f));
        drawList->AddRectFilled(pillMin, pillMax, pillBg, 6.0f);
        drawList->AddRect(pillMin, pillMax, borderColor, 6.0f, 0, 2.0f);
        drawList->AddText(ImVec2(pillMin.x + padding.x, pillMin.y + padding.y), textCol, message.c_str());
    }

    void SceneView::HandleViewportDragDrop(const ImVec2 &imageMin, const ImVec2 &imageMax, const ImVec2 &imageSize)
    {
        const ImGuiID viewportDropId = ImGui::GetID("ViewportRuntimeUiDropTarget");
        if (!ImGui::BeginDragDropTargetCustom(ImRect(imageMin, imageMax), viewportDropId))
            return;

        std::string pathStr;
        if (const ImGuiPayload *payload = ui::AcceptAssetPathPayload(pathStr))
        {
            const std::filesystem::path path(pathStr);
            const std::string ext = ui::LowercaseExtension(path);
            const std::string filename = ui::PathFilenameUtf8(path);

            const bool isCookedModel = FileBrowser::IsCookedModelFile(path);
            const bool isSourceModel = !isCookedModel && FileBrowser::IsSourceModelFile(path);
            const bool isPrefab = (ext == ".peprefab");
            const bool isScript = (ext == ".lua");

            const ImVec2 mouse = ImGui::GetMousePos();
            const float nx = (imageSize.x > 0.0f) ? (mouse.x - imageMin.x) / imageSize.x : 0.0f;
            const float ny = (imageSize.y > 0.0f) ? (mouse.y - imageMin.y) / imageSize.y : 0.0f;

            bool previewValid = false;
            std::string previewText;
            NodeId *scriptTarget = nullptr;
            bool scriptInAssets = false;

            if (isCookedModel)
            {
                if (GUIState::s_modelLoading)
                {
                    previewText = "Model load/import already in progress; try again when finished.";
                }
                else
                {
                    previewValid = true;
                    previewText = "Drop to place model: " + filename;
                }
            }
            else if (isSourceModel)
            {
#if !defined(PE_WEB)
                if (GUIState::s_modelLoading)
                {
                    previewText = "Model load/import already in progress; try again when finished.";
                }
                else
                {
                    previewValid = true;
                    previewText = "Drop to import & place: " + filename + " (cooks to .pemesh)";
                }
#else
                previewText = "Source models require desktop import (.pemesh only on Web)";
#endif
            }
            else if (isPrefab)
            {
                previewValid = true;
                previewText = "Drop to instantiate prefab: " + filename;
            }
            else if (isScript)
            {
                scriptInAssets = IsPathInsideAssets(pathStr);
                if (!scriptInAssets)
                {
                    previewText = "Script must be inside Assets/: " + filename;
                }
                else
                {
                    scriptTarget = PerformObjectPicking(nx, ny, false, false);
                    Scene *activeScene = GetActiveScene();
                    if (scriptTarget && activeScene && activeScene->IsNodeAlive(scriptTarget))
                    {
                        previewValid = true;
                        previewText = "Drop to attach script to " + activeScene->GetNodeName(scriptTarget);
                    }
                    else
                    {
                        previewText = "Drop onto an object to attach script: " + filename;
                    }
                }
            }
            else
            {
                previewText = ext.empty() ? "Unsupported viewport drop" : ("Unsupported viewport drop: " + ext);
            }

            if (payload->IsPreview())
                DrawViewportDropOverlay(imageMin, imageMax, previewValid, previewText);

            if (payload->IsDelivery())
            {
                if (isCookedModel)
                {
                    if (GUIState::s_modelLoading.exchange(true))
                    {
                        PE_WARN("[Viewport] Model load/import already in progress; try again when finished.");
                    }
                    else
                    {
                        ThreadPool::GUI.Enqueue(
                            [path]()
                            {
                                try
                                {
                                    if (ModelAsset *m = ModelAsset::Load(path))
                                        EventSystem::PushEvent(EventType::ModelLoaded, m);
                                }
                                catch (const std::exception &e)
                                {
                                    PE_WARN("[Scene] Failed to load model: %s", e.what());
                                }
                                catch (...)
                                {
                                    PE_WARN("[Scene] Failed to load model: unknown error");
                                }
                                GUIState::s_modelLoading.store(false);
                            });
                    }
                }
                else if (isSourceModel)
                {
#if !defined(PE_WEB)
                    if (GUIState::s_modelLoading)
                    {
                        PE_WARN("[Viewport] Model load/import already in progress; try again when finished.");
                    }
                    else if (m_gui)
                    {
                        m_gui->ImportAndPlaceModelAsync(path);
                    }
#else
                    PE_WARN("[Viewport] Source models require desktop import (.pemesh only on Web): %s",
                            filename.c_str());
#endif
                }
                else if (isPrefab)
                {
                    if (RendererSystem *dropRenderer = GetGlobalSystem<RendererSystem>())
                    {
                        Scene &scene = dropRenderer->GetScene();
                        UndoRedo::Instance().RecordSnapshot(scene, "Instantiated Prefab");
                        SyncSceneBeforeMutation();

                        SceneNodeHandle handle = scene.InstantiatePrefab(path, nullptr);
                        if (handle.nodeId && scene.IsNodeAlive(handle.nodeId))
                        {
                            scene.MarkNodeDirty(handle.nodeId);
                            SelectionManager::Instance().Select(handle.nodeId, SelectionType::Node);
                            ImGui::SetWindowFocus("Properties");
                            if (m_gui)
                                m_gui->NotifyChange();
                        }
                        else
                        {
                            PE_WARN("[Viewport] Failed to instantiate prefab: %s", pathStr.c_str());
                        }
                    }
                }
                else if (isScript)
                {
                    if (!scriptInAssets)
                    {
                        PE_WARN("[Viewport] Script '%s' is outside Assets/ and cannot be attached.", pathStr.c_str());
                    }
                    else if (RendererSystem *dropRenderer = GetGlobalSystem<RendererSystem>())
                    {
                        Scene &scene = dropRenderer->GetScene();
                        if (!scriptTarget || !scene.IsNodeAlive(scriptTarget))
                        {
                            PE_WARN("[Viewport] Drop a .lua script directly onto an object in the viewport to attach it.");
                        }
                        else
                        {
                            UndoRedo::Instance().RecordSnapshot(scene, "Attached Script");
                            SyncSceneBeforeMutation();
                            scene.SetNodeScript(scriptTarget, pathStr);
                            scene.MarkNodeDirty(scriptTarget);
                            SelectionManager::Instance().Select(scriptTarget, SelectionType::Node);
                            if (m_gui)
                                m_gui->NotifyChange();
                        }
                    }
                }
                else
                {
                    PE_WARN("[Viewport] Unsupported drop '%s' (supported: .pemesh, source models, .peprefab, .lua)",
                            filename.c_str());
                }
            }
        }

        if (const ImGuiPayload *payload =
                ImGui::AcceptDragDropPayload(RuntimeUiAuthoring::kDragPayloadType, ImGuiDragDropFlags_AcceptPeekOnly))
        {
            if (payload->DataSize == sizeof(RuntimeUiAuthoring::DragPayload))
            {
                if (payload->IsPreview())
                    DrawViewportDropOverlay(imageMin, imageMax, true, "Drop to place UI element");

                if (payload->IsDelivery())
                {
                    const auto data = *static_cast<const RuntimeUiAuthoring::DragPayload *>(payload->Data);
                    if (RendererSystem *dropRenderer = GetGlobalSystem<RendererSystem>())
                    {
                        float surfaceWidth = 0.0f;
                        float surfaceHeight = 0.0f;
                        if (!GetRuntimeUiSurfaceSize(surfaceWidth, surfaceHeight))
                        {
                            surfaceWidth = imageSize.x;
                            surfaceHeight = imageSize.y;
                        }

                        const RuntimeUiAuthoring::ElementTemplate *element = RuntimeUiAuthoring::FindTemplate(data.type);
                        const vec2 elementSize = element ? element->size : vec2(240.0f, 120.0f);
                        const ImVec2 mouse = ImGui::GetMousePos();
                        const float surfaceX = (mouse.x - imageMin.x) * surfaceWidth / imageSize.x;
                        const float surfaceY = (mouse.y - imageMin.y) * surfaceHeight / imageSize.y;
                        const float x = glm::clamp(surfaceX - elementSize.x * 0.5f,
                                                   0.0f,
                                                   std::max(0.0f, surfaceWidth - elementSize.x));
                        const float y = glm::clamp(surfaceY - elementSize.y * 0.5f,
                                                   0.0f,
                                                   std::max(0.0f, surfaceHeight - elementSize.y));

                        Scene &scene = dropRenderer->GetScene();
                        UndoRedo::Instance().RecordSnapshot(scene, "Added UI Element");
                        SyncSceneBeforeMutation();

                        NodeId *node = RuntimeUiAuthoring::CreateNode(scene, data.type, vec2(x, y));
                        SelectionManager::Instance().Select(node, SelectionType::Node);
                        if (m_gui)
                            m_gui->NotifyChange();
                    }
                }
            }
        }

        ImGui::EndDragDropTarget();
    }

    NodeId *SceneView::PerformObjectPicking(float normalizedX, float normalizedY, bool cycle, bool select)
    {
        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        Scene &scene = renderer->GetScene();
        Camera *camera = scene.GetActiveCamera();

        if (!camera)
            return nullptr;

        vec3 rayOrigin(0.0f);
        vec3 rayDir(0.0f);
        if (!BuildViewportRay(camera, normalizedX, normalizedY, rayOrigin, rayDir))
            return nullptr;
        vec3 camPos = camera->GetPosition();

        struct Intersection
        {
            float t;
            NodeId *node;
        };
        std::vector<Intersection> intersections;

        uint32_t nodeCount = scene.GetNodeCount();
        for (uint32_t i = 0; i < nodeCount; i++)
        {
            NodeId *node = scene.GetNodeId(i);
            if (!scene.IsNodeHierarchyEnabled(node))
                continue;
            if (scene.GetMeshRef(node) < 0)
                continue;

            const AABB &aabb = scene.GetWorldAABB(node);

            vec3 minBound = aabb.min;
            vec3 maxBound = aabb.max;

            // Check if camera is inside the AABB
            if (camPos.x >= minBound.x && camPos.x <= maxBound.x &&
                camPos.y >= minBound.y && camPos.y <= maxBound.y &&
                camPos.z >= minBound.z && camPos.z <= maxBound.z)
            {
                continue;
            }

            vec3 invDir = 1.0f / rayDir;
            vec3 t1 = (minBound - rayOrigin) * invDir;
            vec3 t2 = (maxBound - rayOrigin) * invDir;

            vec3 tMin = min(t1, t2);
            vec3 tMax = max(t1, t2);

            float tNear = max(max(tMin.x, tMin.y), tMin.z);
            float tFar = min(min(tMax.x, tMax.y), tMax.z);

            if (tNear <= tFar && tFar >= 0.0f)
            {
                float t = tNear >= 0.0f ? tNear : tFar;
                intersections.push_back({t, node});
            }
        }

        auto &selection = SelectionManager::Instance();

        if (intersections.empty())
            return nullptr;

        // Sort by distance
        std::sort(intersections.begin(), intersections.end(), [](const Intersection &a, const Intersection &b)
                  { return a.t < b.t; });

        int selectIndex = 0;

        // Cyclic selection logic (only when actively selecting; hover/drop picks closest foreground object)
        if (select && selection.HasSelection() && selection.GetSelectionType() == SelectionType::Node)
        {
            NodeId *currentNode = selection.GetSelectedNode();

            for (int i = 0; i < static_cast<int>(intersections.size()); i++)
            {
                if (intersections[i].node == currentNode)
                {
                    selectIndex = cycle ? (i + 1) % static_cast<int>(intersections.size()) : i;
                    break;
                }
            }
        }

        if (select)
            selection.Select(intersections[selectIndex].node);
        return intersections[selectIndex].node;
    }

    namespace
    {
        // Copy-paste prompts for an external agent (Claude Code, Codex) attached through the editor MCP server.
        struct AgentPrompt
        {
            const char *label;
            const char *tooltip;
            const char *nodeText;  // %s = node name, %s = node id
            const char *sceneText; // used when the click hit no object
        };

        constexpr AgentPrompt kAgentPrompts[] = {
            {"Check this", "Ask the agent to inspect it and report anything that looks wrong.",
             "In the running PhasmaEditor (MCP server phasmaeditor), check scene node \"%s\" (%s). Use get_node_info, "
             "then report its transform, mesh, material and components and anything that looks wrong. Don't change it yet.",
             "In the running PhasmaEditor (MCP server phasmaeditor), check the open scene. Use get_scene_info and "
             "report anything that looks wrong (missing materials, bad transforms, disabled nodes, errors in the console). "
             "Don't change anything yet."},
            {"Explain this", "Ask the agent what it is and how it is set up.",
             "In the running PhasmaEditor (MCP server phasmaeditor), explain scene node \"%s\" (%s): what it is, "
             "how it is set up and which scripts or systems affect it. Use get_node_info.",
             "In the running PhasmaEditor (MCP server phasmaeditor), give me an overview of the open scene: main "
             "objects, lights, cameras and scripts. Use get_scene_info."},
            {"Fix this", "Ask the agent to find and fix problems, describing each change.",
             "In the running PhasmaEditor (MCP server phasmaeditor), find what's wrong with scene node \"%s\" (%s) "
             "and fix it through the editor tools. Describe each change.",
             "In the running PhasmaEditor (MCP server phasmaeditor), find problems in the open scene and fix them "
             "through the editor tools. Describe each change."},
        };

        std::string NodeRef(const NodeId *node)
        {
            return "node:" + std::to_string(node->index) + ":" + std::to_string(node->revision);
        }
    } // namespace

    void SceneView::OpenAgentContextMenu(float normalizedX, float normalizedY)
    {
        m_contextNode = PerformObjectPicking(normalizedX, normalizedY, false);
        ImGui::OpenPopup("##ViewportAgentMenu");
    }

    void SceneView::DrawAgentContextMenu()
    {
        if (!ImGui::BeginPopup("##ViewportAgentMenu"))
            return;

        Scene *scene = GetActiveScene();
        const bool hasNode = scene && m_contextNode && scene->IsNodeAlive(m_contextNode);
        const std::string name = hasNode ? scene->GetNodeName(m_contextNode) : std::string();
        const std::string ref = hasNode ? NodeRef(m_contextNode) : std::string();

        ImGui::TextDisabled("%s", hasNode ? name.c_str() : "Scene");
        ImGui::Separator();

        for (const AgentPrompt &prompt : kAgentPrompts)
        {
            if (ImGui::MenuItem(prompt.label))
            {
                char text[768];
                if (hasNode)
                    snprintf(text, sizeof(text), prompt.nodeText, name.c_str(), ref.c_str());
                else
                    snprintf(text, sizeof(text), "%s", prompt.sceneText);

                ImGui::SetClipboardText(text);
                PE_INFO("[Agent] \"%s\" request for %s copied to the clipboard - paste it (Ctrl+V) into your agent chat",
                        prompt.label,
                        hasNode ? name.c_str() : "the scene");
            }
            ui::ItemTooltip(prompt.tooltip);
        }

        if (hasNode)
        {
            ImGui::Separator();
            if (ImGui::MenuItem("Copy reference"))
            {
                const std::string text = "\"" + name + "\" (" + ref + ")";
                ImGui::SetClipboardText(text.c_str());
            }
            ui::ItemTooltip("Copy the node's name and id, e.g. to mention it in a longer request.");
        }

        ImGui::EndPopup();
    }

    vec3 GetDirectionFromRotation(const vec4 &rotation)
    {
        quat q = quat(rotation.w, rotation.x, rotation.y, rotation.z);
        vec3 dir = q * vec3(0, 0, -1);

        return glm::normalize(dir);
    }

    bool SceneView::DrawRuntimeUiTransformGizmo(const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        auto &selection = SelectionManager::Instance();
        if (!selection.HasSelection() || selection.GetSelectionType() != SelectionType::Node)
            return false;

        Scene &scene = GetGlobalSystem<RendererSystem>()->GetScene();
        NodeId *node = selection.GetSelectedNode();
        float x = 0.0f;
        float y = 0.0f;
        float w = 0.0f;
        float h = 0.0f;
        if (!GetRuntimeUiNodeRect(scene, node, x, y, w, h))
            return false;

        float surfaceWidth = 0.0f;
        float surfaceHeight = 0.0f;
        if (!GetRuntimeUiSurfaceSize(surfaceWidth, surfaceHeight))
            return false;

        const float sx = imageSize.x / surfaceWidth;
        const float sy = imageSize.y / surfaceHeight;
        ImRect rect(ImVec2(imageMin.x + x * sx, imageMin.y + y * sy),
                    ImVec2(imageMin.x + (x + w) * sx, imageMin.y + (y + h) * sy));

        ImDrawList *drawList = ImGui::GetWindowDrawList();
        const ImU32 border = IM_COL32(255, 214, 74, 255);
        const ImU32 fill = IM_COL32(255, 214, 74, 28);
        drawList->AddRectFilled(rect.Min, rect.Max, fill, 4.0f);
        drawList->AddRect(rect.Min, rect.Max, border, 4.0f, 0, 2.0f);

        ImGuizmo::SetOrthographic(true);
        ImGuizmo::SetDrawlist(ImGui::GetWindowDrawList());
        ImGuizmo::SetRect(imageMin.x, imageMin.y, imageSize.x, imageSize.y);

        const bool isRightClick = ImGui::IsMouseDown(ImGuiMouseButton_Right) && ImGui::IsWindowFocused();
        ImGuizmo::Enable(!isRightClick);

        ImGuizmo::OPERATION op = ImGuizmo::TRANSLATE;
        if (selection.GetGizmoOperation() == GizmoOperation::Scale)
            op = ImGuizmo::SCALE;

        mat4 view(1.0f);
        mat4 projection = glm::orthoRH_NO(0.0f, surfaceWidth, surfaceHeight, 0.0f, -1.0f, 1.0f);
        mat4 matrix = glm::translate(mat4(1.0f), vec3(x + w * 0.5f, y + h * 0.5f, 0.0f)) *
                      glm::scale(mat4(1.0f), vec3(w, h, 1.0f));

        if (ImGuizmo::Manipulate(value_ptr(view), value_ptr(projection), op, ImGuizmo::LOCAL, value_ptr(matrix)))
        {
            float t[3] = {};
            float r[3] = {};
            float s[3] = {};
            ImGuizmo::DecomposeMatrixToComponents(value_ptr(matrix), t, r, s);

            float newW = std::max(std::fabs(s[0]), 1.0f);
            float newH = std::max(std::fabs(s[1]), 1.0f);
            // Ctrl snaps to an absolute pixel grid (not steps from the drag start) so elements line up.
            const bool snapping = ImGui::GetIO().KeyCtrl;
            const float grid = selection.UiGizmoSnap();
            if (snapping && op == ImGuizmo::SCALE)
            {
                newW = std::max(std::round(newW / grid) * grid, grid);
                newH = std::max(std::round(newH / grid) * grid, grid);
            }
            float newX = t[0] - newW * 0.5f;
            float newY = t[1] - newH * 0.5f;
            if (snapping && op == ImGuizmo::TRANSLATE)
            {
                newX = std::round(newX / grid) * grid;
                newY = std::round(newY / grid) * grid;
            }
            if (std::isfinite(newX) && std::isfinite(newY) &&
                std::isfinite(newW) && std::isfinite(newH))
                SetRuntimeUiNodeRect(scene, node, x, y, w, h, newX, newY, newW, newH);
        }

        return true;
    }

    void SceneView::DrawSkinnedStrip2DIkGizmo(const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        auto &selection = SelectionManager::Instance();
        if (!selection.HasSelection() || selection.GetSelectionType() != SelectionType::Node)
            return;

        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        if (!renderer)
            return;

        Scene &scene = renderer->GetScene();
        NodeId *node = selection.GetSelectedNode();
        if (!node || !scene.IsNodeAlive(node) || !scene.NodeUsesSkinnedStrip2D(node))
            return;

        AnimationSystem *anim = GetGlobalSystem<AnimationSystem>();
        Camera *camera = scene.GetActiveCamera();
        if (!anim || !camera)
            return;

        auto &state = skinned_strip_2d_editor::GetState(scene, node);
        const mat4 nodeWorld = ComputeNodeWorldMatrix(scene, node);
        const vec3 targetWorld = vec3(nodeWorld * vec4(state.ikTargetLocal, 0.0f, 1.0f));
        const mat4 viewProj = camera->GetProjectionNoJitter() * camera->GetView();

        ImVec2 targetScreen;
        if (!ProjectWorldToViewport(targetWorld, viewProj, imageMin, imageSize, targetScreen))
            return;

        ImDrawList *drawList = ImGui::GetWindowDrawList();
        const ImU32 lineColor = IM_COL32(63, 205, 190, 180);
        const ImU32 fillColor = IM_COL32(63, 205, 190, 230);
        const ImU32 hoverColor = IM_COL32(255, 226, 102, 255);
        std::vector<vec2> jointPositions;
        if (skinned_strip_2d_editor::GetPoseJointPositionsLocal(scene, node, state, jointPositions))
        {
            ImVec2 previousScreen;
            bool hasPrevious = false;
            for (const vec2 &jointLocal : jointPositions)
            {
                const vec3 jointWorld = vec3(nodeWorld * vec4(jointLocal, 0.0f, 1.0f));
                ImVec2 jointScreen;
                if (!ProjectWorldToViewport(jointWorld, viewProj, imageMin, imageSize, jointScreen))
                {
                    hasPrevious = false;
                    continue;
                }

                drawList->AddCircleFilled(jointScreen, 3.5f, IM_COL32(63, 205, 190, 180), 12);
                if (hasPrevious)
                    drawList->AddLine(previousScreen, jointScreen, lineColor, 1.5f);
                previousScreen = jointScreen;
                hasPrevious = true;
            }

            if (!jointPositions.empty())
            {
                const vec3 rootWorld = vec3(nodeWorld * vec4(jointPositions.front(), 0.0f, 1.0f));
                ImVec2 rootScreen;
                if (ProjectWorldToViewport(rootWorld, viewProj, imageMin, imageSize, rootScreen))
                    drawList->AddLine(rootScreen, targetScreen, IM_COL32(63, 205, 190, 95), 1.0f);
            }
        }

        constexpr float kRadius = 8.0f;
        ImGui::SetCursorScreenPos(ImVec2(targetScreen.x - kRadius, targetScreen.y - kRadius));
        ImGui::InvisibleButton("##skinned_strip_2d_ik_target", ImVec2(kRadius * 2.0f, kRadius * 2.0f));

        const bool hovered = ImGui::IsItemHovered();
        const bool active = ImGui::IsItemActive();
        s_stripIkGizmoHovered = hovered;
        s_stripIkGizmoActive = active;

        drawList->AddCircleFilled(targetScreen, kRadius, (hovered || active) ? hoverColor : fillColor, 24);
        drawList->AddCircle(targetScreen, kRadius + 2.0f, IM_COL32(24, 38, 38, 220), 24, 1.5f);
        drawList->AddCircle(targetScreen, kRadius + 4.0f, lineColor, 24, 1.0f);

        if (hovered)
            ui::TooltipText("Drag IK target");

        if (!active || ImGui::IsMouseDown(ImGuiMouseButton_Right))
            return;

        vec2 localTarget(0.0f);
        if (!ScreenPointToStripLocalXY(scene, node, camera, ImGui::GetMousePos(), imageMin, imageSize, localTarget))
            return;

        state.ikTargetLocal = localTarget;
        if (skinned_strip_2d_editor::SolveIk(anim, scene, node, state) && m_gui)
            m_gui->NotifyChange();
    }

    void SceneView::DrawTransformGizmo(const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        auto &selection = SelectionManager::Instance();
        if (!selection.HasSelection())
            return;

        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        Camera *cam = renderer->GetScene().GetActiveCamera();
        if (!cam)
            return;

        ImGuizmo::SetOrthographic(cam->IsOrthographic());
        ImGuizmo::SetDrawlist(ImGui::GetWindowDrawList());
        ImGuizmo::SetRect(imageMin.x, imageMin.y, imageSize.x, imageSize.y);

        // Disable interaction if Right Mouse Button is held down inside this window
        const bool isRightClick = ImGui::IsMouseDown(ImGuiMouseButton_Right) && ImGui::IsWindowFocused();
        ImGuizmo::Enable(!isRightClick);

        // --- Build matrices for ImGuizmo in RH space ---
        // Engine is LH, so convert view to RH.
        glm::mat4 viewLH = cam->GetView();
        glm::mat4 viewRH = GizmoUtils::FlipHandedness(viewLH);

        float aspect = cam->GetAspect();
        float nearPlane = glm::max(0.001f, cam->GetNearPlane());
        float farPlane = 1000.0f;
        glm::mat4 projRH;
        if (cam->IsOrthographic())
        {
            float halfHeight = glm::max(0.001f, cam->GetOrthographicSize()) * 0.5f;
            float halfWidth = halfHeight * aspect;
            projRH = glm::orthoRH_NO(-halfWidth, halfWidth, -halfHeight, halfHeight, nearPlane, farPlane);
        }
        else
        {
            projRH = glm::perspectiveRH_NO(cam->Fovy(), aspect, nearPlane, farPlane);
        }

        // Match Vulkan viewport Y direction so camera pitch maps correctly
        projRH[1][1] *= -1.0f;

        // Operation
        ImGuizmo::OPERATION op = ImGuizmo::TRANSLATE;
        switch (selection.GetGizmoOperation())
        {
        case GizmoOperation::Rotate:
            op = ImGuizmo::ROTATE;
            break;
        case GizmoOperation::Scale:
            op = ImGuizmo::SCALE;
            break;
        default:
            op = ImGuizmo::TRANSLATE;
            break;
        }

        // Emitters support translate and rotate (no scale)
        if (selection.GetSelectionType() == SelectionType::Emitter && op == ImGuizmo::SCALE)
            op = ImGuizmo::TRANSLATE;

        const ImGuizmo::MODE mode = selection.IsGizmoLocal() ? ImGuizmo::LOCAL : ImGuizmo::WORLD;
        const float step = selection.GizmoSnap(op == ImGuizmo::ROTATE  ? GizmoOperation::Rotate
                                               : op == ImGuizmo::SCALE ? GizmoOperation::Scale
                                                                       : GizmoOperation::Translate);
        const float snap[3] = {step, step, step};
        const float *snapping = ImGui::GetIO().KeyCtrl ? snap : nullptr;

        // selection context
        GizmoUtils::SelectionContext ctx = GizmoUtils::GetSelectionContext();
        if (!ctx.valid)
            return;

        glm::mat4 matrixLH = ctx.matrix;
        glm::mat4 matrixRH = GizmoUtils::FlipHandedness(matrixLH);

        // --- Manipulate in RH space ---
        if (ImGuizmo::Manipulate(glm::value_ptr(viewRH), glm::value_ptr(projRH), op, mode, glm::value_ptr(matrixRH), nullptr, snapping))
        {
            // Convert back to LH
            matrixLH = GizmoUtils::FlipHandedness(matrixRH);
            GizmoUtils::ApplySelectionContext(ctx, matrixLH);
        }
    }

    void SceneView::DrawOrientationGizmo(const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        if (!renderer)
            return;
        Camera *camera = renderer->GetScene().GetActiveCamera();
        const ui::OrientationGizmoResult gizmo = ui::DrawOrientationGizmo(camera, imageMin, imageSize);
        s_orientationGizmoHovered = gizmo.hovered;
        s_orientationGizmoActive = gizmo.active;
        if (gizmo.clicked)
            GizmoUtils::ApplyCameraOrientationFromDirection(camera, gizmo.direction);
    }

    vec3 GetSpotDirection(const vec4 &rotation)
    {
        quat q = quat(rotation.w, rotation.x, rotation.y, rotation.z);
        vec3 dir = q * vec3(0, 0, -1);

        return glm::normalize(dir);
    }

    void SceneView::DrawGizmos(const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        s_orientationGizmoHovered = false;
        s_orientationGizmoActive = false;
        s_stripIkGizmoHovered = false;
        s_stripIkGizmoActive = false;

        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 imageMax(imageMin.x + imageSize.x, imageMin.y + imageSize.y);

        dl->PushClipRect(imageMin, imageMax, true);

        ImGuizmo::BeginFrame();

        const bool runtimeUiGizmoActive = GUIState::s_useTransformGizmo && DrawRuntimeUiTransformGizmo(imageMin, imageSize);
        if (!runtimeUiGizmoActive)
        {
            DrawSkinnedStrip2DIkGizmo(imageMin, imageSize);
            if (GUIState::s_useTransformGizmo && !s_stripIkGizmoHovered && !s_stripIkGizmoActive)
                DrawTransformGizmo(imageMin, imageSize);
        }

        if (GUIState::s_useLightGizmos)
            DrawLightGizmos(imageMin, imageSize);

        DrawVolumeGizmos(imageMin, imageSize);
        if (GUIState::s_useNavMeshGizmos)
            DrawNavMeshGizmos(imageMin, imageSize);
        if (GUIState::s_useProbeGridGizmos)
            DrawProbeGridGizmos(imageMin, imageSize);
        if (GUIState::s_useProbeGridGizmos || Settings::Get<SceneSettings>().draw_gi_probes)
            DrawProbeInfluence(imageMin, imageSize);
        if (GUIState::s_useAudioGizmos)
            DrawAudioGizmos(imageMin, imageSize);
        if (GUIState::s_useEmitterGizmos)
            DrawEmitterGizmos(imageMin, imageSize);
        if (GUIState::s_usePhysics2DGizmos)
            DrawPhysics2DGizmos(imageMin, imageSize);
        DrawCameraGizmos(imageMin, imageSize);
        if (GUIState::s_useOrientationGizmo)
            DrawOrientationGizmo(imageMin, imageSize);

        dl->PopClipRect();
    }

    bool SceneView::DrawGizmoIcon(const vec3 &pos, const char *icon, const mat4 &viewProj, const ImVec2 &imageMin, const ImVec2 &imageSize, bool isSelected, const char *id)
    {
        vec4 clipPos = viewProj * vec4(pos, 1.0f);
        if (clipPos.w <= 0.0f)
            return false;

        vec2 ndcPos = vec2(clipPos) / clipPos.w;
        if (!isSelected && (ndcPos.x < -1.0f || ndcPos.x > 1.0f || ndcPos.y < -1.0f || ndcPos.y > 1.0f))
            return false;

        float x = (ndcPos.x * 0.5f + 0.5f) * imageSize.x + imageMin.x;
        float y = (ndcPos.y * 0.5f + 0.5f) * imageSize.y + imageMin.y;

        float scale = isSelected ? 2.0f : 1.0f;
        ImVec2 textSize = ImGui::CalcTextSize(icon);
        textSize.x *= scale;
        textSize.y *= scale;

        // Clamp to window bounds to avoid scrollbars
        x = glm::clamp(x, imageMin.x + textSize.x * 0.5f, imageMin.x + imageSize.x - textSize.x * 0.5f);
        y = glm::clamp(y, imageMin.y + textSize.y * 0.5f, imageMin.y + imageSize.y - textSize.y * 0.5f);

        ImVec2 iconPos(x - textSize.x * 0.5f, y - textSize.y * 0.5f);

        ImGui::SetCursorScreenPos(iconPos);
        ImGui::SetWindowFontScale(scale);
        ImGui::PushStyleColor(ImGuiCol_Text, isSelected ? ImVec4(1, 1, 0, 1) : ImVec4(1, 1, 1, 1));
        ImGui::Text("%s", icon);
        ImGui::PopStyleColor();
        ImGui::SetWindowFontScale(1.0f);

        // Disable identification button interaction if Right Mouse Button is held down
        ImGuiButtonFlags flags = ImGuiButtonFlags_None;
        if (ImGui::IsMouseDown(ImGuiMouseButton_Right))
            flags |= ImGuiButtonFlags_PressedOnClickRelease; // Or something that prevents click?
                                                             // Actually, better to just check it here.

        ImGui::SetCursorScreenPos(iconPos);
        bool pressed = ImGui::InvisibleButton(id, textSize);
        ui::ItemTooltip("Select this viewport gizmo.");
        return pressed && !ImGui::IsMouseDown(ImGuiMouseButton_Right);
    }

    void SceneView::DrawLightGizmos(const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        Scene &scene = renderer->GetScene();
        Camera *camera = scene.GetActiveCamera();

        if (!camera)
            return;

        mat4 view = camera->GetView();
        mat4 proj = camera->GetProjectionNoJitter();
        mat4 viewProj = proj * view;

        // --- Helper for updating gizmo icon and selection ---
        auto checkGizmoIcon = [&](const vec3 &pos, const char *icon, LightType type, int index)
        {
            NodeId *lightNode = nullptr;
            if (type == LightType::Point && index < (int)scene.GetPointLights().size())
                lightNode = scene.GetPointLights()[index].nodeId;
            else if (type == LightType::Spot && index < (int)scene.GetSpotLights().size())
                lightNode = scene.GetSpotLights()[index].nodeId;
            else if (type == LightType::Directional && index < (int)scene.GetDirectionalLights().size())
                lightNode = scene.GetDirectionalLights()[index].nodeId;
            else if (type == LightType::Area && index < (int)scene.GetAreaLights().size())
                lightNode = scene.GetAreaLights()[index].nodeId;

            std::string id = "##LightIcon" + std::to_string((int)type) + "_" + std::to_string(index);
            auto &sel = SelectionManager::Instance();
            bool isSelected = lightNode && sel.GetSelectionType() == SelectionType::Node &&
                              sel.GetSelectedNode() == lightNode;

            if (DrawGizmoIcon(pos, icon, viewProj, imageMin, imageSize, isSelected, id.c_str()))
            {
                if (lightNode)
                    sel.Select(lightNode, SelectionType::Node);
            }
            return isSelected;
        };

        // --- Helper for drawing light visuals (Ring, Cone, etc.) ---
        auto drawLightVisuals = [&](const vec3 &pos, LightType type, int index)
        {
            ImU32 gizmoColor = IM_COL32(255, 255, 0, 255);

            if (type == LightType::Point)
            {
                float radius = scene.GetPointLights()[index].position.w;
                if (radius > 0.0f)
                {
                    GizmoUtils::DrawRing(pos, radius, vec3(1, 0, 0), viewProj, imageMin, imageSize, gizmoColor);
                    GizmoUtils::DrawRing(pos, radius, vec3(0, 1, 0), viewProj, imageMin, imageSize, gizmoColor);
                    GizmoUtils::DrawRing(pos, radius, vec3(0, 0, 1), viewProj, imageMin, imageSize, gizmoColor);
                }
            }
            else if (type == LightType::Spot)
            {
                float range = scene.GetSpotLights()[index].position.w;
                float innerAngle = scene.GetSpotLights()[index].params.x;
                float falloff = scene.GetSpotLights()[index].params.y;
                float outerAngle = innerAngle + falloff;

                vec3 dir = GetSpotDirection(scene.GetSpotLights()[index].rotation);
                vec3 baseCenter = pos + dir * range;

                float innerRadius = range * tan(glm::radians(innerAngle));
                GizmoUtils::DrawRing(baseCenter, innerRadius, dir, viewProj, imageMin, imageSize, gizmoColor);

                float outerRadius = range * tan(glm::radians(outerAngle));
                GizmoUtils::DrawRing(baseCenter, outerRadius, dir, viewProj, imageMin, imageSize, gizmoColor);

                // Draw lines from tip to base (Inner)
                ImDrawList *drawList = ImGui::GetWindowDrawList();
                vec3 tangent = glm::normalize(glm::cross(dir, vec3(0, 1, 0)));
                if (glm::length(tangent) < 0.001f)
                    tangent = glm::normalize(glm::cross(dir, vec3(1, 0, 0)));
                vec3 bitangent = glm::cross(dir, tangent);

                vec3 pts[4] = {
                    baseCenter + tangent * outerRadius,
                    baseCenter - tangent * outerRadius,
                    baseCenter + bitangent * outerRadius,
                    baseCenter - bitangent * outerRadius};

                for (int k = 0; k < 4; k++)
                {
                    vec4 clipP1 = viewProj * vec4(pos, 1.0f);
                    vec4 clipP2 = viewProj * vec4(pts[k], 1.0f);

                    if (clipP1.w > 0 && clipP2.w > 0)
                    {
                        vec2 ndcP1 = vec2(clipP1) / clipP1.w;
                        vec2 ndcP2 = vec2(clipP2) / clipP2.w;

                        ImVec2 sP1, sP2;
                        sP1.x = (ndcP1.x * 0.5f + 0.5f) * imageSize.x + imageMin.x;
                        sP1.y = (ndcP1.y * 0.5f + 0.5f) * imageSize.y + imageMin.y;
                        sP2.x = (ndcP2.x * 0.5f + 0.5f) * imageSize.x + imageMin.x;
                        sP2.y = (ndcP2.y * 0.5f + 0.5f) * imageSize.y + imageMin.y;

                        drawList->AddLine(sP1, sP2, gizmoColor, 2.0f);
                    }
                }

                // Draw central direction line
                vec4 clipP1 = viewProj * vec4(pos, 1.0f);
                vec4 clipP2 = viewProj * vec4(baseCenter, 1.0f);
                if (clipP1.w > 0 && clipP2.w > 0)
                {
                    vec2 ndcP1 = vec2(clipP1) / clipP1.w;
                    vec2 ndcP2 = vec2(clipP2) / clipP2.w;
                    ImVec2 sP1, sP2;
                    sP1.x = (ndcP1.x * 0.5f + 0.5f) * imageSize.x + imageMin.x;
                    sP1.y = (ndcP1.y * 0.5f + 0.5f) * imageSize.y + imageMin.y;
                    sP2.x = (ndcP2.x * 0.5f + 0.5f) * imageSize.x + imageMin.x;
                    sP2.y = (ndcP2.y * 0.5f + 0.5f) * imageSize.y + imageMin.y;

                    drawList->AddLine(sP1, sP2, gizmoColor, 1.0f);
                }
            }
            else if (type == LightType::Area)
            {
                float width = scene.GetAreaLights()[index].size.x;
                float height = scene.GetAreaLights()[index].size.y;
                vec3 dir = GetDirectionFromRotation(scene.GetAreaLights()[index].rotation);

                vec3 right = glm::normalize(glm::cross(dir, vec3(0, 1, 0)));
                if (glm::length(right) < 0.001f)
                    right = glm::normalize(glm::cross(dir, vec3(1, 0, 0)));
                vec3 up = glm::normalize(glm::cross(right, dir));

                vec3 center = pos;
                vec3 pts[4] = {
                    center + (right * width * 0.5f) + (up * height * 0.5f),
                    center - (right * width * 0.5f) + (up * height * 0.5f),
                    center - (right * width * 0.5f) - (up * height * 0.5f),
                    center + (right * width * 0.5f) - (up * height * 0.5f)};

                ImDrawList *drawList = ImGui::GetWindowDrawList();

                for (int k = 0; k < 4; k++)
                {
                    vec3 pA = pts[k];
                    vec3 pB = pts[(k + 1) % 4];

                    vec4 clipP1 = viewProj * vec4(pA, 1.0f);
                    vec4 clipP2 = viewProj * vec4(pB, 1.0f);

                    if (clipP1.w > 0 && clipP2.w > 0)
                    {
                        vec2 ndcP1 = vec2(clipP1) / clipP1.w;
                        vec2 ndcP2 = vec2(clipP2) / clipP2.w;

                        ImVec2 sP1, sP2;
                        sP1.x = (ndcP1.x * 0.5f + 0.5f) * imageSize.x + imageMin.x;
                        sP1.y = (ndcP1.y * 0.5f + 0.5f) * imageSize.y + imageMin.y;
                        sP2.x = (ndcP2.x * 0.5f + 0.5f) * imageSize.x + imageMin.x;
                        sP2.y = (ndcP2.y * 0.5f + 0.5f) * imageSize.y + imageMin.y;

                        drawList->AddLine(sP1, sP2, gizmoColor, 2.0f);
                    }
                }

                // Direction Line
                float range = scene.GetAreaLights()[index].position.w;
                vec3 end = center + dir * range;
                vec4 clipP1 = viewProj * vec4(center, 1.0f);
                vec4 clipP2 = viewProj * vec4(end, 1.0f);

                if (clipP1.w > 0 && clipP2.w > 0)
                {
                    vec2 ndcP1 = vec2(clipP1) / clipP1.w;
                    vec2 ndcP2 = vec2(clipP2) / clipP2.w;
                    ImVec2 sP1, sP2;
                    sP1.x = (ndcP1.x * 0.5f + 0.5f) * imageSize.x + imageMin.x;
                    sP1.y = (ndcP1.y * 0.5f + 0.5f) * imageSize.y + imageMin.y;
                    sP2.x = (ndcP2.x * 0.5f + 0.5f) * imageSize.x + imageMin.x;
                    sP2.y = (ndcP2.y * 0.5f + 0.5f) * imageSize.y + imageMin.y;

                    drawList->AddLine(sP1, sP2, gizmoColor, 1.0f);
                }
            }
            else if (type == LightType::Directional)
            {
                const auto &dirLight = scene.GetDirectionalLights()[index];
                glm::quat rot = glm::quat(dirLight.rotation.w, dirLight.rotation.x, dirLight.rotation.y, dirLight.rotation.z);
                vec3 dir = glm::normalize(rot * vec3(0, 0, -1));
                vec3 center = pos;
                vec3 end = center + dir * 2.0f;

                ImDrawList *drawList = ImGui::GetWindowDrawList();

                vec4 clipP1 = viewProj * vec4(center, 1.0f);
                vec4 clipP2 = viewProj * vec4(end, 1.0f);

                if (clipP1.w > 0 && clipP2.w > 0)
                {
                    vec2 ndcP1 = vec2(clipP1) / clipP1.w;
                    vec2 ndcP2 = vec2(clipP2) / clipP2.w;
                    ImVec2 sP1, sP2;
                    sP1.x = (ndcP1.x * 0.5f + 0.5f) * imageSize.x + imageMin.x;
                    sP1.y = (ndcP1.y * 0.5f + 0.5f) * imageSize.y + imageMin.y;
                    sP2.x = (ndcP2.x * 0.5f + 0.5f) * imageSize.x + imageMin.x;
                    sP2.y = (ndcP2.y * 0.5f + 0.5f) * imageSize.y + imageMin.y;

                    drawList->AddLine(sP1, sP2, gizmoColor, 2.0f);
                }

                GizmoUtils::DrawRing(center, 0.5f, dir, viewProj, imageMin, imageSize, gizmoColor);
            }
        };

        // Point Lights
        for (int i = 0; i < (int)scene.GetPointLights().size(); i++)
        {
            if (!scene.IsNodeHierarchyEnabled(scene.GetPointLights()[i].nodeId))
                continue;
            if (checkGizmoIcon(vec3(scene.GetPointLights()[i].position), ICON_FA_LIGHTBULB, LightType::Point, i))
                drawLightVisuals(vec3(scene.GetPointLights()[i].position), LightType::Point, i);
        }

        // Spot Lights
        for (int i = 0; i < (int)scene.GetSpotLights().size(); i++)
        {
            if (!scene.IsNodeHierarchyEnabled(scene.GetSpotLights()[i].nodeId))
                continue;
            if (checkGizmoIcon(vec3(scene.GetSpotLights()[i].position), ICON_FA_LIGHTBULB, LightType::Spot, i))
                drawLightVisuals(vec3(scene.GetSpotLights()[i].position), LightType::Spot, i);
        }

        // Directional Lights
        for (int i = 0; i < (int)scene.GetDirectionalLights().size(); i++)
        {
            if (!scene.IsNodeHierarchyEnabled(scene.GetDirectionalLights()[i].nodeId))
                continue;
            if (checkGizmoIcon(vec3(scene.GetDirectionalLights()[i].position), ICON_FA_SUN, LightType::Directional, i))
                drawLightVisuals(vec3(scene.GetDirectionalLights()[i].position), LightType::Directional, i);
        }

        // Area Lights
        for (int i = 0; i < (int)scene.GetAreaLights().size(); i++)
        {
            if (!scene.IsNodeHierarchyEnabled(scene.GetAreaLights()[i].nodeId))
                continue;
            if (checkGizmoIcon(vec3(scene.GetAreaLights()[i].position), ICON_FA_LIGHTBULB, LightType::Area, i))
                drawLightVisuals(vec3(scene.GetAreaLights()[i].position), LightType::Area, i);
        }
    }

    // The baked navigation mesh's polygon edges (blue), lifted off the floor.
    void SceneView::DrawNavMeshGizmos(const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        auto *nav = GetGlobalSystem<NavigationSystem>();
        if (!renderer || !nav)
            return;
        Camera *camera = renderer->GetScene().GetActiveCamera();
        if (!camera)
            return;
        const mat4 viewProj = camera->GetProjectionNoJitter() * camera->GetView();
        ImDrawList *drawList = ImGui::GetWindowDrawList();
        const std::vector<vec3> &segments = nav->DebugSegments();
        const vec3 lift(0.0f, 0.03f, 0.0f); // just above the surface the mesh lies on
        for (size_t i = 0; i + 1 < segments.size(); i += 2)
        {
            ImVec2 a, b;
            if (ProjectWorldToViewport(segments[i] + lift, viewProj, imageMin, imageSize, a) &&
                ProjectWorldToViewport(segments[i + 1] + lift, viewProj, imageMin, imageSize, b))
                drawList->AddLine(a, b, IM_COL32(80, 170, 255, 210), 1.5f);
        }
    }

    namespace
    {
        void DrawProbeCascadeBounds(ImDrawList *drawList,
                                    const vec3 &origin,
                                    const vec3 &extent,
                                    const mat4 &viewProj,
                                    const ImVec2 &imageMin,
                                    const ImVec2 &imageSize,
                                    ImU32 color)
        {
            static const int kEdges[12][2] = {
                {0, 1}, {0, 2}, {0, 4}, {1, 3}, {1, 5}, {2, 3}, {2, 6}, {3, 7}, {4, 5}, {4, 6}, {5, 7}, {6, 7}};

            ImVec2 corners[8];
            bool projected[8];
            for (int c = 0; c < 8; ++c)
            {
                const vec3 corner = origin + extent * vec3(c & 1, (c >> 1) & 1, (c >> 2) & 1);
                projected[c] = ProjectWorldToViewport(corner, viewProj, imageMin, imageSize, corners[c]);
            }

            for (const auto &edge : kEdges)
            {
                if (projected[edge[0]] && projected[edge[1]])
                    drawList->AddLine(corners[edge[0]], corners[edge[1]], color, 1.5f);
            }
        }

        const ImU32 kProbeCascadeColors[GlobalIlluminationPass::kCascades] = {
            IM_COL32(255, 210, 60, 230), IM_COL32(90, 220, 120, 230), IM_COL32(80, 170, 255, 230), IM_COL32(220, 110, 255, 230)};

        // Lines from `position` to the 8 probes of `cascade` that ProbeCascadeIrradiance blends there, each as strong
        // as its trilinear weight times `scale` (the cascade's share at a cascade edge).
        void DrawCascadeInfluence(const GlobalIlluminationPass::ProbeUniforms &probes,
                                  uint32_t cascade,
                                  const vec3 &position,
                                  float scale,
                                  const mat4 &viewProj,
                                  const ImVec2 &imageMin,
                                  const ImVec2 &imageSize)
        {
            ImVec2 from;
            if (!ProjectWorldToViewport(position, viewProj, imageMin, imageSize, from))
                return;

            const vec3 origin(probes.originSpacing[cascade]);
            const vec3 spacing(probes.spacing[cascade]);
            const float last = static_cast<float>(probes.gridSize - 1);
            const vec3 grid = glm::clamp((position - origin) / spacing, vec3(0.f), vec3(last));
            const vec3 base = glm::min(glm::floor(grid), vec3(last - 1.f));
            const vec3 fraction = glm::clamp(grid - base, vec3(0.f), vec3(1.f));
            const ImU32 rgb = kProbeCascadeColors[cascade] & IM_COL32(255, 255, 255, 0);
            ImDrawList *drawList = ImGui::GetWindowDrawList();
            for (int corner = 0; corner < 8; ++corner)
            {
                const vec3 offset(corner & 1, (corner >> 1) & 1, (corner >> 2) & 1);
                const vec3 trilinear = glm::mix(vec3(1.f) - fraction, fraction, offset);
                const float weight = trilinear.x * trilinear.y * trilinear.z * scale;
                ImVec2 to;
                if (!ProjectWorldToViewport(origin + (base + offset) * spacing, viewProj, imageMin, imageSize, to))
                    continue;

                const ImU32 color = rgb | IM_COL32(0, 0, 0, static_cast<int>(70.f + 185.f * weight));
                drawList->AddLine(from, to, color, 1.f + 3.f * weight);
                drawList->AddCircleFilled(to, 3.f + 3.f * weight, color, 12);
            }
        }

        // A coarser cascade's probe a cell inside the next finer cascade, which shading never reads (ProbeGizmos.hlsl).
        bool IsInnerCoarseProbe(const GlobalIlluminationPass::ProbeUniforms &probes,
                                uint32_t cascade,
                                const vec3 &position)
        {
            if (cascade == 0)
                return false;

            const vec3 grid = (position - vec3(probes.originSpacing[cascade - 1])) / vec3(probes.spacing[cascade - 1]);
            const float last = static_cast<float>(probes.gridSize) - 2.f;
            return glm::all(glm::greaterThanEqual(grid, vec3(1.f))) && glm::all(glm::lessThanEqual(grid, vec3(last)));
        }
    } // namespace

    // GI world probes as dots over everything, with each cascade's bounds: shows probes the depth-tested sphere gizmo
    // (Gizmos > GI Probes) hides, such as a layer just under a floor.
    void SceneView::DrawProbeGridGizmos(const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        auto *gi = GetGlobalComponent<GlobalIlluminationPass>();
        if (!renderer || !gi || !Settings::Get<SceneSettings>().global_illumination || gi->GetProbeCount() == 0)
            return;

        Camera *camera = renderer->GetScene().GetActiveCamera();
        if (!camera)
            return;

        const mat4 viewProj = camera->GetProjectionNoJitter() * camera->GetView();
        ImDrawList *drawList = ImGui::GetWindowDrawList();
        const GlobalIlluminationPass::ProbeUniforms &probes = gi->GetProbeData();
        const uint32_t n = probes.gridSize;
        for (uint32_t cascade = 0; cascade < probes.cascadeCount; ++cascade)
        {
            const vec3 origin(probes.originSpacing[cascade]);
            const vec3 spacing(probes.spacing[cascade]);
            const ImU32 color = kProbeCascadeColors[cascade];
            DrawProbeCascadeBounds(drawList,
                                   origin,
                                   spacing * static_cast<float>(n - 1),
                                   viewProj,
                                   imageMin,
                                   imageSize,
                                   color);

            for (uint32_t i = 0; i < n * n * n; ++i)
            {
                const vec3 position = origin + vec3(i % n, (i / n) % n, i / (n * n)) * spacing;
                if (IsInnerCoarseProbe(probes, cascade, position))
                    continue;

                ImVec2 screen;
                if (ProjectWorldToViewport(position, viewProj, imageMin, imageSize, screen))
                    drawList->AddCircleFilled(screen, 3.f, color, 8);
            }
        }
    }

    // The selected node's world probes (with GI Probes or GI Probe Grid on): a line from its pivot to each probe
    // ProbeLighting blends there, stronger for more trilinear weight; over a cascade's outer cell the next cascade's
    // probes too. Facing and visibility are left out, so a blocked probe still gets its line.
    void SceneView::DrawProbeInfluence(const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        auto *gi = GetGlobalComponent<GlobalIlluminationPass>();
        Camera *camera = renderer ? renderer->GetScene().GetActiveCamera() : nullptr;
        auto &sel = SelectionManager::Instance();
        const bool nodeSelected = sel.GetSelectionType() == SelectionType::Node ||
                                  sel.GetSelectionType() == SelectionType::Mesh;
        NodeId *node = nodeSelected ? sel.GetSelectedNode() : nullptr;
        const bool probesLive = gi && Settings::Get<SceneSettings>().global_illumination && gi->GetProbeCount() > 0;
        if (!node || !camera || !probesLive)
            return;

        const vec3 position(renderer->GetScene().GetWorldMatrix(node)[3]);
        const GlobalIlluminationPass::ProbeUniforms &probes = gi->GetProbeData();
        const float last = static_cast<float>(probes.gridSize - 1);
        for (uint32_t cascade = 0; cascade < probes.cascadeCount; ++cascade)
        {
            const vec3 grid = (position - vec3(probes.originSpacing[cascade])) / vec3(probes.spacing[cascade]);
            const bool inside = glm::all(glm::greaterThanEqual(grid, vec3(0.f))) &&
                                glm::all(glm::lessThanEqual(grid, vec3(last)));
            if (!inside)
                continue;

            // ProbeCascadeAt's edge: cells to the nearest boundary; ProbeLighting hands over to the next cascade there.
            const vec3 distance = glm::min(grid, vec3(last) - grid);
            const float share = glm::smoothstep(0.f, 1.f, std::min(distance.x, std::min(distance.y, distance.z)));
            const mat4 viewProj = camera->GetProjectionNoJitter() * camera->GetView();
            DrawCascadeInfluence(probes, cascade, position, share, viewProj, imageMin, imageSize);
            if (share < 1.f && cascade + 1 < probes.cascadeCount)
                DrawCascadeInfluence(probes, cascade + 1, position, 1.f - share, viewProj, imageMin, imageSize);

            return;
        }
    }

    namespace
    {
        void DrawSphereRings(const vec3 &center,
                             float radius,
                             const mat4 &viewProj,
                             const ImVec2 &imageMin,
                             const ImVec2 &imageSize,
                             ImU32 color)
        {
            GizmoUtils::DrawRing(center, radius, vec3(1, 0, 0), viewProj, imageMin, imageSize, color);
            GizmoUtils::DrawRing(center, radius, vec3(0, 1, 0), viewProj, imageMin, imageSize, color);
            GizmoUtils::DrawRing(center, radius, vec3(0, 0, 1), viewProj, imageMin, imageSize, color);
        }

        // A closed outline of `local` XY points, turned by `angle` about Z and moved to `origin` (a 2D physics shape).
        void DrawOutline2D(const std::vector<vec2> &local,
                           const vec3 &origin,
                           float angle,
                           const mat4 &viewProj,
                           const ImVec2 &imageMin,
                           const ImVec2 &imageSize,
                           ImU32 color)
        {
            const float c = std::cos(angle);
            const float s = std::sin(angle);
            ImDrawList *drawList = ImGui::GetWindowDrawList();
            ImVec2 previous;
            bool previousOk = false;
            for (size_t i = 0; i <= local.size(); ++i)
            {
                const vec2 &p = local[i % local.size()];
                const vec3 world = origin + vec3(p.x * c - p.y * s, p.x * s + p.y * c, 0.f);
                ImVec2 screen;
                const bool ok = ProjectWorldToViewport(world, viewProj, imageMin, imageSize, screen);
                if (ok && previousOk)
                    drawList->AddLine(previous, screen, color, 1.5f);

                previous = screen;
                previousOk = ok;
            }
        }

        // Physics2DSystem's shape (box2d: centred on the body, capsules along local Y) as XY points.
        std::vector<vec2> Physics2DOutline(const Physics2DBodyDesc &desc)
        {
            if (desc.shapeType == Physics2DShapeType::Box)
            {
                const vec2 half(desc.width * 0.5f, desc.height * 0.5f);
                return {vec2(-half.x, -half.y), vec2(half.x, -half.y), vec2(half.x, half.y), vec2(-half.x, half.y)};
            }

            const bool capsule = desc.shapeType == Physics2DShapeType::Capsule;
            const float radius = capsule ? desc.capsuleRadius : desc.radius;
            const float segment = capsule ? std::max(0.f, desc.capsuleHeight - 2.f * radius) : 0.f;
            std::vector<vec2> points;
            for (int i = 0; i <= 32; ++i)
            {
                const float a = 6.2831853f * static_cast<float>(i) / 32.f;
                const float y = std::sin(a) * radius + (i <= 16 ? 0.5f : -0.5f) * segment;
                points.emplace_back(std::cos(a) * radius, y);
            }

            return points;
        }
    } // namespace

    // Audio sources: an icon per node (click to select); for the selected spatial source its min (solid) and max
    // (faint) distance.
    void SceneView::DrawAudioGizmos(const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        auto *audio = GetGlobalSystem<AudioSystem>();
        Camera *camera = renderer ? renderer->GetScene().GetActiveCamera() : nullptr;
        if (!audio || !camera)
            return;

        Scene &scene = renderer->GetScene();
        const mat4 viewProj = camera->GetProjectionNoJitter() * camera->GetView();
        auto &sel = SelectionManager::Instance();
        for (uint32_t i = 0; i < scene.GetNodeCount(); ++i)
        {
            NodeId *node = scene.GetNodeId(i);
            const bool hasAudio = scene.GetComponentFlags(node) & Component_Audio;
            const AudioSourceDesc *desc = hasAudio ? audio->GetSourceDesc(node) : nullptr;
            if (!desc || !scene.IsNodeHierarchyEnabled(node))
                continue;

            const vec3 position(scene.GetWorldMatrix(node)[3]);
            const bool selected = sel.GetSelectionType() == SelectionType::Node && sel.GetSelectedNode() == node;
            const std::string id = "##AudioIcon" + std::to_string(i);
            if (DrawGizmoIcon(position, ICON_FA_VOLUME_HIGH, viewProj, imageMin, imageSize, selected, id.c_str()))
                sel.Select(node, SelectionType::Node);

            if (selected && desc->spatial)
            {
                const ImU32 solid = IM_COL32(90, 220, 255, 255);
                const ImU32 faint = IM_COL32(90, 220, 255, 90);
                DrawSphereRings(position, desc->minDistance, viewProj, imageMin, imageSize, solid);
                DrawSphereRings(position, desc->maxDistance, viewProj, imageMin, imageSize, faint);
            }
        }
    }

    // Particle emitters: an icon each (click to select); for the selected one its spawn radius and base velocity.
    void SceneView::DrawEmitterGizmos(const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        Camera *camera = renderer ? renderer->GetScene().GetActiveCamera() : nullptr;
        ParticleManager *particles = renderer ? renderer->GetScene().GetParticleManager() : nullptr;
        if (!camera || !particles)
            return;

        const mat4 viewProj = camera->GetProjectionNoJitter() * camera->GetView();
        auto &sel = SelectionManager::Instance();
        const auto &emitters = particles->GetEmitters();
        for (int i = 0; i < static_cast<int>(emitters.size()); ++i)
        {
            const vec3 position(emitters[i].position);
            const bool selected = sel.GetSelectionType() == SelectionType::Emitter &&
                                  sel.GetSelectedEmitterIndex() == i;
            const std::string id = "##EmitterIcon" + std::to_string(i);
            if (DrawGizmoIcon(position, ICON_FA_FIRE, viewProj, imageMin, imageSize, selected, id.c_str()))
                sel.SelectEmitter(i);

            if (!selected)
                continue;

            const ImU32 color = IM_COL32(255, 150, 60, 255);
            DrawSphereRings(position, emitters[i].physics.y, viewProj, imageMin, imageSize, color);

            ImVec2 from, to;
            const vec3 tip = position + vec3(emitters[i].velocity);
            const bool visible = ProjectWorldToViewport(position, viewProj, imageMin, imageSize, from) &&
                                 ProjectWorldToViewport(tip, viewProj, imageMin, imageSize, to);
            if (visible)
            {
                ImGui::GetWindowDrawList()->AddLine(from, to, color, 2.f);
                ImGui::GetWindowDrawList()->AddCircleFilled(to, 4.f, color);
            }
        }
    }

    // 2D physics bodies: each shape outline in the XY plane at its node, green dynamic, grey static or kinematic,
    // cyan sensors.
    void SceneView::DrawPhysics2DGizmos(const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        auto *physics = GetGlobalSystem<Physics2DSystem>();
        Camera *camera = renderer ? renderer->GetScene().GetActiveCamera() : nullptr;
        if (!physics || !camera)
            return;

        Scene &scene = renderer->GetScene();
        const mat4 viewProj = camera->GetProjectionNoJitter() * camera->GetView();
        for (uint32_t i = 0; i < scene.GetNodeCount(); ++i)
        {
            NodeId *node = scene.GetNodeId(i);
            const bool hasBody = scene.GetComponentFlags(node) & Component_Physics2D;
            const Physics2DBodyDesc *desc = hasBody ? physics->GetBodyDesc(node) : nullptr;
            if (!desc || !scene.IsNodeHierarchyEnabled(node))
                continue;

            const mat4 &world = scene.GetWorldMatrix(node);
            const float angle = std::atan2(world[0][1], world[0][0]);
            ImU32 color = IM_COL32(120, 230, 120, 230);
            if (desc->isSensor)
                color = IM_COL32(90, 200, 235, 230);
            else if (desc->bodyType != Physics2DBodyType::Dynamic)
                color = IM_COL32(170, 170, 170, 230);

            DrawOutline2D(Physics2DOutline(*desc), vec3(world[3]), angle, viewProj, imageMin, imageSize, color);
        }
    }

    // Trigger zones (yellow) and physics colliders (green solid, cyan trigger) as world-space wireframes.
    void SceneView::DrawVolumeGizmos(const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        if (!renderer)
            return;
        Scene &scene = renderer->GetScene();
        Camera *camera = scene.GetActiveCamera();
        if (!camera)
            return;

        const mat4 viewProj = camera->GetProjectionNoJitter() * camera->GetView();
        ImDrawList *drawList = ImGui::GetWindowDrawList();
        auto &sel = SelectionManager::Instance();
        NodeId *selectedNode = sel.GetSelectionType() == SelectionType::Node ? sel.GetSelectedNode() : nullptr;

        // Unit-cube corners (bit0=x, bit1=y, bit2=z) and the 12 edges between adjacent corners.
        static const int kEdges[12][2] = {
            {0, 1}, {0, 2}, {0, 4}, {1, 3}, {1, 5}, {2, 3}, {2, 6}, {3, 7}, {4, 5}, {4, 6}, {5, 7}, {6, 7}};

        auto drawBox = [&](const mat4 &world, ImU32 color, float thickness)
        {
            ImVec2 screen[8];
            bool ok[8];
            for (int c = 0; c < 8; ++c)
            {
                const vec3 local((c & 1) ? 0.5f : -0.5f, (c & 2) ? 0.5f : -0.5f, (c & 4) ? 0.5f : -0.5f);
                const vec4 wp = world * vec4(local, 1.0f);
                ok[c] = ProjectWorldToViewport(vec3(wp.x, wp.y, wp.z), viewProj, imageMin, imageSize, screen[c]);
            }
            for (const auto &e : kEdges)
                if (ok[e[0]] && ok[e[1]])
                    drawList->AddLine(screen[e[0]], screen[e[1]], color, thickness);
        };

        // Arc c + cos(a)*u + sin(a)*v for a in [a0, a1] (u, v carry the radius).
        auto drawArc = [&](const vec3 &c, const vec3 &u, const vec3 &v, float a0, float a1, ImU32 color, float thickness)
        {
            const int segs = std::max(2, static_cast<int>(32.0f * (a1 - a0) / 6.2831853f));
            ImVec2 prev{};
            bool prevOk = false;
            for (int s = 0; s <= segs; ++s)
            {
                const float a = a0 + (a1 - a0) * static_cast<float>(s) / segs;
                ImVec2 sp;
                const bool ok = ProjectWorldToViewport(c + std::cos(a) * u + std::sin(a) * v, viewProj, imageMin, imageSize, sp);
                if (ok && prevOk)
                    drawList->AddLine(prev, sp, color, thickness);
                prev = sp;
                prevOk = ok;
            }
        };

        // Sphere gizmo: 3 great circles in the world XY/XZ/YZ planes, so non-uniform scale still reads as a sphere.
        auto drawSphere = [&](const vec3 &center, float radius, ImU32 color, float thickness)
        {
            const vec3 x(radius, 0, 0), y(0, radius, 0), z(0, 0, radius);
            drawArc(center, x, y, 0.0f, 6.2831853f, color, thickness);
            drawArc(center, x, z, 0.0f, 6.2831853f, color, thickness);
            drawArc(center, y, z, 0.0f, 6.2831853f, color, thickness);
        };

        // Trigger Zones draw a yellow box/sphere gizmo (brighter/thicker when selected). The sphere's radius is
        // the largest world half-extent, matching Scene::VolumeDistanceOutside.
        for (uint32_t i = 0; i < scene.GetNodeCount(); ++i)
        {
            NodeId *node = scene.GetNodeId(i);
            if (!scene.IsNodeHierarchyEnabled(node))
                continue;
            NodeTriggerZoneTag *zone = scene.GetTriggerZoneForNode(node);
            if (!zone)
                continue;
            const bool selected = node == selectedNode;
            const float thickness = selected ? 3.0f : 2.0f;
            const ImU32 color = selected ? IM_COL32(255, 225, 120, 255) : IM_COL32(235, 195, 90, 205);
            const mat4 &world = scene.GetWorldMatrix(node);
            if (zone->shape == ZoneShape::Sphere)
                drawSphere(vec3(world[3]),
                           std::max({glm::length(vec3(world[0])), glm::length(vec3(world[1])), glm::length(vec3(world[2]))}) * 0.5f,
                           color, thickness);
            else
                drawBox(world, color, thickness);
        }

#ifdef PE_PHYSICS
        // Colliders sit at the node origin with the node's rotation, sized by ScaledColliderSize: what Jolt
        // simulates, which shows a mesh whose origin is off its centre. ponytail: ConvexHull and Mesh shapes
        // are skipped (the mesh itself shows them); draw Jolt's hull edges if a mismatch needs debugging.
        PhysicsSystem *physics = GetGlobalSystem<PhysicsSystem>();
        if (!physics)
            return;
        auto drawCollider = [&](NodeId *node)
        {
            // Trigger zones own their body and already drew it yellow above.
            if (!(scene.GetComponentFlags(node) & Component_Physics) || !scene.IsNodeHierarchyEnabled(node) ||
                scene.GetTriggerZoneForNode(node))
                return;
            const PhysicsBodyDesc *desc = physics->GetBodyDesc(node);
            if (!desc)
                return;
            const mat4 &world = scene.GetWorldMatrix(node);
            const vec3 scale(glm::length(vec3(world[0])), glm::length(vec3(world[1])), glm::length(vec3(world[2])));
            const vec3 pos(world[3]);
            const vec3 ax = vec3(world[0]) / std::max(scale.x, 1e-6f);
            const vec3 ay = vec3(world[1]) / std::max(scale.y, 1e-6f);
            const vec3 az = vec3(world[2]) / std::max(scale.z, 1e-6f);
            const vec3 size = ScaledColliderSize(*desc, scale);
            const bool selected = node == selectedNode;
            const float thickness = selected ? 2.5f : 1.5f;
            const ImU32 color = desc->isTrigger ? (selected ? IM_COL32(120, 235, 255, 255) : IM_COL32(90, 200, 235, 200))
                                                : (selected ? IM_COL32(140, 255, 140, 255) : IM_COL32(90, 220, 110, 200));

            // Joint (orange): a ring on the pivot, the hinge / slider axis through it, a line to a distance joint's other end.
            const PhysicsJointDesc &joint = desc->joint;
            if (joint.type != PhysicsJointType::None)
            {
                const ImU32 jointColor = selected ? IM_COL32(255, 170, 70, 255) : IM_COL32(240, 150, 60, 200);
                const vec3 pivot = vec3(world * vec4(joint.anchor, 1.0f));
                auto line = [&](const vec3 &a, const vec3 &b)
                {
                    ImVec2 sa, sb;
                    if (ProjectWorldToViewport(a, viewProj, imageMin, imageSize, sa) &&
                        ProjectWorldToViewport(b, viewProj, imageMin, imageSize, sb))
                        drawList->AddLine(sa, sb, jointColor, thickness);
                };
                ImVec2 pivotScreen;
                if (ProjectWorldToViewport(pivot, viewProj, imageMin, imageSize, pivotScreen))
                    drawList->AddCircle(pivotScreen, 5.0f, jointColor, 12, thickness);
                if ((joint.type == PhysicsJointType::Hinge || joint.type == PhysicsJointType::Slider) &&
                    glm::length(joint.axis) > 1e-6f)
                {
                    const vec3 dir = glm::normalize(mat3(ax, ay, az) * joint.axis) * 0.6f;
                    line(pivot - dir, pivot + dir);
                }
                else if (joint.type == PhysicsJointType::Distance)
                {
                    NodeId *other = scene.FindNodeByName(joint.connectedNode);
                    line(pivot, other ? vec3(scene.GetWorldMatrix(other) * vec4(joint.connectedAnchor, 1.0f)) : joint.connectedAnchor);
                }
            }
            if (desc->shapeType == PhysicsShapeType::ConvexHull || desc->shapeType == PhysicsShapeType::Mesh)
                return;
            switch (desc->shapeType)
            {
            case PhysicsShapeType::Sphere:
                drawSphere(pos, size.x, color, thickness);
                break;
            case PhysicsShapeType::Capsule:
            {
                // Jolt capsules run along local Y: two rings joined by four lines, capped by half circles.
                const float r = size.x, hh = size.y;
                const vec3 top = pos + ay * hh, bottom = pos - ay * hh;
                drawArc(top, ax * r, az * r, 0.0f, 6.2831853f, color, thickness);
                drawArc(bottom, ax * r, az * r, 0.0f, 6.2831853f, color, thickness);
                for (const vec3 &side : {ax * r, -ax * r, az * r, -az * r})
                {
                    ImVec2 a, b;
                    if (ProjectWorldToViewport(top + side, viewProj, imageMin, imageSize, a) &&
                        ProjectWorldToViewport(bottom + side, viewProj, imageMin, imageSize, b))
                        drawList->AddLine(a, b, color, thickness);
                }
                for (const vec3 &u : {ax * r, az * r})
                {
                    drawArc(top, u, ay * r, 0.0f, 3.1415927f, color, thickness);
                    drawArc(bottom, u, -ay * r, 0.0f, 3.1415927f, color, thickness);
                }
                break;
            }
            default:
                drawBox(mat4(vec4(ax * size.x * 2.0f, 0.0f), vec4(ay * size.y * 2.0f, 0.0f), vec4(az * size.z * 2.0f, 0.0f),
                             vec4(pos, 1.0f)),
                        color, thickness);
                break;
            }
        };
        if (GUIState::s_useColliderGizmos)
        {
            for (uint32_t i = 0; i < scene.GetNodeCount(); ++i)
                drawCollider(scene.GetNodeId(i));
        }
        else if (selectedNode)
        {
            drawCollider(selectedNode);
        }
#endif
    }

    void SceneView::DrawCameraGizmos(const ImVec2 &imageMin, const ImVec2 &imageSize)
    {
        if (!GUIState::s_useCameraGizmos)
            return;

        RendererSystem *renderer = GetGlobalSystem<RendererSystem>();
        Scene &scene = renderer->GetScene();
        Camera *activeCamera = scene.GetActiveCamera();
        if (!activeCamera)
            return;

        mat4 view = activeCamera->GetView();
        mat4 proj = activeCamera->GetProjectionNoJitter();
        mat4 viewProj = proj * view;

        auto &cameras = scene.GetCameras();
        auto &selection = SelectionManager::Instance();

        for (int i = 0; i < (int)cameras.size(); i++)
        {
            if (i == 0)
                continue; // Hide gizmo for the main active camera

            Camera *camera = cameras[i];
            NodeId *camNode = camera->GetNodeId();
            if (camNode && !scene.IsNodeHierarchyEnabled(camNode))
                continue;

            vec3 pos = camera->GetPosition();
            bool isSelected = camNode && selection.GetSelectionType() == SelectionType::Node &&
                              selection.GetSelectedNode() == camNode;

            std::string iconId = "##CameraIcon" + std::to_string(i);
            if (DrawGizmoIcon(pos, ICON_FA_VIDEO, viewProj, imageMin, imageSize, isSelected, iconId.c_str()))
            {
                if (camNode)
                    selection.Select(camNode, SelectionType::Node);
            }

            if (isSelected)
            {
                // Draw Frustum
                mat4 invCamVP = camera->GetInvViewProjection();
                // If camera uses infinite far plane, we use a finite far plane for visualization
                mat4 visualProj = camera->GetProjectionNoJitter();
                // The standard projection has far at 0 for infinite reverse-z.
                // Let's just use the inverse view projection and clamp NDC Z.
                // Actually, let's use a fixed far distance like 10.0 for visualization if it's infinite.

                bool isInfinite = camera->GetFarPlane() >= 3.402823466e+38F; // FLT_MAX
                float nearPlane = camera->GetNearPlane();
                float farZ = camera->IsOrthographic() ? 0.0f : (isInfinite ? 0.00001f : (nearPlane / camera->GetFarPlane()));

                vec4 frustumCornersNDC[8] = {
                    vec4(-1, -1, 1, 1), vec4(1, -1, 1, 1), vec4(1, 1, 1, 1), vec4(-1, 1, 1, 1),            // Near (z=1 in reverse-z)
                    vec4(-1, -1, farZ, 1), vec4(1, -1, farZ, 1), vec4(1, 1, farZ, 1), vec4(-1, 1, farZ, 1) // "Far"
                };

                ImVec2 cornersScreen[8];
                bool valid[8];
                for (int j = 0; j < 8; j++)
                {
                    vec4 worldPos = invCamVP * frustumCornersNDC[j];
                    worldPos /= worldPos.w;

                    vec4 activeClipPos = viewProj * vec4(vec3(worldPos), 1.0f);
                    valid[j] = activeClipPos.w > 0.0f;
                    if (valid[j])
                    {
                        vec2 activeNdc = vec2(activeClipPos) / activeClipPos.w;
                        cornersScreen[j].x = (activeNdc.x * 0.5f + 0.5f) * imageSize.x + imageMin.x;
                        cornersScreen[j].y = (activeNdc.y * 0.5f + 0.5f) * imageSize.y + imageMin.y;
                    }
                }

                ImDrawList *drawList = ImGui::GetWindowDrawList();
                ImU32 frustumColor = IM_COL32(255, 255, 0, 255);

                auto drawClippedLine = [&](int a, int b)
                {
                    if (valid[a] && valid[b])
                        drawList->AddLine(cornersScreen[a], cornersScreen[b], frustumColor, 1.0f);
                };

                for (int j = 0; j < 4; j++)
                {
                    drawClippedLine(j, (j + 1) % 4); // Near Plane
                    if (!isInfinite)
                        drawClippedLine(j + 4, ((j + 1) % 4) + 4); // Far Plane
                    drawClippedLine(j, j + 4);                     // Connections
                }
            }
        }
    }
} // namespace pe
