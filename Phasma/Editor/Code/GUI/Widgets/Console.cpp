#include "Console.h"

#include "GUI/GUI.h"
#include "GUI/GUIState.h"
#include "GUI/Helpers.h"
#include "Script/ScriptSystem.h"

#include <nlohmann/json.hpp>
#include <unordered_map>

namespace pe
{
    namespace
    {
        constexpr size_t kMaxLogs = 10000;
        constexpr size_t kTrimLogs = kMaxLogs / 10; // trim in batches so the erase is paid once per kTrimLogs lines
        constexpr int kMaxSuggestionRows = 8;
        constexpr const char *kCommandsCmd = "/commands";

        bool IsTokenChar(char c)
        {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == ':';
        }

        // Start of the word being completed: the whole line for a /command, else the trailing Lua name.
        size_t TokenStart(const char *text, size_t len)
        {
            if (len > 0 && text[0] == '/')
                return 0;

            size_t start = len;
            while (start > 0 && IsTokenChar(text[start - 1]))
                --start;

            return start;
        }

        size_t FindInsensitive(std::string_view text, std::string_view needle)
        {
            const auto it = std::search(text.begin(),
                                        text.end(),
                                        needle.begin(),
                                        needle.end(),
                                        [](char a, char b)
                                        {
                                            return std::tolower(static_cast<unsigned char>(a)) ==
                                                   std::tolower(static_cast<unsigned char>(b));
                                        });
            return it == text.end() ? std::string::npos : size_t(it - text.begin());
        }

        std::string CompleteLine(const char *line, const std::string &name)
        {
            const size_t len = std::strlen(line);
            return std::string(line, TokenStart(line, len)) + name;
        }

        bool ContainsInsensitive(std::string_view text, std::string_view needle)
        {
            return FindInsensitive(text, needle) != std::string::npos;
        }

        std::string NormalizeSlashes(std::string path)
        {
            std::replace(path.begin(), path.end(), '\\', '/');
            return path;
        }

        bool IsPathDelimiter(char c)
        {
            return c == '"' || c == '\'' || c == '[' || c == ']' ||
                   c == '(' || c == ')' || c == '<' || c == '>' ||
                   c == ',' || c == ';' || c == '\n' || c == '\r' ||
                   c == '\t' || c == ' ';
        }

        std::string ExtractAssetsRelativeLuaPath(std::string_view text)
        {
            size_t searchPos = 0;
            while (searchPos < text.size())
            {
                const size_t relPos = FindInsensitive(text.substr(searchPos), ".lua");
                if (relPos == std::string::npos)
                    return {};

                const size_t extPos = searchPos + relPos;
                const size_t endPos = extPos + 4;
                searchPos = endPos;

                if (endPos < text.size())
                {
                    const unsigned char next = static_cast<unsigned char>(text[endPos]);
                    if (std::isalnum(next) || next == '_')
                        continue;
                }

                size_t startPos = extPos;
                const char closingQuote =
                    (endPos < text.size() && (text[endPos] == '"' || text[endPos] == '\'')) ? text[endPos] : '\0';
                bool matchedOpeningQuote = false;
                if (closingQuote != '\0')
                {
                    size_t scanPos = extPos;
                    while (scanPos > 0)
                    {
                        const char c = text[scanPos - 1];
                        if (c == closingQuote)
                        {
                            startPos = scanPos;
                            matchedOpeningQuote = true;
                            break;
                        }

                        if (c == '\n' || c == '\r')
                            break;

                        --scanPos;
                    }
                }

                if (!matchedOpeningQuote)
                {
                    while (startPos > 0)
                    {
                        const char c = text[startPos - 1];
                        if (IsPathDelimiter(c))
                            break;

                        if (c == ':')
                        {
                            const bool isDriveLetter =
                                startPos >= 2 &&
                                std::isalpha(static_cast<unsigned char>(text[startPos - 2])) &&
                                startPos < text.size() &&
                                (text[startPos] == '/' || text[startPos] == '\\') &&
                                (startPos == 2 || IsPathDelimiter(text[startPos - 3]));
                            if (!isDriveLetter)
                                break;
                        }

                        --startPos;
                    }
                }

                std::string candidate = NormalizeSlashes(std::string(text.substr(startPos, endPos - startPos)));
                const bool originallyRooted = !candidate.empty() && candidate.front() == '/';
                bool matchedAssetsPrefix = false;

                std::string assetsRoot = NormalizeSlashes(Path::Assets);
                if (!assetsRoot.empty() && assetsRoot.back() != '/')
                    assetsRoot.push_back('/');

                if (!assetsRoot.empty() && FindInsensitive(candidate, assetsRoot) == 0)
                {
                    candidate.erase(0, assetsRoot.size());
                    matchedAssetsPrefix = true;
                }
                else if (FindInsensitive(candidate, "Assets/") == 0)
                {
                    candidate.erase(0, 7);
                    matchedAssetsPrefix = true;
                }
                else
                {
                    const size_t assetsMarker = FindInsensitive(candidate, "/Assets/");
                    if (assetsMarker != std::string::npos)
                    {
                        candidate.erase(0, assetsMarker + 8);
                        matchedAssetsPrefix = true;
                    }
                }

                if (originallyRooted && !matchedAssetsPrefix)
                    continue;

                while (candidate.rfind("./", 0) == 0)
                    candidate.erase(0, 2);
                while (!candidate.empty() && candidate.front() == '/')
                    candidate.erase(0, 1);

                const bool invalid = candidate.empty() ||
                                     candidate.find(':') != std::string::npos ||
                                     candidate.find("..") != std::string::npos;
                if (!invalid)
                    return candidate;
            }

            return {};
        }

        struct LogDiagnosis
        {
            const char *cause = nullptr;
            const char *actionLabel = nullptr;
            const char *actionId = nullptr;
            std::string actionArgs;
            const char *revealLabel = nullptr;
            std::string scriptPath;

            bool HasHint() const
            {
                return cause != nullptr;
            }
        };

        struct PendingAction
        {
            std::string id;
            std::string args;
        };

        struct GroupKey
        {
            LogType type = LogType::Info;
            std::string_view text;

            bool operator==(const GroupKey &other) const
            {
                return type == other.type && text == other.text;
            }
        };

        struct GroupKeyHash
        {
            size_t operator()(const GroupKey &key) const
            {
                const size_t h1 = std::hash<int>{}(static_cast<int>(key.type));
                const size_t h2 = std::hash<std::string_view>{}(key.text);
                return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
            }
        };

        LogDiagnosis DiagnoseLogEntry(const LogEntry &entry)
        {
            if (entry.type != LogType::Warn && entry.type != LogType::Error)
                return {};

            const std::string_view text = entry.text;
            LogDiagnosis d;

            if (ContainsInsensitive(text, "[Pipeline]") || ContainsInsensitive(text, "pipeline script"))
            {
                d.cause = "Pipeline script failed to load or initialize; previous pipeline remains active when switching.";
                d.actionLabel = "Pipeline Settings";
                d.actionId = "window.settings";
                d.actionArgs = R"({"group":"Scene","section":"Pipeline","key":"pipeline_script"})";
                d.scriptPath = ExtractAssetsRelativeLuaPath(text);
                if (!d.scriptPath.empty())
                    d.revealLabel = "Reveal File";
                return d;
            }

            if (ContainsInsensitive(text, "[Lua]") && ContainsInsensitive(text, ".lua"))
            {
                d.cause = "Lua script runtime or syntax error.";
                d.actionLabel = "Open Script Editor";
                d.actionId = "window.script_editor";
                d.actionArgs = R"({"open":true})";
                d.scriptPath = ExtractAssetsRelativeLuaPath(text);
                if (!d.scriptPath.empty())
                    d.revealLabel = "Reveal Script";
                return d;
            }

            if (ContainsInsensitive(text, "[Shader]") ||
                ContainsInsensitive(text, ".hlsl") ||
                ContainsInsensitive(text, ".slang"))
            {
                d.cause = "Shader compilation or reflection failed.";
                d.actionLabel = "Shader Editor";
                d.actionId = "window.shader_editor";
                d.actionArgs = R"({"open":true})";
                return d;
            }

            if (ContainsInsensitive(text, "not supported; using"))
            {
                d.cause = "Requested presentation mode is unavailable on this surface; saved scene preference is preserved.";
                d.actionLabel = "Rendering Settings";
                d.actionId = "window.settings";
                d.actionArgs = R"({"group":"Scene","section":"Rendering","key":"preferred_present_mode"})";
                return d;
            }

            const bool isImportOrAssetError =
                ContainsInsensitive(text, "[Import]") ||
                ContainsInsensitive(text, "PhasmaCook") ||
                ContainsInsensitive(text, "Failed to load model") ||
                ContainsInsensitive(text, "asset not found");
            if (isImportOrAssetError)
            {
                d.cause = "Asset missing or model cook/load failed. Source models must be cooked to .pemesh.";
                d.actionLabel = "File Browser";
                d.actionId = "window.file_browser";
                d.actionArgs = R"({"open":true})";
                return d;
            }

            return {};
        }

        ImVec4 LogColor(LogType type)
        {
            switch (type)
            {
            case LogType::Warn:
                return ui::StatusColor(ui::StatusTone::Warning);
            case LogType::Error:
                return ui::StatusColor(ui::StatusTone::Error);
            case LogType::Info:
            default:
                return ImGui::GetStyleColorVec4(ImGuiCol_Text);
            }
        }

        bool DrawFilterToggle(const char *label, bool &enabled, const ImVec4 *accentText, const char *tooltip)
        {
            const ImVec4 activeBg = ImGui::GetStyleColorVec4(ImGuiCol_Button);
            const ImVec4 activeHover = ImGui::GetStyleColorVec4(ImGuiCol_ButtonHovered);
            const ImVec4 inactiveBg = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
            const ImVec4 textColor = enabled
                                         ? (accentText ? *accentText : ImGui::GetStyleColorVec4(ImGuiCol_Text))
                                         : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);

            ImGui::PushStyleColor(ImGuiCol_Button, enabled ? activeBg : inactiveBg);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, activeHover);
            ImGui::PushStyleColor(ImGuiCol_Text, textColor);
            const bool clicked = ImGui::Button(label);
            ImGui::PopStyleColor(3);

            if (clicked)
                enabled = !enabled;

            ui::ItemTooltip(tooltip);
            return clicked;
        }

        float MeasureLogEntryHeight(const LogEntry &entry, float wrapWidth)
        {
            float height = ImTrunc(ImGui::CalcTextSize(entry.text.c_str(), nullptr, false, wrapWidth).y);

            if (entry.type != LogType::Warn && entry.type != LogType::Error)
                return height;

            const LogDiagnosis diagnosis = DiagnoseLogEntry(entry);
            if (!diagnosis.HasHint())
                return height;

            const float indent = ImGui::GetFontSize();
            const float causeWrap = std::max(1.0f, wrapWidth - indent);
            const std::string causeText = std::string("Cause: ") + diagnosis.cause;
            height += ImTrunc(ImGui::CalcTextSize(causeText.c_str(), nullptr, false, causeWrap).y);
            height += ImTrunc(ImGui::GetFontSize()) + 3.0f;
            return height;
        }

        void DrawLogRow(size_t rowId, const LogEntry &log, int repeatCount, PendingAction &pendingAction)
        {
            if (repeatCount > 1)
            {
                char badge[24];
                std::snprintf(badge, sizeof(badge), "[x%d]", repeatCount);
                ImGui::TextDisabled("%s", badge);
                ImGui::SameLine(0.0f, 4.0f);
            }

            ImGui::PushStyleColor(ImGuiCol_Text, LogColor(log.type));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(log.text.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();

            const LogDiagnosis diagnosis = DiagnoseLogEntry(log);
            if (!diagnosis.HasHint())
                return;

            ImGui::PushID(static_cast<int>(rowId));
            const float indent = ImGui::GetFontSize();
            ImGui::Indent(indent);

            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::Text("Cause: %s", diagnosis.cause);
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();

            bool drewButton = false;
            if (diagnosis.actionLabel && diagnosis.actionId)
            {
                if (ImGui::SmallButton(diagnosis.actionLabel))
                {
                    pendingAction.id = diagnosis.actionId;
                    pendingAction.args = diagnosis.actionArgs;
                }
                drewButton = true;
            }

            if (diagnosis.revealLabel && !diagnosis.scriptPath.empty())
            {
                if (drewButton)
                    ImGui::SameLine(0.0f, 6.0f);

                if (ImGui::SmallButton(diagnosis.revealLabel))
                {
                    pendingAction.id = "file.reveal_asset";
                    pendingAction.args = nlohmann::json{{"path", diagnosis.scriptPath}}.dump();
                }
                ui::ItemTooltip(diagnosis.scriptPath.c_str());
            }

            ImGui::Dummy(ImVec2(0.0f, 3.0f));
            ImGui::Unindent(indent);
            ImGui::PopID();
        }
    } // namespace

    void Console::Clear()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_logs.clear();
        m_groupedEntries.clear();
        m_offsets.clear();
        ++m_logRevision;
        m_groupCacheRevision = m_logRevision;
        m_trimmedHeight = 0.0f;
        m_warnCount.store(0);
        m_errorCount.store(0);
    }

    void Console::RebuildGroupedEntries()
    {
        m_groupedEntries.clear();
        std::unordered_map<GroupKey, size_t, GroupKeyHash> indexMap;
        indexMap.reserve(m_logs.size());

        for (size_t i = 0; i < m_logs.size(); i++)
        {
            const GroupKey key{m_logs[i].type, m_logs[i].text};
            const auto it = indexMap.find(key);
            if (it != indexMap.end())
            {
                ++m_groupedEntries[it->second].count;
            }
            else
            {
                indexMap.emplace(key, m_groupedEntries.size());
                m_groupedEntries.push_back({i, 1});
            }
        }

        m_groupCacheRevision = m_logRevision;
    }

    void Console::TrimLogs()
    {
        const size_t trimCount = std::min(kTrimLogs, m_logs.size());
        int evictedWarns = 0;
        int evictedErrors = 0;
        for (size_t i = 0; i < trimCount; i++)
        {
            if (m_logs[i].type == LogType::Warn)
                ++evictedWarns;
            else if (m_logs[i].type == LogType::Error)
                ++evictedErrors;
        }

        if (evictedWarns > 0)
            m_warnCount.store(std::max(0, m_warnCount.load() - evictedWarns));
        if (evictedErrors > 0)
            m_errorCount.store(std::max(0, m_errorCount.load() - evictedErrors));

        m_logs.erase(m_logs.begin(), m_logs.begin() + trimCount);

        if (m_offsets.size() <= trimCount)
        {
            m_offsets.clear();
            return;
        }

        const float removedHeight = m_offsets[trimCount];
        m_offsets.erase(m_offsets.begin(), m_offsets.begin() + trimCount);
        for (float &offset : m_offsets)
            offset -= removedHeight;

        m_trimmedHeight += removedHeight;
    }

    void Console::MeasureLogs(float wrapWidth)
    {
        ImFont *font = ImGui::GetFont();
        const float fontSize = ImGui::GetFontSize();
        const bool layoutChanged = wrapWidth != m_layoutWidth ||
                                   font != m_layoutFont ||
                                   fontSize != m_layoutFontSize;
        if (layoutChanged)
        {
            m_offsets.clear();
            m_layoutWidth = wrapWidth;
            m_layoutFont = font;
            m_layoutFontSize = fontSize;
        }

        if (m_offsets.empty())
            m_offsets.push_back(0.0f);

        // ItemSize truncates each line advance; truncate the same way so offsets match the drawn layout
        for (size_t i = m_offsets.size() - 1; i < m_logs.size(); i++)
        {
            const float height = MeasureLogEntryHeight(m_logs[i], wrapWidth);
            m_offsets.push_back(m_offsets.back() + height);
        }
    }

    void Console::AddLog(LogType type, const char *fmt, ...)
    {
        // Format string
        char buf[1024];
        va_list args;
        va_start(args, fmt);
        vsnprintf(buf, IM_ARRAYSIZE(buf), fmt, args);
        buf[IM_ARRAYSIZE(buf) - 1] = 0;
        va_end(args);

        std::lock_guard<std::mutex> lock(m_mutex);
        m_logs.push_back({std::string(buf), type});
        if (m_logs.size() > kMaxLogs)
            TrimLogs();
        ++m_logRevision;

        if (type == LogType::Warn)
            m_warnCount.fetch_add(1);
        else if (type == LogType::Error)
            m_errorCount.fetch_add(1);

        if (m_autoScroll.load())
            m_scrollToBottom.store(true);
    }

    void Console::Update()
    {
        if (m_commandsOpen)
            DrawCommandsWindow();

        if (!ImGui::Begin(m_name.c_str(), &m_open))
        {
            ImGui::End();
            return;
        }

        // Options menu
        if (ImGui::BeginPopup("Options"))
        {
            bool autoScroll = m_autoScroll.load();
            if (ImGui::Checkbox("Auto-scroll", &autoScroll))
                m_autoScroll.store(autoScroll);
            ui::ItemTooltip("Keep the console scrolled to the newest log entry.");
            ImGui::EndPopup();
        }

        // Main window
        if (ImGui::Button("Options"))
            ImGui::OpenPopup("Options");
        ui::ItemTooltip("Open console display options.");

        ImGui::SameLine();
        bool clear = ImGui::Button("Clear");
        ui::ItemTooltip("Clear visible console entries and warning/error counters.");

        ImGui::SameLine();
        bool copy = ImGui::Button("Copy");
        ui::ItemTooltip("Copy visible console output to the clipboard.");

        ImGui::SameLine();
        if (ImGui::Button("Open Log"))
        {
            std::string logPath = Path::Root + "PhasmaEngine.log";
            GUIState::OpenExternalPath(logPath);
        }
        ui::ItemTooltip("Open the current engine log file externally.");

        char errorsLabel[48];
        std::snprintf(errorsLabel, sizeof(errorsLabel), "Errors (%d)##filter_errors", m_errorCount.load());
        const ImVec4 errorColor = ui::StatusColor(ui::StatusTone::Error);
        ui::SameLineIfFits(ui::ButtonWidth(errorsLabel));
        DrawFilterToggle(errorsLabel, m_showError, &errorColor, "Show or hide error messages.");

        char warnsLabel[48];
        std::snprintf(warnsLabel, sizeof(warnsLabel), "Warnings (%d)##filter_warnings", m_warnCount.load());
        const ImVec4 warnColor = ui::StatusColor(ui::StatusTone::Warning);
        ui::SameLineIfFits(ui::ButtonWidth(warnsLabel));
        DrawFilterToggle(warnsLabel, m_showWarn, &warnColor, "Show or hide warning messages.");

        ui::SameLineIfFits(ui::ButtonWidth("Info##filter_info"));
        DrawFilterToggle("Info##filter_info", m_showInfo, nullptr, "Show or hide informational messages.");

        ui::SameLineIfFits(ui::CheckboxWidth("Group"));
        ImGui::Checkbox("Group", &m_groupRepeated);
        ui::ItemTooltip("Collapse repeated identical messages with a [xN] count badge. Raw logs are preserved.");

        const float filterLabelWidth = ImGui::CalcTextSize("Filter").x + ImGui::GetStyle().ItemInnerSpacing.x;
        ui::SameLineIfFits(160.0f + filterLabelWidth);
        m_filter.Draw("Filter", -(filterLabelWidth + 4.0f));
        ui::ItemTooltip("Filter console messages by text.");

        if (clear)
            Clear();

        ImGui::Separator();

        UpdateMatches();
        const bool showSuggestions = !m_matches.empty() && (m_inputActive || m_suggestHovered);
        const float suggestionsHeight = showSuggestions ? SuggestionsHeight() : 0.0f;

        DrawLogs(copy, suggestionsHeight);
        if (showSuggestions)
            DrawSuggestions(suggestionsHeight);
        else
            m_suggestHovered = false;

        DrawInput();
        ImGui::End();
    }

    void Console::DrawLogs(bool copy, float reservedHeight)
    {
        PendingAction pendingAction;

        {
            // Held only while drawing: Lua or recovery actions may log through AddLog, which takes this lock too.
            std::lock_guard<std::mutex> lock(m_mutex);

            const bool allSeverities = m_showInfo && m_showWarn && m_showError;
            const bool useFastClippedPath = !m_groupRepeated && !m_filter.IsActive() && allSeverities;

            // Keep the same entries in view after TrimLogs removed lines above them
            if (m_trimmedHeight > 0.0f && useFastClippedPath)
                ImGui::SetNextWindowScroll(ImVec2(-1.0f, std::max(0.0f, m_scrollY - m_trimmedHeight)));
            m_trimmedHeight = 0.0f;

            const float inputHeight = ImGui::GetFrameHeightWithSpacing() + reservedHeight;
            ImGui::BeginChild("scrolling", ImVec2(0, -inputHeight), false, 0);

            if (copy)
                ImGui::LogToClipboard();

            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));

            auto passesSeverity = [&](LogType type) -> bool
            {
                switch (type)
                {
                case LogType::Error:
                    return m_showError;
                case LogType::Warn:
                    return m_showWarn;
                case LogType::Info:
                default:
                    return m_showInfo;
                }
            };

            if (useFastClippedPath)
            {
                // ImGuiListClipper assumes equal heights; wrapped entries differ, so clip by measured offsets
                MeasureLogs(ImGui::CalcWrapWidthForPos(ImGui::GetCursorScreenPos(), 0.0f));

                const float viewTop = ImGui::GetScrollY() - ImGui::GetCursorPosY();
                const float viewBottom = viewTop + ImGui::GetWindowHeight();
                const auto firstIt = std::upper_bound(m_offsets.begin(), m_offsets.end(), viewTop);
                const size_t first = firstIt == m_offsets.begin() ? 0 : size_t(firstIt - m_offsets.begin()) - 1;
                const auto endIt = std::lower_bound(firstIt, m_offsets.end(), viewBottom);
                const size_t end = std::min(m_logs.size(), size_t(endIt - m_offsets.begin()));

                if (m_offsets[first] > 0.0f)
                    ImGui::Dummy(ImVec2(0.0f, m_offsets[first]));

                for (size_t i = first; i < end; i++)
                    DrawLogRow(i, m_logs[i], 1, pendingAction);

                const float tailHeight = m_offsets.back() - m_offsets[end];
                if (tailHeight > 0.0f)
                    ImGui::Dummy(ImVec2(0.0f, tailHeight));
            }
            else if (m_groupRepeated)
            {
                if (m_groupCacheRevision != m_logRevision)
                    RebuildGroupedEntries();

                for (const GroupedLogEntry &group : m_groupedEntries)
                {
                    const LogEntry &entry = m_logs[group.logIndex];
                    if (!passesSeverity(entry.type))
                        continue;

                    if (m_filter.IsActive() && !m_filter.PassFilter(entry.text.c_str()))
                        continue;

                    DrawLogRow(group.logIndex, entry, group.count, pendingAction);
                }
            }
            else
            {
                for (size_t i = 0; i < m_logs.size(); i++)
                {
                    const LogEntry &entry = m_logs[i];
                    if (!passesSeverity(entry.type))
                        continue;

                    if (m_filter.IsActive() && !m_filter.PassFilter(entry.text.c_str()))
                        continue;

                    DrawLogRow(i, entry, 1, pendingAction);
                }
            }

            ImGui::PopStyleVar();

            if (copy)
                ImGui::LogFinish();

            if (m_scrollToBottom.exchange(false) && m_autoScroll.load())
                ImGui::SetScrollHereY(1.0f);
            m_scrollY = ImGui::GetScrollY();

            ImGui::EndChild();
        }

        if (!pendingAction.id.empty() && m_gui)
        {
            const std::string result = m_gui->InvokeEditorAction(pendingAction.id, pendingAction.args);
            if (!result.empty())
            {
                const auto parsed = nlohmann::json::parse(result, nullptr, false);
                if (!parsed.is_discarded() && parsed.is_object() && parsed.contains("error"))
                {
                    const std::string err =
                        parsed["error"].is_string() ? parsed["error"].get<std::string>() : parsed["error"].dump();
                    PE_WARN("[Console] Action '%s' failed: %s", pendingAction.id.c_str(), err.c_str());
                }
            }
        }
    }

    int Console::InputCallback(ImGuiInputTextCallbackData *data)
    {
        auto *self = static_cast<Console *>(data->UserData);
        const int matchCount = static_cast<int>(self->m_matches.size());

        if (data->EventFlag == ImGuiInputTextFlags_CallbackCompletion)
        {
            if (matchCount == 0)
                return 0;

            const int pick = self->m_matches[std::max(0, self->m_matchSel)];
            const std::string line = CompleteLine(data->Buf, self->m_functions[pick]);
            data->DeleteChars(0, data->BufTextLen);
            data->InsertChars(0, line.c_str());
            return 0;
        }

        // Up/Down walk the suggestion list while it is open, the history otherwise
        if (matchCount > 0)
        {
            if (data->EventKey == ImGuiKey_UpArrow)
                self->m_matchSel = self->m_matchSel <= 0 ? matchCount - 1 : self->m_matchSel - 1;
            else
                self->m_matchSel = (self->m_matchSel + 1) % matchCount;

            self->m_scrollToMatch = true;
            return 0;
        }

        if (self->m_history.empty())
            return 0;

        const int count = static_cast<int>(self->m_history.size());
        const int prev = self->m_historyPos;
        if (data->EventKey == ImGuiKey_UpArrow)
            self->m_historyPos = self->m_historyPos < 0 ? count - 1 : std::max(0, self->m_historyPos - 1);
        else if (data->EventKey == ImGuiKey_DownArrow && self->m_historyPos >= 0)
            self->m_historyPos = self->m_historyPos + 1 < count ? self->m_historyPos + 1 : -1;

        if (prev == self->m_historyPos)
            return 0;

        const char *line = self->m_historyPos >= 0 ? self->m_history[self->m_historyPos].c_str() : "";
        data->DeleteChars(0, data->BufTextLen);
        data->InsertChars(0, line);
        return 0;
    }

    void Console::DrawInput()
    {
        if (m_refocusInput)
        {
            ImGui::SetKeyboardFocusHere();
            m_refocusInput = false;
        }

        const ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue |
                                          ImGuiInputTextFlags_EscapeClearsAll |
                                          ImGuiInputTextFlags_CallbackHistory |
                                          ImGuiInputTextFlags_CallbackCompletion;
        ImGui::SetNextItemWidth(-FLT_MIN);
        const bool submitted = ImGui::InputTextWithHint("##lua",
                                                        "Lua  (Tab completes, /commands lists all, =expr prints a value)",
                                                        m_input,
                                                        sizeof(m_input),
                                                        flags,
                                                        &Console::InputCallback,
                                                        this);

        if (ImGui::IsItemActivated())
        {
            auto *scripts = GetGlobalSystem<ScriptSystem>();
            m_functions = scripts ? scripts->ListLuaFunctions() : std::vector<std::string>{};
            m_functions.insert(m_functions.begin(), kCommandsCmd);
            m_matchedText.clear(); // re-match against the fresh list
        }

        m_inputActive = ImGui::IsItemActive();

        // Enter on a highlighted suggestion completes it instead of running the line
        if (submitted && m_matchSel >= 0 && m_matchSel < static_cast<int>(m_matches.size()))
        {
            const std::string line = CompleteLine(m_input, m_functions[m_matches[m_matchSel]]);
            std::snprintf(m_input, sizeof(m_input), "%s", line.c_str());
            m_refocusInput = true;
        }
        else if (submitted)
        {
            ExecuteInput(m_input);
            m_input[0] = 0;
            m_refocusInput = true;
        }

        ui::ItemTooltip("Run Lua in the editor's script state, e.g. =scene.get_node_count() or pe_log(\"hi\").");
    }

    void Console::UpdateMatches()
    {
        if (m_matchedText == m_input)
            return;

        m_matchedText = m_input;
        m_matches.clear();
        m_matchSel = -1;

        // A line recalled from history is left alone so Up/Down keep walking the history
        const bool recalled = m_historyPos >= 0 && m_history[m_historyPos] == m_matchedText;
        if (!recalled)
            m_historyPos = -1;

        const size_t start = TokenStart(m_input, m_matchedText.size());
        const std::string_view token = std::string_view(m_matchedText).substr(start);
        if (recalled || token.empty())
            return;

        std::vector<int> contains;
        for (int i = 0; i < static_cast<int>(m_functions.size()); i++)
        {
            const std::string &name = m_functions[i];
            const bool slashName = name[0] == '/';
            if (slashName != (token[0] == '/'))
                continue;

            const size_t pos = FindInsensitive(name, token);
            if (pos == std::string::npos)
                continue;

            if (pos == 0)
                m_matches.push_back(i);
            else
                contains.push_back(i);
        }
        m_matches.insert(m_matches.end(), contains.begin(), contains.end());

        // Nothing left to complete once the word is the only, exact match
        const bool exact = m_matches.size() == 1 && m_functions[m_matches[0]].size() == token.size();
        if (exact)
            m_matches.clear();
    }

    float Console::SuggestionsHeight() const
    {
        const int rows = std::min(static_cast<int>(m_matches.size()), kMaxSuggestionRows);
        return rows * ImGui::GetTextLineHeightWithSpacing() +
               ImGui::GetStyle().WindowPadding.y * 2.0f +
               ImGui::GetStyle().ItemSpacing.y;
    }

    void Console::DrawSuggestions(float height)
    {
        ImGui::BeginChild("##lua_suggest", ImVec2(0, height - ImGui::GetStyle().ItemSpacing.y), true);
        m_suggestHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);

        for (int i = 0; i < static_cast<int>(m_matches.size()); i++)
        {
            const bool selected = i == m_matchSel;
            ImGui::PushID(i);

            // Clicking moves focus off the input, so its buffer can be written directly here
            if (ImGui::Selectable(m_functions[m_matches[i]].c_str(), selected))
            {
                const std::string line = CompleteLine(m_input, m_functions[m_matches[i]]);
                std::snprintf(m_input, sizeof(m_input), "%s", line.c_str());
                m_refocusInput = true;
            }

            if (selected && m_scrollToMatch)
                ImGui::SetScrollHereY();

            ImGui::PopID();
        }

        m_scrollToMatch = false;
        ImGui::EndChild();
    }

    void Console::ListCommands(const std::string &filter)
    {
        auto *scripts = GetGlobalSystem<ScriptSystem>();
        if (!scripts)
        {
            AddLog(LogType::Error, "ScriptSystem not available");
            return;
        }

        m_commandList = scripts->ListLuaFunctions();
        std::snprintf(m_commandsFilter, sizeof(m_commandsFilter), "%s", filter.c_str());
        m_commandsOpen = true;
        ImGui::SetWindowFocus("Lua Commands");
    }

    void Console::DrawCommandsWindow()
    {
        ImGui::SetNextWindowSize(ImVec2(420.0f, 480.0f), ImGuiCond_FirstUseEver);
        if (!ImGui::Begin("Lua Commands", &m_commandsOpen))
        {
            ImGui::End();
            return;
        }

        if (ImGui::Button("Refresh"))
        {
            if (auto *scripts = GetGlobalSystem<ScriptSystem>())
                m_commandList = scripts->ListLuaFunctions();
        }
        ui::ItemTooltip("Re-read the functions from the script state.");

        ImGui::SameLine();
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##commands_filter", "Filter", m_commandsFilter, sizeof(m_commandsFilter));

        ImGui::Separator();
        ImGui::BeginChild("##commands_list");

        // Clicking a name puts it in the console's Lua line, replacing the word being typed there
        for (int i = 0; i < static_cast<int>(m_commandList.size()); i++)
        {
            const std::string &name = m_commandList[i];
            const bool filtered = m_commandsFilter[0] != 0 &&
                                  FindInsensitive(name, m_commandsFilter) == std::string::npos;
            if (filtered)
                continue;

            ImGui::PushID(i);
            if (ImGui::Selectable(name.c_str()))
            {
                const std::string line = CompleteLine(m_input, name);
                std::snprintf(m_input, sizeof(m_input), "%s", line.c_str());
                m_open = true;
                m_refocusInput = true;
                ImGui::SetWindowFocus(m_name.c_str());
            }
            ImGui::PopID();
        }

        ImGui::EndChild();
        ImGui::End();
    }

    void Console::ExecuteInput(std::string code)
    {
        const size_t first = code.find_first_not_of(" \t");
        if (first == std::string::npos)
            return;
        code = code.substr(first);

        m_history.erase(std::remove(m_history.begin(), m_history.end(), code), m_history.end());
        m_history.push_back(code);
        m_historyPos = -1;
        AddLog(LogType::Info, "> %s", code.c_str());

        if (code[0] == '/')
        {
            const size_t len = std::strlen(kCommandsCmd);
            const bool isCommands = code.compare(0, len, kCommandsCmd) == 0 &&
                                    (code.size() == len || code[len] == ' ');
            if (!isCommands)
            {
                AddLog(LogType::Warn, "Unknown command - try /commands");
                return;
            }

            const size_t arg = code.find_first_not_of(' ', len);
            ListCommands(arg == std::string::npos ? "" : code.substr(arg));
            return;
        }

        // "=expr" is the classic Lua REPL shorthand for "return expr"
        if (code[0] == '=')
            code = "return " + code.substr(1);

        auto *scripts = GetGlobalSystem<ScriptSystem>();
        if (!scripts)
        {
            AddLog(LogType::Error, "ScriptSystem not available");
            return;
        }

        const std::string result = scripts->ExecuteLua(code);
        if (result.empty())
            return;

        const bool failed = result.rfind("error:", 0) == 0;
        AddLog(failed ? LogType::Error : LogType::Info, "%s", result.c_str());
    }
} // namespace pe
