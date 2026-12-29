#include "CommandPalette.h"
#include "ECS/Context.h"
#include "GUI/GUI.h"
#include "Scene/Scene.h"
#include "Scene/SelectionManager.h"
#include "Systems/RendererSystem.h"
#include "imgui/imgui.h"
#include <nlohmann/json.hpp>

namespace pe
{
    namespace
    {
        constexpr const char *kPopupId = "##CommandPalette";
        constexpr int kMaxVisibleRows = 12;
        constexpr size_t kMaxAssets = 20000;

        std::string Lower(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c)
                           {
                               return static_cast<char>(std::tolower(c));
                           });
            return s;
        }

        // Actions that need arguments, return data only, or hide the whole editor GUI stay MCP-only.
        bool PaletteSkips(const std::string &id, const std::string &kind)
        {
            const bool needsArgs = id.rfind("voxelpainter.", 0) == 0;
            const bool hidesEditor = id == "editor.render.toggle";
            const bool isSelf = id == "edit.command_palette";
            return needsArgs || hidesEditor || isSelf || kind == "query";
        }

        Scene *CurrentScene()
        {
            auto *renderer = GetGlobalSystem<RendererSystem>();
            return renderer ? &renderer->GetScene() : nullptr;
        }

        const char *Aliases(const std::string &id)
        {
            if (id == "file.load_model")
                return " import model mesh";
            if (id == "file.load_scene")
                return " open scene";
            if (id == "window.profiler")
                return " lag slow performance fps frame time";
            if (id == "window.properties")
                return " inspector";
            if (id == "window.hierarchy")
                return " scene tree outliner";
            if (id == "layout.reset")
                return " restore panels missing windows";
            if (id == "play.start")
                return " run game";
            if (id == "play.pause")
                return " resume";
            if (id == "gizmo.transform")
                return " move rotate scale";
            if (id.starts_with("layout.font."))
                return " text size";

            return "";
        }

        int MatchRank(const std::string &haystack, size_t labelSize, const std::string &query)
        {
            if (query.empty() || (labelSize == query.size() && haystack.starts_with(query)))
                return 0;

            if (haystack.find(query) != std::string::npos)
                return 1;

            size_t pos = 0;
            for (char c : query)
            {
                if (c == ' ')
                    continue;

                pos = haystack.find(c, pos);
                if (pos == std::string::npos)
                    return -1;

                ++pos;
            }
            return 2;
        }
    } // namespace

    void CommandPalette::Open()
    {
        m_open = true;
        m_justOpened = true;
        m_query[0] = 0;
        Refresh();
        Filter();
    }

    void CommandPalette::Refresh()
    {
        m_entries.clear();
        m_assetsTruncated = false;
        if (!m_gui)
            return;

        const nlohmann::json j = nlohmann::json::parse(m_gui->QueryEditorActions(kMaxAssets), nullptr, false);
        if (!j.is_discarded())
        {
            m_assetsTruncated = j.value("assets_truncated", false);

            if (j.contains("actions") && j["actions"].is_array())
            {
                for (const auto &a : j["actions"])
                {
                    Entry e;
                    e.id = a.value("id", "");
                    e.label = a.value("label", e.id);
                    e.category = a.value("category", "");
                    if (e.id.empty() || PaletteSkips(e.id, a.value("kind", "")))
                        continue;

                    e.enabled = a.value("enabled", true);
                    e.hasChecked = a.contains("checked");
                    e.checked = a.value("checked", false);
                    e.toggle = a.value("kind", "") == "toggle";
                    e.haystack = Lower(e.label + " " + e.category + " " + e.id + Aliases(e.id));
                    m_entries.push_back(std::move(e));
                }
            }

            auto appendExtra = [&](const char *key, const char *defaultCategory)
            {
                if (!j.contains(key) || !j[key].is_array())
                    return;

                for (const auto &item : j[key])
                {
                    Entry e;
                    e.id = item.value("id", "");
                    e.label = item.value("label", e.id);
                    e.category = item.value("category", defaultCategory);
                    if (e.id.empty())
                        continue;

                    e.enabled = item.value("enabled", true);
                    e.detail = item.value("detail", "");
                    if (item.contains("args") && item["args"].is_object())
                        e.argsJson = item["args"].dump();

                    const std::string aliases = item.value("aliases", "");
                    e.haystack = Lower(e.label + " " + e.category + " " + e.detail + " " + aliases + " " + e.id);
                    m_entries.push_back(std::move(e));
                }
            };

            appendExtra("settings", "Settings");
            appendExtra("assets", "Asset");
            appendExtra("help", "Help");
        }

        AddObjects();
    }

    void CommandPalette::AddObjects()
    {
        std::erase_if(m_entries,
                      [](const Entry &entry)
                      {
                          return entry.object.nodeId != nullptr;
                      });

        Scene *scene = CurrentScene();
        m_scene = scene;
        if (!scene)
            return;

        m_generation = scene->GetGeneration();
        m_nodeCount = scene->GetNodeCount();
        m_entries.reserve(m_entries.size() + m_nodeCount);

        for (uint32_t i = 0; i < m_nodeCount; ++i)
        {
            NodeId *node = scene->GetNodeId(i);
            if (!scene->IsNodeAlive(node))
                continue;

            Entry e;
            e.object = scene->MakeHandle(node);
            e.label = scene->GetNodeName(node);
            e.category = "Object #" + std::to_string(i);
            if (NodeId *parent = scene->GetParent(node))
                e.category += " / " + scene->GetNodeName(parent);

            e.haystack = Lower(e.label + " " + e.category);
            m_entries.push_back(std::move(e));
        }
    }

    bool CommandPalette::Available(const Entry &entry) const
    {
        if (!entry.object.nodeId)
            return entry.enabled;

        const Scene *scene = CurrentScene();
        if (!scene || scene != m_scene || !entry.object.IsReady(*scene))
            return false;

        return scene->GetNodeName(entry.object.nodeId) == entry.label;
    }

    void CommandPalette::Filter()
    {
        const std::string query = Lower(m_query);
        m_matches.clear();
        m_matches.reserve(m_entries.size());
        std::vector<int> substring;
        std::vector<int> fuzzy;
        for (int i = 0; i < static_cast<int>(m_entries.size()); i++)
        {
            const Entry &entry = m_entries[i];
            const int rank = MatchRank(entry.haystack, entry.label.size(), query);
            if (rank == 0)
                m_matches.push_back(i);
            else if (rank == 1)
                substring.push_back(i);
            else if (rank == 2)
                fuzzy.push_back(i);
        }

        m_matches.insert(m_matches.end(), substring.begin(), substring.end());
        m_matches.insert(m_matches.end(), fuzzy.begin(), fuzzy.end());

        m_cursor = 0;
        m_cursorMoved = true;
    }

    void CommandPalette::Run(const Entry &entry)
    {
        if (!m_gui || !Available(entry))
            return;

        if (entry.object.nodeId)
        {
            SelectionManager::Instance().Select(entry.object.nodeId);
            return;
        }

        PE_INFO("[Command] %s (%s)", entry.label.c_str(), entry.id.c_str());

        const nlohmann::json result =
            nlohmann::json::parse(m_gui->InvokeEditorAction(entry.id, entry.argsJson.c_str()), nullptr, false);
        if (!result.is_discarded() && result.contains("error"))
            PE_WARN("[Palette] %s: %s", entry.label.c_str(), result["error"].dump().c_str());
    }

    int CommandPalette::InputCallback(ImGuiInputTextCallbackData *data)
    {
        auto *self = static_cast<CommandPalette *>(data->UserData);
        if (data->EventFlag != ImGuiInputTextFlags_CallbackHistory || self->m_matches.empty())
            return 0;

        const int last = static_cast<int>(self->m_matches.size()) - 1;
        if (data->EventKey == ImGuiKey_UpArrow)
            self->m_cursor = self->m_cursor > 0 ? self->m_cursor - 1 : last;
        else if (data->EventKey == ImGuiKey_DownArrow)
            self->m_cursor = self->m_cursor < last ? self->m_cursor + 1 : 0;

        self->m_cursorMoved = true;
        return 0;
    }

    void CommandPalette::DrawRow(int index, bool &run)
    {
        const Entry &e = m_entries[m_matches[index]];
        const bool available = Available(e);
        ImGui::PushID(index);
        ImGui::BeginDisabled(!available);

        if (ImGui::Selectable("##row", index == m_cursor))
        {
            m_cursor = index;
            run = true;
        }

        if (index == m_cursor && m_cursorMoved)
            ImGui::SetScrollHereY();

        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        {
            const std::string tipDetail = !e.detail.empty() ? ("\n" + e.detail) : "";
            const std::string tipId = !e.id.empty() ? ("\n" + e.id) : "";
            ImGui::SetTooltip("%s / %s%s%s", e.category.c_str(), e.label.c_str(), tipDetail.c_str(), tipId.c_str());
        }

        ImGui::SameLine(0.0f, 0.0f);
        if (!available)
        {
            ImGui::TextUnformatted("Unavailable");
            ImGui::SameLine();
        }

        ImGui::TextDisabled("%s /", e.category.c_str());
        ImGui::SameLine();
        if (e.toggle)
        {
            ImGui::TextUnformatted("Toggle");
            ImGui::SameLine();
        }

        ImGui::TextUnformatted(e.label.empty() ? "(Unnamed)" : e.label.c_str());
        if (e.hasChecked)
        {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", e.checked ? "On" : "Off");
        }
        else if (!e.detail.empty())
        {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", e.detail.c_str());
        }

        ImGui::EndDisabled();
        ImGui::PopID();
    }

    void CommandPalette::DrawResults(bool &run)
    {
        const int rows = std::clamp(static_cast<int>(m_matches.size()), 1, kMaxVisibleRows);
        const float height = rows * ImGui::GetTextLineHeightWithSpacing() + ImGui::GetStyle().WindowPadding.y;
        if (!ImGui::BeginChild("##results", ImVec2(0.0f, height)))
        {
            ImGui::EndChild();
            return;
        }

        if (m_matches.empty())
            ImGui::TextDisabled("No matching commands, settings, objects, or assets");

        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(m_matches.size()), ImGui::GetTextLineHeightWithSpacing());
        if (m_cursorMoved && !m_matches.empty())
            clipper.IncludeItemByIndex(m_cursor);

        while (clipper.Step())
        {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
                DrawRow(i, run);
        }

        m_cursorMoved = false;
        ImGui::EndChild();
    }

    void CommandPalette::Update()
    {
        if (m_justOpened)
            ImGui::OpenPopup(kPopupId);

        const ImGuiViewport *vp = ImGui::GetMainViewport();
        const float width = std::min(560.0f, vp->WorkSize.x * 0.8f);
        const ImVec2 topCenter(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + 48.0f);
        ImGui::SetNextWindowPos(topCenter, ImGuiCond_Always, ImVec2(0.5f, 0.0f));
        ImGui::SetNextWindowSize(ImVec2(width, 0.0f));
        if (!ImGui::BeginPopup(kPopupId))
        {
            m_open = false;
            return;
        }

        if (m_justOpened)
            ImGui::SetKeyboardFocusHere();
        m_justOpened = false;

        ImGui::SetNextItemWidth(-FLT_MIN);
        const ImGuiInputTextFlags flags = ImGuiInputTextFlags_CallbackHistory;
        const bool edited = ImGui::InputTextWithHint("##query",
                                                     "Search commands, settings, objects, assets, and help...",
                                                     m_query,
                                                     sizeof(m_query),
                                                     flags,
                                                     &CommandPalette::InputCallback,
                                                     this);
        const Scene *scene = CurrentScene();
        const bool sceneSwitched = scene != m_scene || (scene && scene->GetGeneration() != m_generation);
        if (sceneSwitched)
            Refresh();
        else if (edited && scene && scene->GetNodeCount() != m_nodeCount)
            AddObjects(); // Only on typing, which resets the row anyway; Available() rejects deleted nodes.

        if (edited || sceneSwitched)
            Filter();

        bool run = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
        DrawResults(run);
        if (m_assetsTruncated)
            ImGui::TextDisabled("Only the first %zu asset files are searched. Use the File Browser for the rest.", kMaxAssets);

        const bool valid = m_cursor >= 0 && m_cursor < static_cast<int>(m_matches.size());
        if (run && valid && !sceneSwitched)
        {
            const Entry entry = m_entries[m_matches[m_cursor]];
            if (Available(entry))
            {
                ImGui::CloseCurrentPopup();
                m_open = false;
                Run(entry);
            }
        }

        ImGui::EndPopup();
    }
} // namespace pe
