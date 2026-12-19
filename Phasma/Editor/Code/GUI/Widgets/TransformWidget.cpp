#include "TransformWidget.h"
#include "Camera/Camera.h"
#include "GUI/Helpers.h"
#include "GUI/IconsFontAwesome.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"
#include "Scene/SelectionManager.h"
#include "Systems/RendererSystem.h"
#include "imgui/ImGuizmo.h"
#include "imgui/imgui.h"
#include "imgui/imgui_internal.h"
#ifdef PE_PHYSICS
#include "Systems/PhysicsSystem.h"
#endif

namespace pe
{
    TransformWidget::TransformWidget() : Widget("Transform")
    {
    }

    TransformWidget::~TransformWidget()
    {
    }

    void TransformWidget::Init(GUI *gui)
    {
        Widget::Init(gui);
    }

    void TransformWidget::Update()
    {
    }

    void TransformWidget::DrawEmbed(NodeId *node)
    {
        const bool nodeInfoOpen = ImGui::CollapsingHeader("Node Info", ImGuiTreeNodeFlags_DefaultOpen);
        ui::ItemTooltip("Show the selected node's name, parent, children, and bounds.");
        if (nodeInfoOpen)
        {
            DrawNodeInfo(node);
        }

        ImGui::Separator();

        const bool transformOpen = ImGui::CollapsingHeader("Transform", ImGuiTreeNodeFlags_DefaultOpen);
        ui::ItemTooltip("Edit the selected node's local transform and active gizmo mode.");
        if (transformOpen)
        {
            DrawGizmoModeButtons((GetActiveScene()->GetComponentFlags(node) & Component_RuntimeUi) != 0);
            ImGui::Text("Local Transform");
            DrawPositionEditor(node);
            DrawRotationEditor(node);
            DrawScaleEditor(node);
        }
    }

    void TransformWidget::DrawNodeInfo(NodeId *node)
    {
        if (!node)
            return;

        Scene &scene = *GetActiveScene();

        char buffer[256];
        memset(buffer, 0, 256);
        const std::string &nodeName = scene.GetNodeName(node);
        memcpy(buffer, nodeName.c_str(), std::min(nodeName.length(), sizeof(buffer) - 1));
        if (ImGui::InputText(ui::LabelAbove("Name"), buffer, 256))
        {
            scene.SetNodeName(node, buffer);
        }
        ui::ItemTooltip("Rename the selected scene node.");

        if (ImGui::BeginTable("NodeInfoTypes", 2, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg))
        {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::Text("Parent");
            ImGui::TableSetColumnIndex(1);
            NodeId *parent = scene.GetParent(node);
            if (parent)
                ImGui::Text("%s", scene.GetNodeName(parent).c_str());
            else
                ImGui::Text("(root)");

            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::Text("Children Count");
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%zu", scene.GetChildren(node).size());

            ImGui::EndTable();
        }

        uint32_t nodeFlags = scene.GetComponentFlags(node);
        if (!(nodeFlags & (Component_Camera | Component_Light)))
        {
            const bool worldBoundsOpen = ImGui::CollapsingHeader("World AABB");
            ui::ItemTooltip("Show the selected node's world-space bounding box.");
            if (worldBoundsOpen)
            {
                const AABB &worldBounds = scene.GetWorldAABB(node);
                ImGui::LabelText("Min", "(%.2f, %.2f, %.2f)", worldBounds.min.x, worldBounds.min.y, worldBounds.min.z);
                ImGui::LabelText("Max", "(%.2f, %.2f, %.2f)", worldBounds.max.x, worldBounds.max.y, worldBounds.max.z);
            }
        }
    }

    void TransformWidget::DrawGizmoModeButtons(bool uiNode)
    {
        auto &selection = SelectionManager::Instance();
        GizmoOperation currentOp = selection.GetGizmoOperation();

        bool isTranslate = (currentOp == GizmoOperation::Translate);
        if (isTranslate)
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        if (ImGui::Button("Translate (W)"))
            selection.SetGizmoOperation(GizmoOperation::Translate);
        if (isTranslate)
            ImGui::PopStyleColor();
        ui::ItemTooltip("Use the move gizmo for the current selection.");

        ImGui::SameLine();

        bool isRotate = (currentOp == GizmoOperation::Rotate);
        if (isRotate)
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        if (ImGui::Button("Rotate (E)"))
            selection.SetGizmoOperation(GizmoOperation::Rotate);
        if (isRotate)
            ImGui::PopStyleColor();
        ui::ItemTooltip("Use the rotation gizmo for the current selection.");

        ImGui::SameLine();

        bool isScale = (currentOp == GizmoOperation::Scale);
        if (isScale)
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        if (ImGui::Button("Scale (R)"))
            selection.SetGizmoOperation(GizmoOperation::Scale);
        if (isScale)
            ImGui::PopStyleColor();
        ui::ItemTooltip("Use the scale gizmo for the current selection.");

        if (!uiNode) // the 2D UI gizmo has no world axes
        {
            ImGui::SameLine();
            const bool local = selection.IsGizmoLocal();
            if (ImGui::Button(local ? "Local" : "World"))
                selection.SetGizmoLocal(!local);
            ui::ItemTooltip("Gizmo axes: world, or the selection's own (local). Scale always uses local axes.");
        }

        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7.f);
        if (uiNode)
        {
            ImGui::DragFloat(ui::LabelAbove("Snap (hold Ctrl)"), &selection.UiGizmoSnap(), 0.25f, 1.f, 1000.f, "%.0f px", ImGuiSliderFlags_AlwaysClamp);
            ui::ItemTooltip("Pixel grid the element's position (move) or size (scale) snaps to while Ctrl is held.");
            return;
        }

        const char *format = currentOp == GizmoOperation::Rotate ? "%.1f deg" : currentOp == GizmoOperation::Translate ? "%.3g m"
                                                                                                                       : "%.3g";
        ImGui::DragFloat(ui::LabelAbove("Snap (hold Ctrl)"), &selection.GizmoSnap(currentOp), 0.01f, 0.001f, 1000.f, format, ImGuiSliderFlags_AlwaysClamp);
        ui::ItemTooltip("Step the gizmo snaps to while Ctrl is held during a drag.");
    }

    void TransformWidget::DrawPositionEditor(NodeId *node)
    {
        Scene &scene = *GetActiveScene();

        // For camera nodes, read/write directly from the camera's internal state
        // to avoid the node-matrix round-trip (Scene::Update overwrites the node
        // matrix each frame from camera state, so editing the matrix is unstable).
        if (scene.GetComponentFlags(node) & Component_Camera)
        {
            if (Camera *cam = scene.GetCameraForNode(node))
            {
                vec3 pos = cam->GetPosition();
                vec3 oldPos = pos;
                DrawVec3Control(TransformType::Position, pos);
                if (pos != oldPos)
                    cam->SetPosition(pos);
            }
            return;
        }

        const mat4 &localMatrix = scene.GetLocalMatrix(node);
        float t[3], r[3], s[3];
        ImGuizmo::DecomposeMatrixToComponents(value_ptr(localMatrix), t, r, s);
        vec3 pos = vec3(t[0], t[1], t[2]);
        vec3 oldPos = pos;

        DrawVec3Control(TransformType::Position, pos);
        if (pos != oldPos)
        {
            float nt[3] = {pos.x, pos.y, pos.z};
            ApplyLocalTransform(node, nt, r, s);
        }
    }

    void TransformWidget::DrawRotationEditor(NodeId *node)
    {
        Scene &scene = *GetActiveScene();

        // For camera nodes, read/write directly from camera's euler.
        // Camera::Rotate() negates xoffset for yaw (y = -xoffset * speed),
        // so Y is negated in display so that dragging right = camera looks right.
        if (scene.GetComponentFlags(node) & Component_Camera)
        {
            if (Camera *cam = scene.GetCameraForNode(node))
            {
                const vec3 &euler = cam->GetEuler();
                vec3 eulerDeg = vec3(degrees(euler.x), -degrees(euler.y), degrees(euler.z));
                vec3 oldRot = eulerDeg;
                DrawVec3Control(TransformType::Rotation, eulerDeg);
                if (glm::any(glm::notEqual(eulerDeg, oldRot, 0.001f)))
                    cam->SetEuler(radians(vec3(eulerDeg.x, -eulerDeg.y, eulerDeg.z)));
            }
            return;
        }

        const mat4 &localMatrix = scene.GetLocalMatrix(node);
        float t[3], r[3], s[3];
        ImGuizmo::DecomposeMatrixToComponents(value_ptr(localMatrix), t, r, s);
        vec3 eulerDeg = vec3(r[0], r[1], r[2]);
        vec3 oldRot = eulerDeg;

        DrawVec3Control(TransformType::Rotation, eulerDeg);
        if (glm::any(glm::notEqual(eulerDeg, oldRot, 0.001f)))
        {
            float nr[3] = {eulerDeg.x, eulerDeg.y, eulerDeg.z};
            ApplyLocalTransform(node, t, nr, s);
        }
    }

    void TransformWidget::DrawScaleEditor(NodeId *node)
    {
        Scene &scene = *GetActiveScene();

        // Cameras and lights don't support scaling
        if (scene.GetComponentFlags(node) & (Component_Camera | Component_Light))
            return;

        const mat4 &localMatrix = scene.GetLocalMatrix(node);
        float t[3], r[3], s[3];
        ImGuizmo::DecomposeMatrixToComponents(value_ptr(localMatrix), t, r, s);
        vec3 scl = vec3(s[0], s[1], s[2]);
        vec3 oldScale = scl;

        DrawVec3Control(TransformType::Scale, scl, 1.0f);
        if (scl != oldScale)
        {
            float ns[3] = {std::max(scl.x, 0.001f), std::max(scl.y, 0.001f), std::max(scl.z, 0.001f)};
            ApplyLocalTransform(node, t, r, ns);
#ifdef PE_PHYSICS
            if (auto *ps = GetGlobalSystem<PhysicsSystem>())
                ps->NotifyScaleChanged(scene, node);
#endif
        }
    }

    void TransformWidget::DrawVec3Control(TransformType type, vec3 &values, float resetValue, float columnWidth)
    {
        std::string label;
        switch (type)
        {
        case TransformType::Position:
            label = "##Position";
            break;
        case TransformType::Rotation:
            label = "##Rotation";
            break;
        case TransformType::Scale:
            label = "##Scale";
            break;
        }

        ImGui::PushID(label.c_str());

        ImGui::Columns(2);
        ImGui::SetColumnWidth(0, std::min(columnWidth * ImGui::GetIO().FontGlobalScale, ImGui::GetWindowWidth() * 0.4f));

        if (type == TransformType::Position)
        {
            ImGui::Text(ICON_FA_ARROWS_ALT "  Position");
        }
        else if (type == TransformType::Rotation)
        {
            ImGui::Text(ICON_FA_SYNC_ALT "  Rotation");
        }
        else if (type == TransformType::Scale)
        {
            ImGui::Text(ICON_FA_EXPAND "  Scale");
        }

        ImGui::NextColumn();

        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{5, 0});
        ImGui::PushMultiItemsWidths(3, ImGui::CalcItemWidth());

        const char *format = "%.2f";
        if (type == TransformType::Position)
            format = "%.2f m";
        else if (type == TransformType::Rotation)
            format = "%.2f\xC2\xB0";

        // X
        ImGui::DragFloat("##X", &values.x, 0.1f, 0.0f, 0.0f, format);
        ui::ItemTooltip(type == TransformType::Position ? "Edit local X position." : (type == TransformType::Rotation ? "Edit local X rotation in degrees." : "Edit local X scale."));
        ImGui::PopItemWidth();
        ImGui::SameLine();

        // Y
        ImGui::DragFloat("##Y", &values.y, 0.1f, 0.0f, 0.0f, format);
        ui::ItemTooltip(type == TransformType::Position ? "Edit local Y position." : (type == TransformType::Rotation ? "Edit local Y rotation in degrees." : "Edit local Y scale."));
        ImGui::PopItemWidth();
        ImGui::SameLine();

        // Z
        ImGui::DragFloat("##Z", &values.z, 0.1f, 0.0f, 0.0f, format);
        ui::ItemTooltip(type == TransformType::Position ? "Edit local Z position." : (type == TransformType::Rotation ? "Edit local Z rotation in degrees." : "Edit local Z scale."));
        ImGui::PopItemWidth();

        ImGui::PopStyleVar();
        ImGui::Columns(1);
        ImGui::PopID();
    }

    void TransformWidget::ApplyLocalTransform(NodeId *node, const float t[3], const float r[3], const float s[3])
    {
        if (!node)
            return;

        float matrix[16];
        ImGuizmo::RecomposeMatrixFromComponents(t, r, s, matrix);

        Scene &scene = *GetActiveScene();
        scene.SetLocalMatrix(node, make_mat4(matrix));
    }
} // namespace pe
