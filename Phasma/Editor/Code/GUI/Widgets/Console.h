#pragma once
#include "GUI/Widget.h"
#include "imgui/imgui.h"

#include <array>
#include <atomic>
#include <deque>
#include <string_view>
#include <unordered_map>

namespace pe
{
    struct LogEntry
    {
        std::string text;
        LogType type;
    };

    class Console : public Widget
    {
    public:
        Console() : Widget("Console")
        {
            Clear();
        }

        void Update() override;
        void Clear();
        void AddLog(LogType type, const char *fmt, ...) IM_FMTARGS(3);

        std::vector<LogEntry> GetLogs() const
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return {m_logs.begin(), m_logs.end()};
        }

        // Newest first: the latest errors, or the latest warnings when there are no errors.
        std::vector<LogEntry> GetRecentIssues(size_t maxCount) const;

        int GetWarnCount() const { return m_warnCount.load(); }
        int GetErrorCount() const { return m_errorCount.load(); }
        void FocusWithFilter(const char *filter)
        {
            m_open = true;
            m_scrollToBottom.store(true);
            m_showInfo = true;
            m_showWarn = true;
            m_showError = true;
            std::snprintf(m_filter.InputBuf, IM_ARRAYSIZE(m_filter.InputBuf), "%s", filter ? filter : "");
            m_filter.Build();
            ImGui::SetWindowFocus(m_name.c_str());
        }

    private:
        // One drawn row: a log line that passes the filters, or the first of its identical lines when grouping.
        struct LogRow
        {
            size_t logIndex = 0;
            int count = 1;
            float height = -1.0f; // negative until measured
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

        void TrimLogs();
        void ResetRows();
        bool PassesFilters(const LogEntry &entry) const;
        void SyncRows();
        void MeasureRows(float wrapWidth);
        void DrawLogs(bool copy, float reservedHeight);
        void DrawInput();
        void ExecuteInput(std::string code);
        void ListCommands(const std::string &filter);
        void DrawCommandsWindow();
        void UpdateMatches();
        float SuggestionsHeight() const;
        void DrawSuggestions(float height);
        static int InputCallback(ImGuiInputTextCallbackData *data);

        // Lua prompt: runs on the main thread through ScriptSystem::ExecuteLua, the same path as the MCP lua tool.
        char m_input[1024] = {};
        std::vector<std::string> m_history;
        int m_historyPos = -1; // -1 = editing a new line
        bool m_refocusInput = false;

        // Suggestions for the word being typed; m_functions is refreshed each time the input gains focus.
        std::vector<std::string> m_functions;
        std::vector<int> m_matches; // indices into m_functions, prefix matches first
        std::string m_matchedText;
        int m_matchSel = -1;
        bool m_scrollToMatch = false;
        bool m_inputActive = false;
        bool m_suggestHovered = false;

        // "/commands" window: its own window so MCP log traffic can't scroll the list away
        bool m_commandsOpen = false;
        char m_commandsFilter[128] = {};
        std::vector<std::string> m_commandList;

        // A deque: the m_groupRows keys view the texts, which must not move on push_back
        std::deque<LogEntry> m_logs;

        // The rows to draw, in log order, and what they were built with
        std::vector<LogRow> m_rows;
        std::unordered_map<GroupKey, size_t, GroupKeyHash> m_groupRows; // row of each distinct line, while grouping
        size_t m_syncedLogs = 0;                                        // leading m_logs already in m_rows
        std::string m_rowsFilter;
        std::array<bool, 4> m_rowsToggles{}; // severities and grouping

        // m_offsets[i] = top of m_rows[i] in the wrapped layout, back() = total height
        std::vector<float> m_offsets;
        float m_layoutWidth = 0.0f;
        float m_layoutFontSize = 0.0f;
        ImFont *m_layoutFont = nullptr;
        float m_scrollY = 0.0f;
        float m_trimmedHeight = 0.0f;
        mutable std::mutex m_mutex; // AddLog runs on whichever thread logs
        ImGuiTextFilter m_filter;
        std::atomic<bool> m_autoScroll{true};
        std::atomic<bool> m_scrollToBottom{false};
        bool m_showInfo = true;
        bool m_showWarn = true;
        bool m_showError = true;
        bool m_groupRepeated = true;
        std::atomic<int> m_warnCount{0};
        std::atomic<int> m_errorCount{0};
    };
} // namespace pe
