#include "AskPhasma.h"

#include "API/RHI.h"
#include "Base/Path.h"
#include "Base/Settings.h"
#include "Camera/Camera.h"
#include "ECS/Context.h"
#include "GUI/GUI.h"
#include "GUI/Helpers.h"
#include "GUI/UndoRedo.h"
#include "GUI/Widgets/Console.h"
#include "GUI/Widgets/Hierarchy.h"
#include "GUI/Widgets/ScriptEditor.h"
#include "Particles/ParticleManager.h"
#include "Render/SceneRenderGraph.h"
#include "Scene/Scene.h"
#include "Scene/SelectionManager.h"
#include "Script/ScriptSystem.h"
#include "Systems/RendererSystem.h"
#include "imgui/imgui.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string_view>

namespace pe
{
    namespace
    {
        Scene *CurrentScene()
        {
            auto *renderer = GetGlobalSystem<RendererSystem>();
            return renderer ? &renderer->GetScene() : nullptr;
        }

        Camera *ActiveCamera(Scene *scene)
        {
            if (!scene || scene->GetCameras().empty())
                return nullptr;

            return scene->GetActiveCamera();
        }

        std::string Trim(std::string s)
        {
            const auto isSpace = [](unsigned char c)
            {
                return std::isspace(c) != 0;
            };

            s.erase(s.begin(), std::find_if_not(s.begin(), s.end(), isSpace));
            s.erase(std::find_if_not(s.rbegin(), s.rend(), isSpace).base(), s.end());
            return s;
        }

        std::string Lower(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c)
                           {
                               return static_cast<char>(std::tolower(c));
                           });
            return s;
        }

        bool ContainsAny(const std::string &haystack, std::initializer_list<const char *> needles)
        {
            for (const char *needle : needles)
            {
                if (needle && haystack.find(needle) != std::string::npos)
                    return true;
            }

            return false;
        }

        bool IsFiniteVec3(const vec3 &v)
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        vec3 ComputeCameraEulerFromDirection(const vec3 &currentEuler, const vec3 &direction)
        {
            const float len = glm::length(direction);
            if (!std::isfinite(len) || len < 1e-6f)
                return currentEuler;

            const vec3 front = direction / len;
            if (!IsFiniteVec3(front))
                return currentEuler;

            const float pitch = -std::asin(glm::clamp(front.y, -1.0f, 1.0f));
            float yaw = currentEuler.y;
            if (std::abs(front.x) > 1e-5f || std::abs(front.z) > 1e-5f)
                yaw = std::atan2(front.x, front.z);

            return vec3(pitch, yaw, 0.0f);
        }

        std::array<float, 3> PackVec3(const vec3 &v)
        {
            return {v.x, v.y, v.z};
        }

        bool Vec3Matches(const std::array<float, 3> &a, const vec3 &b, float eps = 1e-3f)
        {
            return std::abs(a[0] - b.x) <= eps &&
                   std::abs(a[1] - b.y) <= eps &&
                   std::abs(a[2] - b.z) <= eps;
        }

        std::array<float, 16> PackMat4(const mat4 &m)
        {
            std::array<float, 16> out{};
            for (int c = 0; c < 4; ++c)
            {
                for (int r = 0; r < 4; ++r)
                    out[static_cast<size_t>(c * 4 + r)] = m[c][r];
            }

            return out;
        }

        bool MatricesMatch(const std::array<float, 16> &a, const mat4 &b, float eps = 1e-4f)
        {
            for (int c = 0; c < 4; ++c)
            {
                for (int r = 0; r < 4; ++r)
                {
                    const float diff = std::abs(a[static_cast<size_t>(c * 4 + r)] - b[c][r]);
                    if (diff > eps)
                        return false;
                }
            }

            return true;
        }

        bool IsIdentityMatrix(const mat4 &m, float eps = 1e-4f)
        {
            const mat4 id(1.0f);
            for (int c = 0; c < 4; ++c)
            {
                for (int r = 0; r < 4; ++r)
                {
                    if (std::abs(m[c][r] - id[c][r]) > eps)
                        return false;
                }
            }

            return true;
        }

        std::string FormatVec3(const vec3 &v)
        {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "(%.2f, %.2f, %.2f)", v.x, v.y, v.z);
            return buf;
        }

        std::string FormatFloat(float v, const char *suffix = "")
        {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.2f%s", v, suffix ? suffix : "");
            return buf;
        }

        const char *QualityTierName(int tierValue)
        {
            switch (ResolveQualityTier(tierValue))
            {
            case QualityTier::Low:
                return "Low";
            case QualityTier::Medium:
                return "Medium";
            case QualityTier::High:
                return "High";
            case QualityTier::Ultra:
                return "Ultra";
            case QualityTier::Custom:
                return "Custom";
            default:
                return "High";
            }
        }

        const char *LightTypeName(LightType type)
        {
            switch (type)
            {
            case LightType::Directional:
                return "Directional";
            case LightType::Point:
                return "Point";
            case LightType::Spot:
                return "Spot";
            case LightType::Area:
                return "Area";
            default:
                return "Light";
            }
        }

        std::vector<std::string> DescribeComponentFlags(uint32_t flags)
        {
            std::vector<std::string> names;
            if (flags & Component_Mesh)
                names.push_back("Mesh");
            if (flags & Component_Light)
                names.push_back("Light");
            if (flags & Component_Camera)
                names.push_back("Camera");
            if (flags & Component_Script)
                names.push_back("Script");
            if (flags & Component_Physics)
                names.push_back("Physics3D");
            if (flags & Component_Physics2D)
                names.push_back("Physics2D");
            if (flags & Component_Audio)
                names.push_back("Audio");
            if (flags & Component_Skybox)
                names.push_back("Skybox");
            if (flags & Component_RuntimeUi)
                names.push_back("RuntimeUI");
            if (flags & Component_Prefab)
                names.push_back("Prefab");
            if (flags & Component_Sprite)
                names.push_back("Sprite");
            if (flags & Component_SceneSettings)
                names.push_back("SceneSettings");
            if (flags & Component_TriggerZone)
                names.push_back("TriggerZone");
            if (flags & Component_VoxelWorld)
                names.push_back("VoxelWorld");
            if (flags & Component_Terrain)
                names.push_back("Terrain");
            if (flags & Component_GpuPending)
                names.push_back("GpuPending");

            return names;
        }

        std::string JoinStrings(const std::vector<std::string> &items, const char *sep = ", ")
        {
            std::string out;
            for (size_t i = 0; i < items.size(); ++i)
            {
                if (i > 0)
                    out += sep;
                out += items[i];
            }

            return out;
        }

        std::filesystem::path PathFromUtf8Safe(const std::string &utf8)
        {
            try
            {
                return std::filesystem::path(
                    std::u8string_view(reinterpret_cast<const char8_t *>(utf8.data()), utf8.size()));
            }
            catch (...)
            {
                return {};
            }
        }

        bool AssetPathExists(const std::string &rawPath, bool isScriptPath)
        {
            if (rawPath.empty())
                return true;

            if (isScriptPath && rawPath.rfind("cpp:", 0) == 0)
                return true;

            std::error_code ec;
            const std::filesystem::path input = PathFromUtf8Safe(rawPath);
            if (input.empty())
                return false;

            if (input.is_absolute())
                return std::filesystem::exists(input, ec) || HasGamePackAsset(input);

            const std::string &assets = Path::AssetsPath();
            const std::string &runtimeAssets = Path::RuntimeAssetsPath();
            const std::string &root = Path::RootPath();

            auto existsAt = [&](const std::filesystem::path &candidate)
            {
                return std::filesystem::exists(candidate, ec) || HasGamePackAsset(candidate);
            };

            if (!assets.empty())
            {
                const std::filesystem::path assetsPath = PathFromUtf8Safe(assets);
                if (!assetsPath.empty())
                {
                    if (existsAt(assetsPath / input))
                        return true;

                    std::filesystem::path assetsNorm = assetsPath.lexically_normal();
                    if (assetsNorm.filename().empty() && assetsNorm.has_parent_path())
                        assetsNorm = assetsNorm.parent_path();

                    if (assetsNorm.has_parent_path() && existsAt(assetsNorm.parent_path() / input))
                        return true;
                }
            }

            if (!runtimeAssets.empty())
            {
                const std::filesystem::path runtimeAssetsPath = PathFromUtf8Safe(runtimeAssets);
                if (!runtimeAssetsPath.empty())
                {
                    if (existsAt(runtimeAssetsPath / input))
                        return true;

                    std::string rel = rawPath;
                    std::replace(rel.begin(), rel.end(), '\\', '/');
                    if (rel.rfind("Assets/", 0) == 0 || rel.rfind("assets/", 0) == 0)
                    {
                        const std::filesystem::path relPath = PathFromUtf8Safe(rel.substr(7));
                        if (!relPath.empty() && existsAt(runtimeAssetsPath / relPath))
                            return true;
                    }
                }
            }

            if (!root.empty())
            {
                const std::filesystem::path rootPath = PathFromUtf8Safe(root);
                if (!rootPath.empty() && existsAt(rootPath / input))
                    return true;
            }

            return false;
        }

        // The same rule as SceneRequestsHDR, without the HDR setting itself.
        std::string HdrForcedReason(const SceneSettings &settings)
        {
            if (settings.linear_color)
                return "Linear Color";

            if (!RHII.GetCaps().rayTracing)
                return {};

            if (IsPathTracing(settings.render_mode))
                return "Path Tracing";

            if (settings.NeedsProbeTracing())
                return settings.global_illumination ? "Global Illumination" : "Ray-Traced Reflections";

            return {};
        }

        struct SelectionSummary
        {
            bool hasSelection = false;
            std::string type = "None";
            std::string name = "(None)";
            NodeId *node = nullptr;
            std::vector<std::string> components;
            bool hasPosition = false;
            vec3 position = vec3(0.0f);
            std::string scriptPath;
            std::vector<std::string> issues;
        };

        SelectionSummary GatherSelectionSummary(Scene *scene,
                                                const std::unordered_set<const NodeId *> &nodesWithMissingScript)
        {
            SelectionSummary info;
            const auto &selection = SelectionManager::Instance();
            if (!scene || !selection.HasSelection())
                return info;

            const SelectionType selType = selection.GetSelectionType();
            if (selType == SelectionType::Node || selType == SelectionType::Mesh)
            {
                NodeId *node = selection.GetSelectedNode();
                if (!scene->IsNodeAlive(node))
                    return info;

                info.hasSelection = true;
                info.type = "Node";
                info.node = node;
                info.name = scene->GetNodeName(node);

                const uint32_t flags = scene->GetComponentFlags(node);
                info.components = DescribeComponentFlags(flags);

                const mat4 &world = scene->GetWorldMatrix(node);
                info.hasPosition = true;
                info.position = vec3(world[3]);

                if (!scene->IsNodeEnabled(node))
                    info.issues.push_back("Node is disabled.");
                else if (!scene->IsNodeHierarchyEnabled(node))
                    info.issues.push_back("An ancestor node in the hierarchy is disabled.");

                if (flags & Component_Script)
                {
                    info.scriptPath = scene->GetNodeScriptPath(node);
                    if (nodesWithMissingScript.count(node) > 0)
                        info.issues.push_back("Attached script file is missing on disk: " + info.scriptPath);

                    if (auto *scriptSystem = GetGlobalSystem<ScriptSystem>())
                    {
                        if (NodeScriptInstance *inst = scriptSystem->FindNodeInstance(node);
                            inst && !inst->lastError.empty())
                        {
                            info.issues.push_back("Script error: " + inst->lastError);
                        }
                    }
                }

                if (flags & Component_Mesh)
                {
                    const auto &refs = scene->GetMeshRefs(node);
                    if (refs.empty())
                    {
                        info.issues.push_back("Mesh component has no mesh references.");
                    }
                    else
                    {
                        int invalidCount = 0;
                        int emptyCount = 0;
                        for (int meshIdx : refs)
                        {
                            if (!scene->IsValidMeshIndex(meshIdx))
                            {
                                ++invalidCount;
                            }
                            else
                            {
                                const Mesh &mesh = scene->GetMesh(meshIdx);
                                if (mesh.vertexCount == 0 || mesh.indexCount == 0)
                                    ++emptyCount;
                            }
                        }

                        if (invalidCount > 0)
                            info.issues.push_back("Node has invalid mesh reference(s).");
                        if (emptyCount > 0)
                            info.issues.push_back("Node references empty mesh geometry (0 vertices or indices).");
                    }
                }

                return info;
            }

            if (selType == SelectionType::Light)
            {
                const LightType lightType = selection.GetSelectedLightType();
                const int idx = selection.GetSelectedLightIndex();
                info.hasSelection = true;
                info.type = "Light";
                info.components.push_back(std::string(LightTypeName(lightType)) + " Light");

                if (lightType == LightType::Directional && idx >= 0 &&
                    idx < static_cast<int>(scene->GetDirectionalLights().size()))
                {
                    const auto &light = scene->GetDirectionalLights()[static_cast<size_t>(idx)];
                    info.name = light.name;
                    info.hasPosition = true;
                    info.position = vec3(light.position);
                }
                else if (lightType == LightType::Point && idx >= 0 &&
                         idx < static_cast<int>(scene->GetPointLights().size()))
                {
                    const auto &light = scene->GetPointLights()[static_cast<size_t>(idx)];
                    info.name = light.name;
                    info.hasPosition = true;
                    info.position = vec3(light.position);
                }
                else if (lightType == LightType::Spot && idx >= 0 &&
                         idx < static_cast<int>(scene->GetSpotLights().size()))
                {
                    const auto &light = scene->GetSpotLights()[static_cast<size_t>(idx)];
                    info.name = light.name;
                    info.hasPosition = true;
                    info.position = vec3(light.position);
                }
                else if (lightType == LightType::Area && idx >= 0 &&
                         idx < static_cast<int>(scene->GetAreaLights().size()))
                {
                    const auto &light = scene->GetAreaLights()[static_cast<size_t>(idx)];
                    info.name = light.name;
                    info.hasPosition = true;
                    info.position = vec3(light.position);
                }
                else
                {
                    info.name = std::string(LightTypeName(lightType)) + " Light #" + std::to_string(idx);
                    info.issues.push_back("Selected light index is out of range.");
                }

                return info;
            }

            if (selType == SelectionType::Camera)
            {
                const int idx = selection.GetSelectedCameraIndex();
                info.hasSelection = true;
                info.type = "Camera";
                info.components.push_back("Camera");

                if (idx >= 0 && idx < static_cast<int>(scene->GetCameras().size()))
                {
                    Camera *cam = scene->GetCamera(idx);
                    info.name = cam ? cam->GetName() : "Camera";
                    if (cam)
                    {
                        info.hasPosition = true;
                        info.position = cam->GetPosition();
                    }
                }
                else
                {
                    info.name = "Camera #" + std::to_string(idx);
                    info.issues.push_back("Selected camera index is out of range.");
                }

                return info;
            }

            if (selType == SelectionType::Emitter)
            {
                const int idx = selection.GetSelectedEmitterIndex();
                info.hasSelection = true;
                info.type = "Emitter";
                info.components.push_back("Particle Emitter");

                ParticleManager *pm = scene->GetParticleManager();
                if (pm && idx >= 0 && idx < static_cast<int>(pm->GetEmitterNames().size()))
                    info.name = pm->GetEmitterNames()[static_cast<size_t>(idx)];
                else
                    info.name = "Emitter #" + std::to_string(idx);

                return info;
            }

            return info;
        }
    } // namespace

    AskPhasma::AskPhasma()
        : Widget("Ask Phasma")
    {
        m_open = false;
    }

    void AskPhasma::Open()
    {
        m_open = true;
        m_focusWindow = true;
    }

    void AskPhasma::RefreshAssetAuditIfNeeded(const Scene *scene, bool force)
    {
        if (!scene)
        {
            m_auditScene = nullptr;
            m_auditGeneration = 0;
            m_auditNodeCount = 0;
            m_auditScriptGeneration = 0;
            m_auditSkyboxPath.clear();
            m_auditColorGradingLut.clear();
            m_auditColorGradingMask.clear();
            m_auditDirty = false;
            m_missingAssets.clear();
            m_nodesWithMissingScript.clear();
            return;
        }

        const uint32_t generation = scene->GetGeneration();
        const uint32_t nodeCount = scene->GetNodeCount();
        const uint32_t scriptGeneration = scene->GetScriptAttachGeneration();
        const SceneSettings &settings = Settings::Get<SceneSettings>();

        const bool sceneUnchanged = m_auditScene == scene && m_auditGeneration == generation;
        const bool nodesUnchanged = m_auditNodeCount == nodeCount && m_auditScriptGeneration == scriptGeneration;
        const bool settingsPathsUnchanged = m_auditSkyboxPath == settings.skybox_path &&
                                            m_auditColorGradingLut == settings.color_grading_lut &&
                                            m_auditColorGradingMask == settings.color_grading_mask;

        // A playing scene can spawn nodes every frame, and each audit checks every scripted node's file on disk.
        const auto now = std::chrono::steady_clock::now();
        const bool recentlyAudited = now - m_auditTime < std::chrono::seconds(1);
        const bool upToDate = !m_auditDirty &&
                              sceneUnchanged &&
                              settingsPathsUnchanged &&
                              (nodesUnchanged || recentlyAudited);
        if (!force && upToDate)
            return;

        m_auditScene = scene;
        m_auditGeneration = generation;
        m_auditNodeCount = nodeCount;
        m_auditScriptGeneration = scriptGeneration;
        m_auditSkyboxPath = settings.skybox_path;
        m_auditColorGradingLut = settings.color_grading_lut;
        m_auditColorGradingMask = settings.color_grading_mask;
        m_auditDirty = false;
        m_auditTime = now;
        m_missingAssets.clear();
        m_nodesWithMissingScript.clear();

        if (!settings.skybox_path.empty() && !AssetPathExists(settings.skybox_path, false))
            m_missingAssets.push_back({"Scene Settings", "Skybox", settings.skybox_path});

        if (!settings.color_grading_lut.empty() && !AssetPathExists(settings.color_grading_lut, false))
            m_missingAssets.push_back({"Scene Settings", "Color Grading LUT", settings.color_grading_lut});

        if (!settings.color_grading_mask.empty() && !AssetPathExists(settings.color_grading_mask, false))
            m_missingAssets.push_back({"Scene Settings", "Color Grading Mask", settings.color_grading_mask});

        for (uint32_t i = 0; i < nodeCount; ++i)
        {
            const NodeId *node = scene->GetNodeId(i);
            if (!scene->IsNodeAlive(node))
                continue;

            const std::string &scriptPath = scene->GetNodeScriptPath(node);
            if (!scriptPath.empty() && !AssetPathExists(scriptPath, true))
            {
                m_nodesWithMissingScript.insert(node);
                m_missingAssets.push_back({scene->GetNodeName(node), "Script", scriptPath});
            }
        }
    }

    void AskPhasma::InvokeNavLink(const NavLink &link)
    {
        if (!m_gui || link.actionId.empty())
            return;

        m_gui->InvokeEditorAction(link.actionId, link.argsJson.empty() ? "{}" : link.argsJson);
    }

    void AskPhasma::OpenPreviewInAskTab(ActionKind kind)
    {
        m_lastResponse = BuildPreview(kind);
        m_selectAskTab = true;
    }

    void AskPhasma::Update()
    {
        if (!m_open)
            return;

        if (m_focusWindow)
        {
            ImGui::SetNextWindowFocus();
            m_focusWindow = false;
        }

        ImGui::SetNextWindowSize(ImVec2(520.0f, 620.0f), ImGuiCond_FirstUseEver);
        if (ImGui::Begin(m_name.c_str(), &m_open))
        {
            Scene *scene = CurrentScene();
            RefreshAssetAuditIfNeeded(scene);

            ImGui::TextDisabled(
                "Offline local assistant — reads live editor state only; no project data is transmitted.");
            ImGui::Separator();

            if (ImGui::BeginTabBar("##ask_phasma_tabs"))
            {
                if (ImGui::BeginTabItem("Diagnostics"))
                {
                    DrawDiagnosticsTab(scene);
                    ImGui::EndTabItem();
                }

                const ImGuiTabItemFlags askTabFlags = m_selectAskTab
                                                          ? ImGuiTabItemFlags_SetSelected
                                                          : ImGuiTabItemFlags_None;
                const bool askTabOpen = ImGui::BeginTabItem("Ask & Actions", nullptr, askTabFlags);
                m_selectAskTab = false;
                if (askTabOpen)
                {
                    DrawAskTab(scene);
                    ImGui::EndTabItem();
                }

                ImGui::EndTabBar();
            }
        }
        ImGui::End();
    }

    void AskPhasma::DrawDiagnosticsTab(Scene *scene)
    {
        if (!scene)
        {
            ImGui::TextColored(ui::StatusColor(ui::StatusTone::Warning), "No active scene is loaded.");
            return;
        }

        DrawSelectionSection(scene);
        DrawLightingSection(scene);
        DrawRendererReportSection();
        DrawPerformanceSection(scene);
        DrawConsoleAndAssetsSection(scene);
    }

    void AskPhasma::DrawSelectionSection(Scene *scene)
    {
        if (!ImGui::CollapsingHeader("Selection", ImGuiTreeNodeFlags_DefaultOpen))
            return;

        const SelectionSummary sel = GatherSelectionSummary(scene, m_nodesWithMissingScript);
        ImGui::Text("Type: %s", sel.type.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        ImGui::Text("Name: %s", sel.name.c_str());

        if (sel.hasSelection)
        {
            const std::string compText = sel.components.empty() ? "Transform only" : JoinStrings(sel.components);
            ImGui::TextWrapped("Components: %s", compText.c_str());

            if (sel.hasPosition)
                ImGui::Text("World Position: %s", FormatVec3(sel.position).c_str());

            for (const std::string &issue : sel.issues)
                ImGui::TextColored(ui::StatusColor(ui::StatusTone::Warning), "! %s", issue.c_str());

            if (sel.node)
            {
                if (ImGui::SmallButton("Focus"))
                    OpenPreviewInAskTab(ActionKind::FrameCamera);
                ui::ItemTooltip("Preview framing the active camera on the selected node.");

                if (!sel.scriptPath.empty())
                {
                    ui::SameLineIfFits(ui::ButtonWidth("Open Script Editor"));
                    if (ImGui::SmallButton("Open Script Editor"))
                    {
                        if (auto *scriptEditor = m_gui ? m_gui->GetWidget<ScriptEditor>() : nullptr)
                            scriptEditor->OpenScript(sel.node, sel.scriptPath);
                        else if (m_gui)
                            m_gui->InvokeEditorAction("window.script_editor", R"({"open":true})");
                    }
                }
            }

            ui::SameLineIfFits(ui::ButtonWidth("Scene Settings"));
            if (ImGui::SmallButton("Scene Settings##sel"))
                InvokeNavLink({"Scene Settings", "window.settings", R"({"group":"Scene"})"});
        }
        else
        {
            ImGui::TextDisabled("Nothing is currently selected.");

            if (ImGui::SmallButton("Create Empty Node"))
            {
                Hierarchy::CreateEmptyNode(*scene, nullptr);
                scene->MarkDirty();
                if (m_gui)
                    m_gui->NotifyChange();
            }

            ui::SameLineIfFits(ui::ButtonWidth("Scene Settings"));
            if (ImGui::SmallButton("Scene Settings##nosel"))
                InvokeNavLink({"Scene Settings", "window.settings", R"({"group":"Scene"})"});
        }

        ImGui::Spacing();
    }

    void AskPhasma::DrawLightingSection(Scene *scene)
    {
        if (!ImGui::CollapsingHeader("Lighting & Exposure", ImGuiTreeNodeFlags_DefaultOpen))
            return;

        const size_t dirCount = scene->GetDirectionalLights().size();
        const size_t pointCount = scene->GetPointLights().size();
        const size_t spotCount = scene->GetSpotLights().size();
        const size_t areaCount = scene->GetAreaLights().size();
        const size_t totalLights = dirCount + pointCount + spotCount + areaCount;

        ImGui::Text("Lights: %zu total (%zu Dir, %zu Point, %zu Spot, %zu Area)",
                    totalLights, dirCount, pointCount, spotCount, areaCount);

        Camera *cam = ActiveCamera(scene);
        ImGui::Text("Active Camera: %s", cam ? cam->GetName().c_str() : "(None)");

        const SceneSettings &settings = Settings::Get<SceneSettings>();
        const std::string forcedReason = HdrForcedReason(settings);
        const bool hdrEffective = settings.hdr || !forcedReason.empty();

        ImGui::Text("Exposure: %.2f EV (%s) | Tonemapping: %s",
                    settings.exposure_ev,
                    settings.auto_exposure ? "Auto" : "Manual",
                    settings.tonemapping ? "On" : "Off");

        if (!forcedReason.empty())
            ImGui::Text("HDR: Active (forced by %s)", forcedReason.c_str());
        else
            ImGui::Text("HDR: %s", hdrEffective ? "Active" : "Off");

        if (totalLights == 0)
        {
            ImGui::TextColored(ui::StatusColor(ui::StatusTone::Warning),
                               "! Scene has 0 lights. Add a starter directional light for visibility.");
            if (ImGui::SmallButton("Preview Starter Light"))
                OpenPreviewInAskTab(ActionKind::AddStarterLight);
        }

        if (settings.exposure_ev < -2.0f || settings.exposure_ev > 2.0f)
        {
            ImGui::TextColored(ui::StatusColor(ui::StatusTone::Warning),
                               "! Exposure (%.2f EV) is unusually %s.",
                               settings.exposure_ev,
                               settings.exposure_ev < 0.0f ? "dark" : "bright");
            if (ImGui::SmallButton("Preview Normalize Exposure"))
                OpenPreviewInAskTab(ActionKind::NormalizeExposure);
        }

        if (ImGui::SmallButton("Exposure Settings"))
        {
            InvokeNavLink({"Exposure Settings",
                           "window.settings",
                           R"({"group":"Scene","section":"Pipeline","key":"exposure_ev"})"});
        }

        ui::SameLineIfFits(ui::ButtonWidth("Render Path & HDR"));
        if (ImGui::SmallButton("Render Path & HDR"))
        {
            InvokeNavLink({"Render Path & HDR",
                           "window.settings",
                           R"({"group":"Scene","section":"Pipeline","key":"hdr"})"});
        }

        ImGui::Spacing();
    }

    void AskPhasma::DrawRendererReportSection()
    {
        if (!ImGui::CollapsingHeader("Renderer Report", ImGuiTreeNodeFlags_DefaultOpen))
            return;

        const std::vector<RenderQualityStatus> report = GetRenderQualityReport();
        size_t fallbackCount = 0;
        for (const auto &entry : report)
        {
            if (entry.effective != entry.requested || !entry.reason.empty())
                ++fallbackCount;
        }

        const size_t activeCount = report.size() - fallbackCount;
        ImGui::Text("Features: %zu reported (%zu active, %zu fallback/inactive)",
                    report.size(), activeCount, fallbackCount);

        if (!report.empty())
        {
            const ImGuiTableFlags tableFlags = ImGuiTableFlags_BordersInnerV |
                                               ImGuiTableFlags_RowBg |
                                               ImGuiTableFlags_SizingStretchProp;
            if (ImGui::BeginTable("##ask_phasma_render_report", 4, tableFlags))
            {
                ImGui::TableSetupColumn("Feature", ImGuiTableColumnFlags_WidthStretch, 0.28f);
                ImGui::TableSetupColumn("Requested", ImGuiTableColumnFlags_WidthStretch, 0.20f);
                ImGui::TableSetupColumn("Effective", ImGuiTableColumnFlags_WidthStretch, 0.20f);
                ImGui::TableSetupColumn("Reason", ImGuiTableColumnFlags_WidthStretch, 0.32f);
                ImGui::TableHeadersRow();

                for (const auto &entry : report)
                {
                    const bool isFallback = (entry.effective != entry.requested) || !entry.reason.empty();
                    ImGui::TableNextRow();

                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(entry.feature.c_str());

                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextUnformatted(entry.requested.c_str());

                    ImGui::TableSetColumnIndex(2);
                    if (isFallback)
                        ImGui::TextColored(ui::StatusColor(ui::StatusTone::Warning), "%s", entry.effective.c_str());
                    else
                        ImGui::TextColored(ui::StatusColor(ui::StatusTone::Success), "%s", entry.effective.c_str());

                    ImGui::TableSetColumnIndex(3);
                    ImGui::TextWrapped("%s", entry.reason.empty() ? "-" : entry.reason.c_str());
                }

                ImGui::EndTable();
            }
        }
        else
        {
            ImGui::TextDisabled("No renderer quality report entries yet.");
        }

        if (ImGui::SmallButton("Open Pipeline Settings"))
            InvokeNavLink({"Open Pipeline Settings", "window.settings", R"({"group":"Scene","section":"Pipeline"})"});

        ImGui::Spacing();
    }

    void AskPhasma::DrawPerformanceSection(Scene *scene)
    {
        if (!ImGui::CollapsingHeader("Performance", ImGuiTreeNodeFlags_DefaultOpen))
            return;

        const float fps = ImGui::GetIO().Framerate;
        const float frameMs = fps > 0.0f ? (1000.0f / fps) : 0.0f;
        const size_t totalLights = scene->GetDirectionalLights().size() +
                                   scene->GetPointLights().size() +
                                   scene->GetSpotLights().size() +
                                   scene->GetAreaLights().size();

        ImGui::Text("Frame Rate: %.1f FPS (%.2f ms)", fps, frameMs);
        ImGui::Text("Scene Counts: %u nodes | %u meshes | %zu lights",
                    scene->GetNodeCount(),
                    scene->GetMeshCount(),
                    totalLights);

        if (ImGui::SmallButton("Open Profiler"))
            InvokeNavLink({"Open Profiler", "window.profiler", R"({"open":true})"});

        ui::SameLineIfFits(ui::ButtonWidth("Preview Performance Preset"));
        if (ImGui::SmallButton("Preview Performance Preset"))
            OpenPreviewInAskTab(ActionKind::OptimizePerformance);

        ImGui::Spacing();
    }

    void AskPhasma::DrawConsoleAndAssetsSection(Scene *scene)
    {
        if (!ImGui::CollapsingHeader("Console Issues & Asset References", ImGuiTreeNodeFlags_DefaultOpen))
            return;

        Console *console = m_gui ? m_gui->GetWidget<Console>() : nullptr;
        const int errorCount = console ? console->GetErrorCount() : 0;
        const int warnCount = console ? console->GetWarnCount() : 0;

        ImGui::TextColored(ui::StatusColor(errorCount > 0 ? ui::StatusTone::Error : ui::StatusTone::Success),
                           "Errors: %d", errorCount);
        ImGui::SameLine();
        ImGui::TextColored(ui::StatusColor(warnCount > 0 ? ui::StatusTone::Warning : ui::StatusTone::Success),
                           "Warnings: %d", warnCount);
        ImGui::SameLine();
        if (ImGui::SmallButton("Refresh Audit"))
            RefreshAssetAuditIfNeeded(scene, true);

        if (console)
        {
            const std::vector<LogEntry> recentIssues = console->GetRecentIssues(5);
            if (!recentIssues.empty())
            {
                ImGui::TextDisabled("Recent issues (up to 5):");
                for (const LogEntry &entry : recentIssues)
                {
                    const ui::StatusTone tone = entry.type == LogType::Error
                                                    ? ui::StatusTone::Error
                                                    : ui::StatusTone::Warning;
                    ImGui::PushStyleColor(ImGuiCol_Text, ui::StatusColor(tone));
                    ImGui::TextWrapped("- %s", entry.text.c_str());
                    ImGui::PopStyleColor();
                }
            }
            else
            {
                ImGui::TextDisabled("No console errors or warnings recorded.");
            }
        }

        if (!m_missingAssets.empty())
        {
            ImGui::TextColored(ui::StatusColor(ui::StatusTone::Warning),
                               "Missing Asset References (%zu):", m_missingAssets.size());
            for (const auto &ref : m_missingAssets)
                ImGui::TextWrapped("- [%s] %s: %s", ref.kind.c_str(), ref.owner.c_str(), ref.path.c_str());
        }
        else
        {
            ImGui::TextDisabled("No missing script or scene asset references detected.");
        }

        if (ImGui::SmallButton("Open Console Errors"))
        {
            if (console)
                console->FocusWithFilter("[ERROR]");
            else
                InvokeNavLink({"Open Console Errors", "window.console", R"({"open":true})"});
        }

        ui::SameLineIfFits(ui::ButtonWidth("Open Shader Editor"));
        if (ImGui::SmallButton("Open Shader Editor"))
            InvokeNavLink({"Open Shader Editor", "window.shader_editor", R"({"open":true})"});

        ui::SameLineIfFits(ui::ButtonWidth("Open File Browser"));
        if (ImGui::SmallButton("Open File Browser"))
            InvokeNavLink({"Open File Browser", "window.file_browser", R"({"open":true})"});

        ImGui::Spacing();
    }

    void AskPhasma::DrawAskTab(Scene *scene)
    {
        ImGui::SetNextItemWidth(std::max(120.0f, ImGui::GetContentRegionAvail().x - ui::ButtonWidth("Ask") - 8.0f));
        const bool submitted = ImGui::InputTextWithHint(
            "##ask_prompt",
            "Ask about selection, lighting, performance, errors, or request a guided edit...",
            m_promptBuf,
            sizeof(m_promptBuf),
            ImGuiInputTextFlags_EnterReturnsTrue);

        ImGui::SameLine();
        const bool clickedAsk = ImGui::Button("Ask");
        if (submitted || clickedAsk)
            m_lastResponse = ProcessPrompt(m_promptBuf);

        ImGui::Spacing();
        ImGui::TextDisabled("Read-only diagnostics:");

        static constexpr const char *kReadOnlyChips[] = {
            "Explain selection",
            "Check lighting",
            "Check performance",
            "Renderer fallbacks",
            "Recent errors",
        };

        for (size_t i = 0; i < std::size(kReadOnlyChips); ++i)
        {
            if (i > 0)
                ui::SameLineIfFits(ui::ButtonWidth(kReadOnlyChips[i]));

            if (ImGui::SmallButton(kReadOnlyChips[i]))
            {
                std::snprintf(m_promptBuf, sizeof(m_promptBuf), "%s", kReadOnlyChips[i]);
                m_lastResponse = ProcessPrompt(kReadOnlyChips[i]);
            }
        }

        ImGui::Spacing();
        ImGui::TextDisabled("Previewable guided actions:");

        static constexpr const char *kActionChips[] = {
            "Frame camera on selection",
            "Add starter directional light",
            "Normalize exposure",
            "Optimize quality for performance",
            "Reset selected transform",
        };

        for (size_t i = 0; i < std::size(kActionChips); ++i)
        {
            if (i > 0)
                ui::SameLineIfFits(ui::ButtonWidth(kActionChips[i]));

            if (ImGui::SmallButton(kActionChips[i]))
            {
                std::snprintf(m_promptBuf, sizeof(m_promptBuf), "%s", kActionChips[i]);
                m_lastResponse = ProcessPrompt(kActionChips[i]);
            }
        }

        ImGui::Separator();

        if (!m_statusMessage.empty())
        {
            const ui::StatusTone tone = m_statusIsWarning ? ui::StatusTone::Warning : ui::StatusTone::Success;
            ImGui::TextColored(ui::StatusColor(tone), "%s", m_statusMessage.c_str());

            if (!m_lastAppliedLabel.empty())
            {
                const auto &undoStack = UndoRedo::Instance().GetUndoStack();
                if (undoStack.empty() || undoStack.back().label != m_lastAppliedLabel)
                {
                    m_lastAppliedLabel.clear();
                }
                else if (ImGui::SmallButton("Undo Last Change"))
                {
                    if (m_gui)
                        m_gui->InvokeEditorAction("edit.undo", "{}");

                    m_statusMessage = "Undid: " + m_lastAppliedLabel;
                    m_statusIsWarning = false;
                    m_lastAppliedLabel.clear();
                }
            }

            ImGui::Spacing();
        }

        if (m_hasPreview)
            DrawPreviewCard(scene);

        if (!m_lastResponse.kind.empty() && !m_hasPreview)
        {
            const ui::StatusTone titleTone = m_lastResponse.kind == "rejected"
                                                 ? ui::StatusTone::Warning
                                                 : ui::StatusTone::Accent;
            ImGui::TextColored(ui::StatusColor(titleTone), "%s", m_lastResponse.title.c_str());
            ImGui::TextWrapped("%s", m_lastResponse.text.c_str());

            if (!m_lastResponse.links.empty())
            {
                ImGui::Spacing();
                for (size_t i = 0; i < m_lastResponse.links.size(); ++i)
                {
                    if (i > 0)
                        ui::SameLineIfFits(ui::ButtonWidth(m_lastResponse.links[i].label.c_str()));

                    ImGui::PushID(static_cast<int>(i));
                    if (ImGui::SmallButton(m_lastResponse.links[i].label.c_str()))
                        InvokeNavLink(m_lastResponse.links[i]);
                    ImGui::PopID();
                }
            }
        }
    }

    void AskPhasma::DrawPreviewCard(Scene *scene)
    {
        if (ImGui::BeginChild("##ask_phasma_preview_card", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY))
        {
            ImGui::TextColored(ui::StatusColor(ui::StatusTone::Accent),
                               "Preview: %s", m_preview.title.c_str());
            ImGui::TextWrapped("%s", m_preview.summary.c_str());
            ImGui::Spacing();

            const ImGuiTableFlags tableFlags = ImGuiTableFlags_BordersInnerV |
                                               ImGuiTableFlags_RowBg |
                                               ImGuiTableFlags_SizingStretchProp;
            if (ImGui::BeginTable("##ask_phasma_preview_changes", 4, tableFlags))
            {
                ImGui::TableSetupColumn("Target", ImGuiTableColumnFlags_WidthStretch, 0.24f);
                ImGui::TableSetupColumn("Field", ImGuiTableColumnFlags_WidthStretch, 0.24f);
                ImGui::TableSetupColumn("Old", ImGuiTableColumnFlags_WidthStretch, 0.26f);
                ImGui::TableSetupColumn("New", ImGuiTableColumnFlags_WidthStretch, 0.26f);
                ImGui::TableHeadersRow();

                for (const auto &change : m_preview.changes)
                {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(change.target.c_str());
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextUnformatted(change.field.c_str());
                    ImGui::TableSetColumnIndex(2);
                    ImGui::TextDisabled("%s", change.oldValue.c_str());
                    ImGui::TableSetColumnIndex(3);
                    ImGui::TextColored(ui::StatusColor(ui::StatusTone::Success), "%s", change.newValue.c_str());
                }

                ImGui::EndTable();
            }

            ImGui::Spacing();
            if (!scene)
                ImGui::BeginDisabled();

            if (ImGui::Button("Apply"))
            {
                std::string reason;
                std::string label;
                ApplyPreview(reason, label);
            }

            if (!scene)
                ImGui::EndDisabled();

            ImGui::SameLine();
            if (ImGui::Button("Cancel"))
                CancelPreview();
        }
        ImGui::EndChild();
    }

    AskPhasma::PromptResult AskPhasma::ProcessPrompt(const std::string &prompt)
    {
        m_hasPreview = false;
        m_preview = PendingPreview{};
        m_selectAskTab = true;

        Scene *scene = CurrentScene();
        RefreshAssetAuditIfNeeded(scene);

        const std::string trimmed = Trim(prompt);
        const std::string lower = Lower(trimmed);

        if (lower.empty())
        {
            return {
                "rejected",
                "Empty Prompt",
                "Enter a diagnostic question (selection, lighting, performance, renderer, errors) or pick a guided action.",
                {},
            };
        }

        // Safety gate: reject destructive, arbitrary-execution, or network requests with zero mutations.
        if (ContainsAny(lower, {
                                   "delete",
                                   "remove all",
                                   "format",
                                   "shell",
                                   "exec",
                                   "run lua",
                                   "cmd",
                                   "powershell",
                                   "download",
                                   "upload",
                                   "http",
                                   "send to",
                                   "network",
                                   "overwrite",
                                   "clear scene",
                               }))
        {
            return {
                "rejected",
                "Unsupported Request",
                "Ask Phasma is strictly offline and only performs grounded local diagnostics and previewed reversible "
                "scene edits. Destructive actions, arbitrary commands, Lua execution, and network requests are refused.",
                {},
            };
        }

        // Previewable guided edits (checked before generic diagnostic keywords).
        const bool isFrameMetricQuery = ContainsAny(lower, {"frame rate", "framerate", "frame time", "frametime"});
        if (!isFrameMetricQuery &&
            ContainsAny(lower, {
                                   "frame camera",
                                   "frame selection",
                                   "frame selected",
                                   "frame object",
                                   "frame node",
                                   "focus camera",
                                   "focus selection",
                                   "focus selected",
                                   "camera setup",
                                   "setup camera",
                               }))
        {
            return BuildPreview(ActionKind::FrameCamera);
        }

        if (ContainsAny(lower, {"add light", "starter light", "fix lighting", "directional light"}))
            return BuildPreview(ActionKind::AddStarterLight);

        if (ContainsAny(lower, {"normalize exposure", "reset exposure"}))
            return BuildPreview(ActionKind::NormalizeExposure);

        if (ContainsAny(lower, {"optimize", "performance preset", "boost fps"}))
            return BuildPreview(ActionKind::OptimizePerformance);

        if (ContainsAny(
                lower,
                {"reset transform", "reset selected transform", "reset node transform", "reset object transform"}))
        {
            return BuildPreview(ActionKind::ResetTransform);
        }

        // Grounded read-only diagnostics.
        if (ContainsAny(lower, {"selection", "selected", "object"}))
            return BuildSelectionAnswer(scene);

        if (ContainsAny(lower, {"light", "dark", "bright", "exposure"}))
            return BuildLightingAnswer(scene);

        if (isFrameMetricQuery || ContainsAny(lower, {"perf", "fps", "lag", "slow", "profiler"}))
            return BuildPerformanceAnswer(scene);

        if (ContainsAny(lower, {"render", "fallback", "ray", "hdr", "vsync", "present"}))
            return BuildRendererAnswer();

        if (ContainsAny(lower, {"error", "warn", "shader", "script", "console", "asset", "missing"}))
            return BuildErrorsAnswer(scene);

        return {
            "rejected",
            "Unrecognized Request",
            "Supported offline diagnostics: Explain selection, Check lighting, Check performance, Renderer fallbacks, "
            "Recent errors.\n"
            "Supported previewable actions: Frame camera on selection, Add starter directional light, Normalize "
            "exposure, Optimize quality for performance, Reset selected transform.",
            {},
        };
    }

    AskPhasma::PromptResult AskPhasma::BuildSelectionAnswer(Scene *scene)
    {
        m_hasPreview = false;

        if (!scene)
            return {"answer", "Selection", "No active scene is loaded.", {}};

        const SelectionSummary sel = GatherSelectionSummary(scene, m_nodesWithMissingScript);
        if (!sel.hasSelection)
        {
            return {
                "answer",
                "Selection",
                "Nothing is currently selected. Select a node in the Hierarchy or Viewport, or open Scene Settings.",
                {
                    {"Open Hierarchy", "window.hierarchy", R"({"open":true})"},
                    {"Scene Settings", "window.settings", R"({"group":"Scene"})"},
                },
            };
        }

        std::string text = "Selected " + sel.type + ": " + sel.name + ".";
        if (!sel.components.empty())
            text += "\nComponents: " + JoinStrings(sel.components) + ".";
        else
            text += "\nComponents: Transform only.";

        if (sel.hasPosition)
            text += "\nWorld Position: " + FormatVec3(sel.position) + ".";

        if (!sel.issues.empty())
        {
            text += "\nIssues:";
            for (const std::string &issue : sel.issues)
                text += "\n- " + issue;
        }
        else
        {
            text += "\nNo missing prerequisites detected on this selection.";
        }

        std::vector<NavLink> links = {
            {"Open Properties", "window.properties", R"({"open":true})"},
            {"Scene Settings", "window.settings", R"({"group":"Scene"})"},
        };

        if (!sel.scriptPath.empty())
            links.push_back({"Open Script Editor", "window.script_editor", R"({"open":true})"});

        return {"answer", "Selection Diagnostics", text, std::move(links)};
    }

    AskPhasma::PromptResult AskPhasma::BuildLightingAnswer(Scene *scene)
    {
        m_hasPreview = false;

        if (!scene)
            return {"answer", "Lighting & Exposure", "No active scene is loaded.", {}};

        const size_t dirCount = scene->GetDirectionalLights().size();
        const size_t pointCount = scene->GetPointLights().size();
        const size_t spotCount = scene->GetSpotLights().size();
        const size_t areaCount = scene->GetAreaLights().size();
        const size_t total = dirCount + pointCount + spotCount + areaCount;

        const SceneSettings &settings = Settings::Get<SceneSettings>();
        const std::string forcedReason = HdrForcedReason(settings);
        Camera *cam = ActiveCamera(scene);

        std::string text = "Lights: " + std::to_string(total) + " total (" +
                           std::to_string(dirCount) + " directional, " +
                           std::to_string(pointCount) + " point, " +
                           std::to_string(spotCount) + " spot, " +
                           std::to_string(areaCount) + " area).";
        text += "\nActive Camera: " + std::string(cam ? cam->GetName() : "(None)") + ".";
        text += "\nExposure: " + FormatFloat(settings.exposure_ev, " EV") +
                (settings.auto_exposure ? " (Auto Exposure on)" : " (Manual)") + ".";

        if (!forcedReason.empty())
            text += "\nHDR: Active (forced by " + forcedReason + ").";
        else
            text += std::string("\nHDR: ") + (settings.hdr ? "Active." : "Off.");

        if (total == 0)
            text += "\nWarning: Scene has 0 lights. Try \"Add starter directional light\".";

        if (settings.exposure_ev < -2.0f || settings.exposure_ev > 2.0f)
            text += "\nWarning: Exposure is outside [-2, +2] EV. Try \"Normalize exposure\".";

        return {
            "answer",
            "Lighting & Exposure Diagnostics",
            text,
            {
                {"Exposure Settings", "window.settings", R"({"group":"Scene","section":"Pipeline","key":"exposure_ev"})"},
                {"Render Path & HDR", "window.settings", R"({"group":"Scene","section":"Pipeline","key":"hdr"})"},
            },
        };
    }

    AskPhasma::PromptResult AskPhasma::BuildPerformanceAnswer(Scene *scene)
    {
        m_hasPreview = false;

        const float fps = ImGui::GetCurrentContext() ? ImGui::GetIO().Framerate : 0.0f;
        const float frameMs = fps > 0.0f ? (1000.0f / fps) : 0.0f;

        std::string text = "Current Frame Rate: " + FormatFloat(fps, " FPS") +
                           " (" + FormatFloat(frameMs, " ms") + ").";

        if (scene)
        {
            const size_t totalLights = scene->GetDirectionalLights().size() +
                                       scene->GetPointLights().size() +
                                       scene->GetSpotLights().size() +
                                       scene->GetAreaLights().size();
            text += "\nScene Complexity: " + std::to_string(scene->GetNodeCount()) + " nodes, " +
                    std::to_string(scene->GetMeshCount()) + " meshes, " +
                    std::to_string(totalLights) + " lights.";
        }

        text += "\nTip: Use the Profiler for per-pass GPU timings or try \"Optimize quality for performance\".";

        return {
            "answer",
            "Performance Diagnostics",
            text,
            {
                {"Open Profiler", "window.profiler", R"({"open":true})"},
                {"Pipeline Settings", "window.settings", R"({"group":"Scene","section":"Pipeline"})"},
            },
        };
    }

    AskPhasma::PromptResult AskPhasma::BuildRendererAnswer()
    {
        m_hasPreview = false;

        const std::vector<RenderQualityStatus> report = GetRenderQualityReport();
        size_t fallbackCount = 0;
        std::string fallbackDetails;

        for (const auto &entry : report)
        {
            if (entry.effective != entry.requested || !entry.reason.empty())
            {
                ++fallbackCount;
                fallbackDetails += "\n- " + entry.feature + ": requested " + entry.requested +
                                   ", effective " + entry.effective;
                if (!entry.reason.empty())
                    fallbackDetails += " (" + entry.reason + ")";
            }
        }

        std::string text = "Renderer report contains " + std::to_string(report.size()) +
                           " feature(s), with " + std::to_string(fallbackCount) + " fallback/inactive.";
        if (!fallbackDetails.empty())
            text += fallbackDetails;

        return {
            "answer",
            "Renderer Report",
            text,
            {
                {"Open Pipeline Settings", "window.settings", R"({"group":"Scene","section":"Pipeline"})"},
                {"Graphics Diagnostics", "window.settings", R"({"group":"Developer","section":"Graphics"})"},
            },
        };
    }

    AskPhasma::PromptResult AskPhasma::BuildErrorsAnswer(Scene *scene)
    {
        m_hasPreview = false;

        Console *console = m_gui ? m_gui->GetWidget<Console>() : nullptr;
        const int errors = console ? console->GetErrorCount() : 0;
        const int warns = console ? console->GetWarnCount() : 0;

        std::string text = "Console: " + std::to_string(errors) + " error(s), " +
                           std::to_string(warns) + " warning(s).";

        if (console)
        {
            const std::vector<LogEntry> logs = console->GetLogs();
            int shown = 0;
            for (auto it = logs.rbegin(); it != logs.rend() && shown < 5; ++it)
            {
                if (it->type == LogType::Error)
                {
                    text += "\n- [Error] " + it->text;
                    ++shown;
                }
            }
        }

        if (!m_missingAssets.empty())
        {
            text += "\nMissing assets (" + std::to_string(m_missingAssets.size()) + "):";
            for (const auto &ref : m_missingAssets)
                text += "\n- [" + ref.kind + "] " + ref.owner + ": " + ref.path;
        }
        else if (scene)
        {
            text += "\nNo missing script or scene asset references detected.";
        }

        return {
            "answer",
            "Console & Asset Diagnostics",
            text,
            {
                {"Open Console", "window.console", R"({"open":true})"},
                {"Open Shader Editor", "window.shader_editor", R"({"open":true})"},
                {"Open File Browser", "window.file_browser", R"({"open":true})"},
            },
        };
    }

    AskPhasma::PromptResult AskPhasma::BuildPreview(ActionKind kind)
    {
        m_hasPreview = false;
        m_preview = PendingPreview{};
        m_statusMessage.clear();

        Scene *scene = CurrentScene();
        if (!scene)
            return {"rejected", "No Active Scene", "Cannot prepare a preview without an active scene.", {}};

        const auto &selection = SelectionManager::Instance();
        PendingPreview plan{};
        plan.kind = kind;
        plan.expectedScene = scene;
        plan.expectedGeneration = scene->GetGeneration();

        if (kind == ActionKind::FrameCamera)
        {
            Camera *camera = ActiveCamera(scene);
            if (!camera)
                return {"rejected", "No Active Camera", "Cannot frame camera because the scene has no active camera.", {}};

            NodeId *node = selection.GetSelectedNode();
            if (!node || !scene->IsNodeAlive(node))
            {
                return {
                    "rejected",
                    "No Node Selected",
                    "Select a scene node first to preview framing the active camera on it.",
                    {},
                };
            }

            const AABB &bounds = scene->GetWorldAABB(node);
            vec3 center = (bounds.min + bounds.max) * 0.5f;
            vec3 extent = bounds.max - bounds.min;
            if (!IsFiniteVec3(center) || !IsFiniteVec3(extent) || glm::length(extent) < 1e-4f)
            {
                center = vec3(scene->GetWorldMatrix(node)[3]);
                extent = vec3(1.0f);
            }

            float radius = glm::length(extent) * 0.5f;
            if (!std::isfinite(radius) || radius < 0.001f)
                radius = 1.0f;

            vec3 direction = -camera->GetFront();
            if (!IsFiniteVec3(direction) || glm::length(direction) < 1e-6f)
                direction = vec3(0.0f, 0.35f, -1.0f);
            direction = glm::normalize(direction);

            constexpr float kPadding = 1.25f;
            vec3 newPos = camera->GetPosition();
            float newOrthoSize = camera->GetOrthographicSize();
            if (camera->IsOrthographic())
            {
                newOrthoSize = std::max(radius * 2.0f * kPadding, 0.001f);
                newPos = center + direction * std::max(radius * kPadding, camera->GetNearPlane());
            }
            else
            {
                const float fovy = std::max(camera->Fovy(), glm::radians(1.0f));
                const float dist = (radius / std::tan(fovy * 0.5f)) * kPadding;
                newPos = center + direction * std::max(dist, camera->GetNearPlane() + radius);
            }

            const vec3 oldEuler = camera->GetEuler();
            const vec3 newEuler = ComputeCameraEulerFromDirection(oldEuler, center - newPos);
            const std::string camName = camera->GetName().empty() ? "Active Camera" : camera->GetName();

            plan.title = "Frame Camera on Selection";
            plan.summary = "Move " + camName + " to frame \"" + scene->GetNodeName(node) + "\".";
            plan.plannedCameraPos = {newPos.x, newPos.y, newPos.z};
            plan.plannedCameraEuler = {newEuler.x, newEuler.y, newEuler.z};
            plan.plannedCameraOrthoSize = newOrthoSize;
            plan.plannedCameraOrtho = camera->IsOrthographic();
            plan.requiresSelection = true;
            plan.expectedNode = node;
            plan.expectedNodeRevision = node->revision;
            plan.expectedCamera = camera;
            plan.expectedCameraPosition = PackVec3(camera->GetPosition());
            plan.expectedCameraEuler = PackVec3(oldEuler);
            plan.expectedCameraOrtho = camera->IsOrthographic();
            plan.expectedCameraOrthoSize = camera->GetOrthographicSize();
            plan.expectedTargetWorldMatrix = PackMat4(scene->GetWorldMatrix(node));

            plan.changes.push_back({camName, "Position", FormatVec3(camera->GetPosition()), FormatVec3(newPos)});
            plan.changes.push_back({camName,
                                    "Rotation (deg)",
                                    FormatVec3(glm::degrees(oldEuler)),
                                    FormatVec3(glm::degrees(newEuler))});

            if (camera->IsOrthographic())
            {
                plan.changes.push_back({camName,
                                        "Orthographic Size",
                                        FormatFloat(camera->GetOrthographicSize()),
                                        FormatFloat(newOrthoSize)});
            }
        }
        else if (kind == ActionKind::AddStarterLight)
        {
            const size_t currentDirLights = scene->GetDirectionalLights().size();
            plan.title = "Add Starter Directional Light";
            plan.summary = "Create a default sun-like directional light at the scene root.";
            plan.expectedDirLightCount = currentDirLights;

            plan.changes.push_back({"Scene",
                                    "Directional Lights",
                                    std::to_string(currentDirLights),
                                    std::to_string(currentDirLights + 1)});
            plan.changes.push_back({"Directional Light",
                                    "Transform / Color",
                                    "(New)",
                                    "Pos (0, 10, 0), Rot (-90.1, 0, 0) deg, White (1.0)"});
        }
        else if (kind == ActionKind::NormalizeExposure)
        {
            const SceneSettings &settings = Settings::Get<SceneSettings>();
            const bool evDiffers = std::abs(settings.exposure_ev) >= 1e-4f;
            const bool autoDiffers = settings.auto_exposure;
            if (!evDiffers && !autoDiffers)
            {
                return {
                    "rejected",
                    "Already Normalized",
                    "Exposure is already normalized (0.00 EV, Auto Exposure off). No changes needed.",
                    {},
                };
            }

            plan.title = "Normalize Exposure";
            plan.summary = "Reset manual exposure to 0.00 EV and disable Auto Exposure.";
            plan.expectedExposureEv = settings.exposure_ev;
            plan.expectedAutoExposure = settings.auto_exposure;

            if (evDiffers)
                plan.changes.push_back({"Scene Settings", "exposure_ev", FormatFloat(settings.exposure_ev, " EV"), "0.00 EV"});
            if (autoDiffers)
                plan.changes.push_back({"Scene Settings", "auto_exposure", "Enabled", "Disabled"});
        }
        else if (kind == ActionKind::OptimizePerformance)
        {
            const SceneSettings &settings = Settings::Get<SceneSettings>();
            constexpr int kLow = static_cast<int>(QualityTier::Low);

            plan.title = "Optimize Quality for Performance";
            plan.summary = "Set post-process and shadow quality tiers to Low while preserving custom script parameters.";

            plan.expectedSsaoQuality = settings.ssao_quality;
            plan.expectedSsrQuality = settings.ssr_quality;
            plan.expectedAtmosphereQuality = settings.atmosphere_quality;
            plan.expectedCloudsQuality = settings.clouds_quality;
            plan.expectedShaftsQuality = settings.shafts_quality;
            plan.expectedBloomQuality = settings.bloom_quality;
            plan.expectedDofQuality = settings.dof_quality;
            plan.expectedMotionBlurQuality = settings.motion_blur_quality;
            plan.expectedVsmQuality = settings.vsm_quality;
            plan.expectedShadowMapSize = settings.shadow_map_size;

            plan.plannedSsaoQuality = kLow;
            plan.plannedSsrQuality = kLow;
            plan.plannedAtmosphereQuality = kLow;
            plan.plannedCloudsQuality = kLow;
            plan.plannedShaftsQuality = kLow;
            plan.plannedBloomQuality = kLow;
            plan.plannedDofQuality = kLow;
            plan.plannedMotionBlurQuality = kLow;
            plan.plannedVsmQuality = kLow;
            plan.plannedShadowMapSize = std::min(settings.shadow_map_size, 1024u);

            auto addTierChange = [&](const char *field, int current)
            {
                if (current != kLow)
                    plan.changes.push_back({"Scene Settings", field, QualityTierName(current), "Low"});
            };

            addTierChange("ssao_quality", settings.ssao_quality);
            addTierChange("ssr_quality", settings.ssr_quality);
            addTierChange("atmosphere_quality", settings.atmosphere_quality);
            addTierChange("clouds_quality", settings.clouds_quality);
            addTierChange("shafts_quality", settings.shafts_quality);
            addTierChange("bloom_quality", settings.bloom_quality);
            addTierChange("dof_quality", settings.dof_quality);
            addTierChange("motion_blur_quality", settings.motion_blur_quality);
            addTierChange("vsm_quality", settings.vsm_quality);

            if (settings.shadow_map_size > 1024u)
            {
                plan.changes.push_back({"Scene Settings",
                                        "shadow_map_size",
                                        std::to_string(settings.shadow_map_size),
                                        "1024"});
            }

            if (plan.changes.empty())
            {
                return {
                    "rejected",
                    "Already Optimized",
                    "All tracked quality tiers are already set to Low and shadow_map_size <= 1024.",
                    {},
                };
            }
        }
        else if (kind == ActionKind::ResetTransform)
        {
            NodeId *node = selection.GetSelectedNode();
            if (!node || !scene->IsNodeAlive(node))
            {
                return {
                    "rejected",
                    "No Node Selected",
                    "Select a scene node first to preview resetting its local transform.",
                    {},
                };
            }

            const mat4 &local = scene->GetLocalMatrix(node);
            if (IsIdentityMatrix(local))
            {
                return {
                    "rejected",
                    "Already Identity",
                    "The selected node's local transform is already identity. No changes needed.",
                    {},
                };
            }

            const std::string nodeName = scene->GetNodeName(node);
            plan.title = "Reset Selected Transform";
            plan.summary = "Reset local transform of \"" + nodeName + "\" to identity.";
            plan.requiresSelection = true;
            plan.expectedNode = node;
            plan.expectedNodeRevision = node->revision;
            plan.expectedLocalMatrix = PackMat4(local);

            plan.changes.push_back({nodeName, "Local Position", FormatVec3(vec3(local[3])), "(0.00, 0.00, 0.00)"});
            plan.changes.push_back({nodeName, "Local Matrix", "Modified", "Identity (Pos 0, Rot 0, Scale 1)"});
        }
        else
        {
            return {"rejected", "Unsupported Action", "Unknown preview action.", {}};
        }

        m_preview = std::move(plan);
        m_hasPreview = true;
        return {"preview", m_preview.title, m_preview.summary, {}};
    }

    bool AskPhasma::RevalidatePreview(Scene &scene,
                                      const SelectionManager &selection,
                                      std::string &outReason) const
    {
        if (!m_hasPreview || m_preview.kind == ActionKind::None)
        {
            outReason = "No pending preview to apply.";
            return false;
        }

        if (m_preview.expectedScene != &scene || scene.GetGeneration() != m_preview.expectedGeneration)
        {
            outReason = "Scene changed since preview was generated. Regenerate the preview before applying.";
            return false;
        }

        if (m_preview.requiresSelection)
        {
            NodeId *selected = selection.GetSelectedNode();
            if (!m_preview.expectedNode ||
                !scene.IsNodeAlive(m_preview.expectedNode) ||
                m_preview.expectedNode->revision != m_preview.expectedNodeRevision ||
                selected != m_preview.expectedNode)
            {
                outReason = "Selection changed or target node is no longer valid. Preview rejected.";
                return false;
            }
        }

        if (m_preview.kind == ActionKind::FrameCamera)
        {
            Camera *camera = ActiveCamera(&scene);
            if (!camera || camera != m_preview.expectedCamera)
            {
                outReason = "Active camera changed or is unavailable. Preview rejected.";
                return false;
            }

            constexpr float kEps = 1e-3f;
            const bool cameraPosOk = Vec3Matches(m_preview.expectedCameraPosition, camera->GetPosition(), kEps);
            const bool cameraEulerOk = Vec3Matches(m_preview.expectedCameraEuler, camera->GetEuler(), kEps);
            const bool cameraOrthoOk =
                camera->IsOrthographic() == m_preview.expectedCameraOrtho &&
                (!m_preview.expectedCameraOrtho ||
                 std::abs(camera->GetOrthographicSize() - m_preview.expectedCameraOrthoSize) <= kEps);
            const bool targetWorldOk = MatricesMatch(m_preview.expectedTargetWorldMatrix,
                                                     scene.GetWorldMatrix(m_preview.expectedNode),
                                                     kEps);

            if (!cameraPosOk || !cameraEulerOk || !cameraOrthoOk || !targetWorldOk)
            {
                outReason = "Camera or selected node changed since preview was created. Preview rejected.";
                return false;
            }
        }
        else if (m_preview.kind == ActionKind::AddStarterLight)
        {
            if (scene.GetDirectionalLights().size() != m_preview.expectedDirLightCount)
            {
                outReason = "Directional light count changed since preview was created. Preview rejected.";
                return false;
            }
        }
        else if (m_preview.kind == ActionKind::NormalizeExposure)
        {
            const SceneSettings &settings = Settings::Get<SceneSettings>();
            const bool evChanged = std::abs(settings.exposure_ev - m_preview.expectedExposureEv) > 1e-4f;
            const bool autoChanged = settings.auto_exposure != m_preview.expectedAutoExposure;
            if (evChanged || autoChanged)
            {
                outReason = "Exposure settings changed since preview was created. Preview rejected.";
                return false;
            }
        }
        else if (m_preview.kind == ActionKind::OptimizePerformance)
        {
            const SceneSettings &settings = Settings::Get<SceneSettings>();
            const bool unchanged = settings.ssao_quality == m_preview.expectedSsaoQuality &&
                                   settings.ssr_quality == m_preview.expectedSsrQuality &&
                                   settings.atmosphere_quality == m_preview.expectedAtmosphereQuality &&
                                   settings.clouds_quality == m_preview.expectedCloudsQuality &&
                                   settings.shafts_quality == m_preview.expectedShaftsQuality &&
                                   settings.bloom_quality == m_preview.expectedBloomQuality &&
                                   settings.dof_quality == m_preview.expectedDofQuality &&
                                   settings.motion_blur_quality == m_preview.expectedMotionBlurQuality &&
                                   settings.vsm_quality == m_preview.expectedVsmQuality &&
                                   settings.shadow_map_size == m_preview.expectedShadowMapSize;
            if (!unchanged)
            {
                outReason = "Quality settings changed since preview was created. Preview rejected.";
                return false;
            }
        }
        else if (m_preview.kind == ActionKind::ResetTransform)
        {
            const mat4 &currentLocal = scene.GetLocalMatrix(m_preview.expectedNode);
            if (!MatricesMatch(m_preview.expectedLocalMatrix, currentLocal))
            {
                outReason = "Target node transform changed since preview was created. Preview rejected.";
                return false;
            }
        }

        return true;
    }

    bool AskPhasma::ApplyPreview(std::string &outReason, std::string &outLabel)
    {
        outReason.clear();
        outLabel.clear();

        Scene *scene = CurrentScene();
        if (!scene)
        {
            outReason = "No active scene is loaded.";
            m_hasPreview = false;
            m_preview = PendingPreview{};
            m_statusMessage = outReason;
            m_statusIsWarning = true;
            return false;
        }

        const auto &selection = SelectionManager::Instance();
        if (!RevalidatePreview(*scene, selection, outReason))
        {
            m_hasPreview = false;
            m_preview = PendingPreview{};
            m_statusMessage = outReason;
            m_statusIsWarning = true;
            return false;
        }

        const PendingPreview applied = m_preview;
        const std::string undoLabel = "Ask Phasma: " + applied.title;
        UndoRedo::Instance().RecordSnapshot(*scene, undoLabel);

        if (applied.kind == ActionKind::FrameCamera)
        {
            Camera *camera = ActiveCamera(scene);
            const vec3 pos(applied.plannedCameraPos[0], applied.plannedCameraPos[1], applied.plannedCameraPos[2]);
            const vec3 euler(applied.plannedCameraEuler[0], applied.plannedCameraEuler[1], applied.plannedCameraEuler[2]);

            camera->SetPosition(pos);
            camera->SetEuler(euler);
            if (applied.plannedCameraOrtho)
                camera->SetOrthographicSize(applied.plannedCameraOrthoSize);
            camera->Update();

            if (NodeId *camNode = camera->GetNodeId(); camNode && scene->IsNodeAlive(camNode))
            {
                const mat4 worldMat = glm::translate(mat4(1.0f), pos) * glm::mat4_cast(quat(euler));
                mat4 localMat = worldMat;
                if (NodeId *parent = scene->GetParent(camNode); parent && scene->IsNodeAlive(parent))
                    localMat = glm::inverse(scene->GetWorldMatrix(parent)) * worldMat;

                scene->SetLocalMatrix(camNode, localMat, true);
            }
        }
        else if (applied.kind == ActionKind::AddStarterLight)
        {
            scene->CreateDirectionalLight(nullptr);
        }
        else if (applied.kind == ActionKind::NormalizeExposure)
        {
            SceneSettings &settings = Settings::Get<SceneSettings>();
            settings.exposure_ev = 0.0f;
            settings.auto_exposure = false;
        }
        else if (applied.kind == ActionKind::OptimizePerformance)
        {
            SceneSettings &settings = Settings::Get<SceneSettings>();
            settings.ssao_quality = applied.plannedSsaoQuality;
            settings.ssr_quality = applied.plannedSsrQuality;
            settings.atmosphere_quality = applied.plannedAtmosphereQuality;
            settings.clouds_quality = applied.plannedCloudsQuality;
            settings.shafts_quality = applied.plannedShaftsQuality;
            settings.bloom_quality = applied.plannedBloomQuality;
            settings.dof_quality = applied.plannedDofQuality;
            settings.motion_blur_quality = applied.plannedMotionBlurQuality;
            settings.vsm_quality = applied.plannedVsmQuality;
            settings.shadow_map_size = applied.plannedShadowMapSize;
        }
        else if (applied.kind == ActionKind::ResetTransform)
        {
            scene->SetLocalMatrix(applied.expectedNode, mat4(1.0f), true);
        }

        scene->MarkDirty();
        if (m_gui)
            m_gui->NotifyChange();

        m_hasPreview = false;
        m_preview = PendingPreview{};
        m_lastAppliedLabel = undoLabel;
        m_statusMessage = "Applied: " + applied.title;
        m_statusIsWarning = false;
        outLabel = undoLabel;
        return true;
    }

    void AskPhasma::CancelPreview()
    {
        m_hasPreview = false;
        m_preview = PendingPreview{};
        m_statusMessage = "Cancelled — no changes were made.";
        m_statusIsWarning = false;
    }

    std::string AskPhasma::BuildDiagnosticsJson(Scene *scene)
    {
        RefreshAssetAuditIfNeeded(scene);

        const SelectionSummary sel = GatherSelectionSummary(scene, m_nodesWithMissingScript);
        const SceneSettings &settings = Settings::Get<SceneSettings>();
        const std::vector<RenderQualityStatus> report = GetRenderQualityReport();
        Console *console = m_gui ? m_gui->GetWidget<Console>() : nullptr;

        size_t fallbackCount = 0;
        for (const auto &entry : report)
        {
            if (entry.effective != entry.requested || !entry.reason.empty())
                ++fallbackCount;
        }

        const size_t dirCount = scene ? scene->GetDirectionalLights().size() : 0;
        const size_t pointCount = scene ? scene->GetPointLights().size() : 0;
        const size_t spotCount = scene ? scene->GetSpotLights().size() : 0;
        const size_t areaCount = scene ? scene->GetAreaLights().size() : 0;

        nlohmann::json missingAssetsJson = nlohmann::json::array();
        for (const auto &ref : m_missingAssets)
        {
            missingAssetsJson.push_back({
                {"owner", ref.owner},
                {"kind", ref.kind},
                {"path", ref.path},
            });
        }

        const float fps = ImGui::GetCurrentContext() ? ImGui::GetIO().Framerate : 0.0f;
        const float frameMs = fps > 0.0f ? (1000.0f / fps) : 0.0f;
        const std::string forcedReason = HdrForcedReason(settings);

        nlohmann::json out = {
            {"offline", true},
            {"selection",
             {
                 {"has_selection", sel.hasSelection},
                 {"type", sel.type},
                 {"name", sel.name},
                 {"components", sel.components},
                 {"issues", sel.issues},
             }},
            {"lights",
             {
                 {"directional", dirCount},
                 {"point", pointCount},
                 {"spot", spotCount},
                 {"area", areaCount},
                 {"total", dirCount + pointCount + spotCount + areaCount},
             }},
            {"exposure",
             {
                 {"exposure_ev", settings.exposure_ev},
                 {"auto_exposure", settings.auto_exposure},
                 {"tonemapping", settings.tonemapping},
                 {"hdr", settings.hdr || !forcedReason.empty()},
                 {"hdr_forced_reason", forcedReason},
             }},
            {"renderer_report_count", report.size()},
            {"renderer_fallback_count", fallbackCount},
            {"performance",
             {
                 {"fps", fps},
                 {"frame_ms", frameMs},
                 {"nodes", scene ? scene->GetNodeCount() : 0u},
                 {"meshes", scene ? scene->GetMeshCount() : 0u},
             }},
            {"console_errors", console ? console->GetErrorCount() : 0},
            {"console_warnings", console ? console->GetWarnCount() : 0},
            {"missing_assets", missingAssetsJson},
        };

        return out.dump();
    }

    std::string AskPhasma::HandleAction(const std::string &action, const std::string &argsJson)
    {
        nlohmann::json args = nlohmann::json::object();
        if (!argsJson.empty())
        {
            try
            {
                const nlohmann::json parsed = nlohmann::json::parse(argsJson);
                if (parsed.is_object())
                    args = parsed;
            }
            catch (...)
            {
                return R"({"error":"invalid argsJson"})";
            }
        }

        if (action == "ask_phasma.diagnostics")
            return BuildDiagnosticsJson(CurrentScene());

        if (action == "ask_phasma.ask")
        {
            if (args.contains("open") && args["open"].is_boolean() && args["open"].get<bool>())
                Open();

            const std::string prompt = (args.contains("prompt") && args["prompt"].is_string())
                                           ? args["prompt"].get<std::string>()
                                           : std::string{};
            std::snprintf(m_promptBuf, sizeof(m_promptBuf), "%s", prompt.c_str());

            m_lastResponse = ProcessPrompt(prompt);

            nlohmann::json changes = nlohmann::json::array();
            if (m_hasPreview)
            {
                for (const auto &change : m_preview.changes)
                {
                    changes.push_back({
                        {"target", change.target},
                        {"field", change.field},
                        {"old", change.oldValue},
                        {"new", change.newValue},
                    });
                }
            }

            nlohmann::json out = {
                {"kind", m_lastResponse.kind},
                {"title", m_lastResponse.title},
                {"text", m_lastResponse.text},
                {"has_preview", m_hasPreview},
                {"changes", changes},
            };
            return out.dump();
        }

        if (action == "ask_phasma.apply")
        {
            std::string reason;
            std::string label;
            const bool applied = ApplyPreview(reason, label);

            nlohmann::json out = {
                {"status", applied ? "applied" : "rejected"},
                {"reason", reason},
                {"label", label},
            };
            return out.dump();
        }

        if (action == "ask_phasma.cancel")
        {
            CancelPreview();
            return nlohmann::json{{"status", "cancelled"}}.dump();
        }

        return nlohmann::json{{"error", "unknown ask_phasma action: " + action}}.dump();
    }
} // namespace pe
