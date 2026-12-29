#include "GUI/Widgets/MaterialEditorWidget.h"
#include "GUI/Helpers.h"
#include "Scene/Material.h"
#include "Scene/PassInfoAsset.h"
#include "Scene/SceneNode.h"
#include "Scene/Scene.h"
#include "API/Command.h"
#include "API/Image.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include <imgui.h>

namespace pe
{
    static MaterialParamValue MakeDefaultValue(const MaterialFieldDesc &field)
    {
        if (field.baseType == StructMemberBaseType::Int)
            return int32_t(0);
        if (field.baseType == StructMemberBaseType::UInt)
            return uint32_t(0);
        if (field.vecSize == 1)
            return 0.f;
        if (field.vecSize == 2)
            return vec2(0.f);
        if (field.vecSize == 3)
            return vec3(0.f);
        return vec4(0.f);
    }

    // Null when the file cannot be read or decoded. ResourceManager::Load never fails: it hands back an empty Image.
    static ResourceHandle<Image> LoadSlotTexture(const std::string &path)
    {
        std::error_code ec;
        std::filesystem::path normalized = std::filesystem::weakly_canonical(std::filesystem::path(path), ec);
        if (ec)
            normalized = path;
        const std::string id(reinterpret_cast<const char *>(normalized.u8string().c_str()));

        ResourceHandle<Image> cached = ResourceManager::Get().Find<Image>(id);
        if (cached && cached->GetSRV())
            return cached;

        Queue *queue = RHII.GetMainQueue();
        CommandBuffer *cmd = queue->AcquireCommandBuffer();
        cmd->Begin();
        Image *image = Image::LoadRGBA8(cmd, id);
        cmd->End();
        queue->Submit(1, &cmd, nullptr, nullptr);
        cmd->Wait();
        queue->ReturnCommandBuffer(cmd);

        if (!image)
            return {};

        std::shared_ptr<Image> shared(image,
                                      [](Image *img)
                                      {
                                          Image::Destroy(img);
                                      });
        ResourceManager::Get().Register<Image>(id, shared);
        return ResourceHandle<Image>(shared);
    }

    static ResourceHandle<Image> FindTextureOverride(const MaterialInstance &inst, const std::string &name)
    {
        const auto &overrides = inst.GetNamedTextureOverrides();
        const auto it = overrides.find(name);
        return it != overrides.end() ? it->second : ResourceHandle<Image>();
    }

    bool MaterialEditorWidget::Draw(Mesh *mesh, NodeId *node, Scene &scene)
    {
        if (!mesh || !mesh->material)
            return false;

        Material &mat = *mesh->material;
        MaterialInstance *inst = mesh->materialInstance;
        bool modified = false;
        bool repack = false; // the layout or the bindless texture indices changed, which only a table rebuild refreshes

        // Show material name and "Instance" vs "Base" label
        if (!mat.name.empty())
            ImGui::TextDisabled("Material: %s", mat.name.c_str());
        if (inst)
            ImGui::TextColored(ImVec4(0.4f, 0.8f, 1.f, 1.f), "Editing: Instance");
        else
            ImGui::TextDisabled("Editing: Base Material");

        if (DrawPassInfoSelector(mat))
        {
            m_cachedPassInfoId.clear();
            scene.SetTexturesDirty();
            modified = true;
        }

        if (!mat.passInfoAsset)
        {
            ImGui::TextDisabled("No PassInfo assigned - using legacy PBR");
            return modified;
        }

        // Refresh cached layout if PassInfo changed
        std::string passId = mat.passInfoAsset->GetResourceId();
        if (passId != m_cachedPassInfoId)
        {
            m_cachedLayout = ReflectMaterialLayout(*mat.passInfoAsset);
            m_cachedPassInfoId = passId;
            mat.cachedLayout = m_cachedLayout;
        }

        if (!m_cachedLayout.valid)
        {
            ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "No pe_material bindings found in shader");
            return modified;
        }

        const bool parametersOpen = ImGui::TreeNodeEx("Parameters", ImGuiTreeNodeFlags_DefaultOpen);
        ui::ItemTooltip("Shader-reflected scalar and color parameters for this material.");
        if (parametersOpen)
        {
            if (inst)
                modified |= DrawInstanceParams(*inst, m_cachedLayout);
            else
                modified |= DrawReflectedParams(mat, m_cachedLayout);
            ImGui::TreePop();
        }

        if (!m_cachedLayout.textureSlots.empty())
        {
            const bool texturesOpen = ImGui::TreeNodeEx("Textures", ImGuiTreeNodeFlags_DefaultOpen);
            ui::ItemTooltip("Shader-reflected texture bindings for this material.");
            if (texturesOpen)
            {
                if (inst)
                    repack |= DrawInstanceTextures(*inst, m_cachedLayout);
                else
                    repack |= DrawReflectedTextures(mat, m_cachedLayout);
                ImGui::TreePop();
            }
        }

        // Instance override management buttons
        if (inst)
        {
            const bool overridesOpen = ImGui::TreeNodeEx("Overrides", ImGuiTreeNodeFlags_DefaultOpen);
            ui::ItemTooltip("Manage all per-instance material overrides.");
            if (overridesOpen)
            {
                if (ImGui::Button("Promote All to Base"))
                {
                    for (const auto &field : m_cachedLayout.fields)
                    {
                        if (inst->HasParamOverride(field.name))
                            mat.params[field.name] = inst->GetParam(field.name);
                    }
                    for (const auto &slot : m_cachedLayout.textureSlots)
                    {
                        if (ResourceHandle<Image> texOverride = FindTextureOverride(*inst, slot.bindingName))
                            mat.namedTextures[slot.bindingName] = texOverride;
                    }
                    mat.SyncLegacyFromParams();
                    mat.dirty = true;
                    repack = true;
                }
                ui::ItemTooltip("Copy every instance override back onto the shared base material.");
                ImGui::SameLine();
                if (ImGui::Button("Clear All Overrides"))
                {
                    for (const auto &field : m_cachedLayout.fields)
                        inst->ClearParam(field.name);
                    for (const auto &slot : m_cachedLayout.textureSlots)
                        inst->ClearNamedTexture(slot.bindingName);
                    inst->dirty = true;
                    repack = true;
                }
                ui::ItemTooltip("Remove every per-instance override and fall back to base material values.");
                ImGui::TreePop();
            }
        }

        if (repack)
        {
            scene.SetTexturesDirty();
            modified = true;
        }

        if (modified)
        {
            if (inst)
            {
                inst->dirty = true;
            }
            else
            {
                mat.SyncLegacyFromParams();
                mat.dirty = true;
            }
        }

        return modified;
    }

    bool MaterialEditorWidget::DrawPassInfoSelector(Material &mat)
    {
        bool changed = false;
        std::string currentName = mat.passInfoAsset ? mat.passInfoAsset->GetName() : "(none)";

        ImGui::Text("PassInfo:");
        ImGui::SameLine();
        if (ImGui::Button((currentName + "###PassInfo").c_str(), ImVec2(-1, 0)))
        {
            // TODO: open file picker for .pass files
        }
        const bool passInfoHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort);

        bool dragPreviewShown = false;
        if (ImGui::BeginDragDropTarget())
        {
            std::string pathStr;
            if (const ImGuiPayload *payload = ui::AcceptAssetPathPayload(pathStr))
            {
                const std::filesystem::path dropPath(pathStr);
                const std::string ext = ui::LowercaseExtension(dropPath);
                const bool valid = (ext == ".pass");

                if (payload->IsPreview())
                {
                    const std::string msg =
                        valid ? ("Drop PassInfo asset: " + ui::PathFilenameUtf8(dropPath))
                              : ("Unsupported PassInfo format: " + (ext.empty() ? std::string("(none)") : ext) +
                                 " (.pass expected)");
                    ui::DrawDropSlotPreview(valid, msg);
                    dragPreviewShown = true;
                }

                if (payload->IsDelivery())
                {
                    if (valid)
                    {
                        // Load always returns an asset; one that failed to open or parse has no variants.
                        auto loaded = ResourceManager::Get().Load<PassInfoAsset>(pathStr);
                        if (!loaded->GetVariants().empty())
                        {
                            mat.passInfoAsset = std::move(loaded);
                            mat.dirty = true;
                            changed = true;
                        }
                        else
                        {
                            PE_WARN("[MaterialEditor] Failed to load PassInfo asset '%s'", pathStr.c_str());
                        }
                    }
                    else
                    {
                        PE_WARN("[MaterialEditor] Unsupported PassInfo format '%s' (.pass expected)", pathStr.c_str());
                    }
                }
            }
            ImGui::EndDragDropTarget();
        }
        if (passInfoHovered && !dragPreviewShown)
            ui::TooltipText("Current PassInfo shader reflection asset; drag a .pass asset here to replace it.");

        return changed;
    }

    bool MaterialEditorWidget::DrawReflectedParams(Material &mat, const MaterialLayout &layout)
    {
        bool modified = false;

        for (const auto &field : layout.fields)
        {
            auto it = mat.params.find(field.name);
            MaterialParamValue value = (it != mat.params.end()) ? it->second : MakeDefaultValue(field);

            if (DrawField(field, value))
            {
                mat.params[field.name] = value;
                modified = true;
            }
            std::string tooltip = "Edit reflected material parameter '" + field.name + "'.";
            ui::ItemTooltip(tooltip.c_str());
        }

        return modified;
    }

    bool MaterialEditorWidget::DrawInstanceParams(MaterialInstance &inst, const MaterialLayout &layout)
    {
        bool modified = false;
        Material *parent = inst.GetParent();

        for (const auto &field : layout.fields)
        {
            bool hasOverride = inst.HasParamOverride(field.name);

            // Get effective value: override or parent fallback
            MaterialParamValue value;
            if (hasOverride)
            {
                value = inst.GetParam(field.name);
            }
            else
            {
                auto it = parent->params.find(field.name);
                value = (it != parent->params.end()) ? it->second : MakeDefaultValue(field);
            }

            // Dim non-overridden fields
            if (!hasOverride)
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.6f);

            if (DrawField(field, value))
            {
                inst.SetParam(field.name, value);
                modified = true;
            }
            const bool fieldHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort);

            if (!hasOverride)
                ImGui::PopStyleVar();

            // Right-click context menu for per-field override management
            if (ImGui::BeginPopupContextItem(field.name.c_str()))
            {
                if (hasOverride)
                {
                    const bool clearOverride = ImGui::MenuItem("Clear Override");
                    ui::ItemTooltip("Discard this instance value and use the base material value.");
                    if (clearOverride)
                    {
                        inst.ClearParam(field.name);
                        modified = true;
                    }
                    const bool promoteOverride = ImGui::MenuItem("Promote to Base");
                    ui::ItemTooltip("Copy this instance value to the base material, then clear the override.");
                    if (promoteOverride)
                    {
                        parent->params[field.name] = inst.GetParam(field.name);
                        inst.ClearParam(field.name);
                        parent->SyncLegacyFromParams();
                        parent->dirty = true;
                        modified = true;
                    }
                }
                else
                {
                    ImGui::TextDisabled("No override (using base)");
                }
                ImGui::EndPopup();
            }
            if (fieldHovered)
            {
                std::string tooltip = hasOverride ? "Edit instance override for '" + field.name + "'." : "Edit '" + field.name + "' to create an instance override.";
                ui::TooltipText(tooltip.c_str());
            }
        }

        return modified;
    }

    bool MaterialEditorWidget::DrawField(const MaterialFieldDesc &field, MaterialParamValue &value)
    {
        ImGui::PushID(field.name.c_str());
        bool changed = false;

        switch (field.hint)
        {
        case MaterialWidgetHint::Color4:
        {
            vec4 &v = std::get<vec4>(value);
            changed = ImGui::ColorEdit4(ui::LabelAbove(field.name.c_str()), &v.x);
            break;
        }
        case MaterialWidgetHint::Color3:
        {
            vec3 &v = std::get<vec3>(value);
            changed = ImGui::ColorEdit3(ui::LabelAbove(field.name.c_str()), &v.x);
            break;
        }
        case MaterialWidgetHint::Range01:
        {
            float &v = std::get<float>(value);
            changed = ImGui::SliderFloat(
                ui::LabelAbove(field.name.c_str()),
                &v,
                0.f,
                1.f,
                "%.3f",
                ImGuiSliderFlags_AlwaysClamp);
            break;
        }
        case MaterialWidgetHint::Range:
        {
            float &v = std::get<float>(value);
            if (field.rangeMin < field.rangeMax)
            {
                changed = ImGui::SliderFloat(
                    ui::LabelAbove(field.name.c_str()),
                    &v,
                    field.rangeMin,
                    field.rangeMax,
                    "%.3f",
                    ImGuiSliderFlags_AlwaysClamp);
            }
            else
            {
                changed = ImGui::DragFloat(ui::LabelAbove(field.name.c_str()), &v, 0.01f);
            }
            break;
        }
        case MaterialWidgetHint::Auto:
        default:
        {
            std::visit([&](auto &v)
                       {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, float>)
                    changed = ImGui::DragFloat(ui::LabelAbove(field.name.c_str()), &v, 0.01f);
                else if constexpr (std::is_same_v<T, vec2>)
                    changed = ImGui::DragFloat2(ui::LabelAbove(field.name.c_str()), &v.x, 0.01f);
                else if constexpr (std::is_same_v<T, vec3>)
                    changed = ImGui::DragFloat3(ui::LabelAbove(field.name.c_str()), &v.x, 0.01f);
                else if constexpr (std::is_same_v<T, vec4>)
                    changed = ImGui::ColorEdit4(ui::LabelAbove(field.name.c_str()), &v.x);
                else if constexpr (std::is_same_v<T, int32_t>)
                    changed = ImGui::DragInt(ui::LabelAbove(field.name.c_str()), &v);
                else if constexpr (std::is_same_v<T, uint32_t>)
                {
                    int tmp = static_cast<int>(v);
                    const bool tmpChanged = ImGui::DragInt(
                        ui::LabelAbove(field.name.c_str()),
                        &tmp,
                        1.f,
                        0,
                        INT32_MAX,
                        "%d",
                        ImGuiSliderFlags_AlwaysClamp);
                    if (tmpChanged)
                    {
                        v = static_cast<uint32_t>(tmp);
                        changed = true;
                    }
                } },
                       value);
            break;
        }
        }

        ImGui::PopID();
        return changed;
    }

    bool MaterialEditorWidget::DrawReflectedTextures(Material &mat, const MaterialLayout &layout)
    {
        bool modified = false;

        for (const auto &slot : layout.textureSlots)
        {
            auto it = mat.namedTextures.find(slot.bindingName);
            std::string label = slot.bindingName;

            // Strip pe_tex_ prefix for display
            if (label.starts_with("pe_tex_"))
                label = label.substr(7);

            Image *current = (it != mat.namedTextures.end() && it->second) ? it->second.get() : nullptr;

            ImGui::Text("%s:", label.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("%s", current ? current->GetResourceId().c_str() : "(none)");
            const bool slotHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort);

            bool dragPreviewShown = false;
            if (ImGui::BeginDragDropTarget())
            {
                std::string pathStr;
                if (const ImGuiPayload *payload = ui::AcceptAssetPathPayload(pathStr))
                {
                    const std::filesystem::path dropPath(pathStr);
                    const std::string ext = ui::LowercaseExtension(dropPath);
                    const bool valid = ui::IsSupportedTextureExtension(ext);

                    if (payload->IsPreview())
                    {
                        const std::string msg =
                            valid ? ("Drop texture onto slot '" + label + "'")
                                  : ("Unsupported texture format: " + (ext.empty() ? std::string("(none)") : ext));
                        ui::DrawDropSlotPreview(valid, msg);
                        dragPreviewShown = true;
                    }

                    if (payload->IsDelivery())
                    {
                        if (valid)
                        {
                            if (ResourceHandle<Image> loaded = LoadSlotTexture(pathStr))
                            {
                                mat.namedTextures[slot.bindingName] = std::move(loaded);
                                modified = true;
                            }
                            else
                            {
                                PE_WARN("[MaterialEditor] Failed to load texture '%s' for slot '%s'",
                                        pathStr.c_str(),
                                        label.c_str());
                            }
                        }
                        else
                        {
                            PE_WARN("[MaterialEditor] Unsupported texture format '%s' for slot '%s'",
                                    pathStr.c_str(),
                                    label.c_str());
                        }
                    }
                }
                ImGui::EndDragDropTarget();
            }
            if (slotHovered && !dragPreviewShown)
            {
                std::string tooltip = "Drop an image asset here for texture slot '" + label + "'.";
                ui::TooltipText(tooltip.c_str());
            }
        }

        return modified;
    }

    bool MaterialEditorWidget::DrawInstanceTextures(MaterialInstance &inst, const MaterialLayout &layout)
    {
        bool modified = false;
        Material *parent = inst.GetParent();

        for (const auto &slot : layout.textureSlots)
        {
            std::string label = slot.bindingName;
            if (label.starts_with("pe_tex_"))
                label = label.substr(7);

            Image *overrideTex = inst.GetNamedTexture(slot.bindingName);
            Image *parentTex = nullptr;
            {
                auto it = parent->namedTextures.find(slot.bindingName);
                if (it != parent->namedTextures.end())
                    parentTex = it->second.get();
            }

            Image *effective = overrideTex ? overrideTex : parentTex;
            bool hasOverride = (overrideTex != nullptr);

            if (!hasOverride)
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.6f);

            ImGui::Text("%s:", label.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("%s", effective ? effective->GetResourceId().c_str() : "(none)");
            const bool slotHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort);

            if (!hasOverride)
                ImGui::PopStyleVar();

            bool dragPreviewShown = false;
            if (ImGui::BeginDragDropTarget())
            {
                std::string pathStr;
                if (const ImGuiPayload *payload = ui::AcceptAssetPathPayload(pathStr))
                {
                    const std::filesystem::path dropPath(pathStr);
                    const std::string ext = ui::LowercaseExtension(dropPath);
                    const bool valid = ui::IsSupportedTextureExtension(ext);

                    if (payload->IsPreview())
                    {
                        const std::string msg =
                            valid ? ("Drop texture onto slot '" + label + "'")
                                  : ("Unsupported texture format: " + (ext.empty() ? std::string("(none)") : ext));
                        ui::DrawDropSlotPreview(valid, msg);
                        dragPreviewShown = true;
                    }

                    if (payload->IsDelivery())
                    {
                        if (valid)
                        {
                            if (ResourceHandle<Image> loaded = LoadSlotTexture(pathStr))
                            {
                                inst.SetNamedTexture(slot.bindingName, std::move(loaded));
                                modified = true;
                            }
                            else
                            {
                                PE_WARN("[MaterialEditor] Failed to load texture '%s' for slot '%s'",
                                        pathStr.c_str(),
                                        label.c_str());
                            }
                        }
                        else
                        {
                            PE_WARN("[MaterialEditor] Unsupported texture format '%s' for slot '%s'",
                                    pathStr.c_str(),
                                    label.c_str());
                        }
                    }
                }
                ImGui::EndDragDropTarget();
            }

            // Right-click context menu
            if (ImGui::BeginPopupContextItem(slot.bindingName.c_str()))
            {
                if (hasOverride)
                {
                    const bool clearOverride = ImGui::MenuItem("Clear Override");
                    ui::ItemTooltip("Discard this instance texture and use the base material texture.");
                    if (clearOverride)
                    {
                        inst.ClearNamedTexture(slot.bindingName);
                        modified = true;
                    }
                    const bool promoteOverride = ImGui::MenuItem("Promote to Base");
                    ui::ItemTooltip("Copy this instance texture to the base material, then clear the override.");
                    if (promoteOverride)
                    {
                        if (ResourceHandle<Image> texture = FindTextureOverride(inst, slot.bindingName))
                            parent->namedTextures[slot.bindingName] = texture;
                        inst.ClearNamedTexture(slot.bindingName);
                        parent->dirty = true;
                        modified = true;
                    }
                }
                else
                {
                    ImGui::TextDisabled("No override (using base)");
                }
                ImGui::EndPopup();
            }
            if (slotHovered && !dragPreviewShown)
            {
                std::string tooltip = hasOverride ? "Drop an image asset here to replace the instance texture override." : "Drop an image asset here to create an instance texture override.";
                ui::TooltipText(tooltip.c_str());
            }
        }

        return modified;
    }
} // namespace pe
