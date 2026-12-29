#pragma once

#include "GUI/Widget.h"
#include "Project/ProjectSelection.h"
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pe
{
    class BuildGameDialog : public Widget
    {
    public:
        BuildGameDialog();
        ~BuildGameDialog() override;

        void Open();
        bool OpenAndConfigure(const std::string &outputDir, bool startBuild);
        void Update() override;
        bool IsBuilding() const { return m_building.load(); }
        const std::vector<std::string> &GetBlockingErrors() const { return m_validation.blockingErrors; }

    private:
        enum class Target : int
        {
            Desktop = 0,
            Web = 1
        };

        enum class BuildState : int
        {
            Idle = 0,
            Running = 1,
            Succeeded = 2,
            Failed = 3,
            Cancelled = 4
        };

        struct ValidationReport
        {
            bool checked = false;
            ProjectSelection projectSelection{};
            bool hasValidManifest = false;
            std::filesystem::path startupScenePath;
            bool startupSceneExists = false;
            std::filesystem::path exporterPath;
            std::filesystem::path playerPath;
            std::filesystem::path corePath;
            std::filesystem::path runtimeAssetsPath;
            bool webScriptAvailable = false;
            std::filesystem::path webScriptPath;
            bool destinationWritable = false;
            bool destinationExists = false;
            bool destinationReplaceable = false;
            size_t existingFileCount = 0;
            bool existingFileCountCapped = false;
            std::vector<std::string> blockingErrors;
            std::vector<std::string> warnings;
        };

        void ResetDefaultDestination();
        void RefreshValidation(bool recheckTools = false);
        void StartBuild();
        void CancelBuild();
        void JoinBuildThread();
        void RunBuildWorker(std::filesystem::path projectRoot,
                            std::filesystem::path destination,
                            std::filesystem::path exporterExe,
                            std::filesystem::path webScriptPath,
                            Target target);
        void AppendLogText(const std::string &text);
        void DrawWebFallback();
        void DrawValidationSummary();
        void DrawBuildProgressAndResult();

        Target m_target = Target::Desktop;
        char m_destinationBuf[1024]{};
        bool m_focusWindow = false;
        bool m_destinationInitialized = false;
        bool m_autoScrollLog = true;
        bool m_emscriptenChecked = false;
        bool m_emscriptenAvailable = false;
        ValidationReport m_validation{};

        std::atomic<bool> m_building{false};
        std::atomic<bool> m_cancelRequested{false};
        std::atomic<bool> m_validationDirty{false};
        mutable std::mutex m_stateMutex;
        BuildState m_buildState = BuildState::Idle;
        std::string m_statusMessage;
        std::string m_buildLog;
        uint64_t m_logRevision = 0;
        std::string m_cachedUiLog;
        uint64_t m_cachedUiLogRevision = 0;
        std::filesystem::path m_lastBuiltOutput;
        Target m_lastBuiltTarget = Target::Desktop;
        std::thread m_buildThread;
    };
} // namespace pe
