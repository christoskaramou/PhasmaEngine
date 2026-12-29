#pragma once

#include "GUI/Widget.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace pe
{
    class Camera;
    class Scene;
    class SelectionManager;
    struct NodeId;

    class AskPhasma : public Widget
    {
    public:
        AskPhasma();
        void Update() override;
        void Open();
        std::string HandleAction(const std::string &action, const std::string &argsJson);

    private:
        enum class ActionKind
        {
            None,
            FrameCamera,
            AddStarterLight,
            NormalizeExposure,
            OptimizePerformance,
            ResetTransform,
        };

        struct PreviewChange
        {
            std::string target;
            std::string field;
            std::string oldValue;
            std::string newValue;
        };

        struct NavLink
        {
            std::string label;
            std::string actionId;
            std::string argsJson;
        };

        struct MissingAssetRef
        {
            std::string owner;
            std::string kind;
            std::string path;
        };

        struct PendingPreview
        {
            ActionKind kind = ActionKind::None;
            std::string title;
            std::string summary;
            std::vector<PreviewChange> changes;

            // Planned typed edits
            std::array<float, 3> plannedCameraPos{};
            std::array<float, 3> plannedCameraEuler{};
            float plannedCameraOrthoSize = 0.0f;
            bool plannedCameraOrtho = false;

            int plannedSsaoQuality = 0;
            int plannedSsrQuality = 0;
            int plannedAtmosphereQuality = 0;
            int plannedCloudsQuality = 0;
            int plannedShaftsQuality = 0;
            int plannedBloomQuality = 0;
            int plannedDofQuality = 0;
            int plannedMotionBlurQuality = 0;
            int plannedVsmQuality = 0;
            uint32_t plannedShadowMapSize = 1024u;

            // Revalidation snapshot
            const Scene *expectedScene = nullptr;
            uint32_t expectedGeneration = 0;
            NodeId *expectedNode = nullptr;
            uint32_t expectedNodeRevision = 0;
            bool requiresSelection = false;
            const Camera *expectedCamera = nullptr;
            std::array<float, 3> expectedCameraPosition{};
            std::array<float, 3> expectedCameraEuler{};
            bool expectedCameraOrtho = false;
            float expectedCameraOrthoSize = 0.0f;
            std::array<float, 16> expectedTargetWorldMatrix{};
            size_t expectedDirLightCount = 0;
            float expectedExposureEv = 0.0f;
            bool expectedAutoExposure = false;
            std::array<float, 16> expectedLocalMatrix{};

            int expectedSsaoQuality = 0;
            int expectedSsrQuality = 0;
            int expectedAtmosphereQuality = 0;
            int expectedCloudsQuality = 0;
            int expectedShaftsQuality = 0;
            int expectedBloomQuality = 0;
            int expectedDofQuality = 0;
            int expectedMotionBlurQuality = 0;
            int expectedVsmQuality = 0;
            uint32_t expectedShadowMapSize = 0;
        };

        struct PromptResult
        {
            std::string kind; // "answer", "preview", or "rejected"
            std::string title;
            std::string text;
            std::vector<NavLink> links;
        };

        void RefreshAssetAuditIfNeeded(const Scene *scene, bool force = false);

        void DrawDiagnosticsTab(Scene *scene);
        void DrawSelectionSection(Scene *scene);
        void DrawLightingSection(Scene *scene);
        void DrawRendererReportSection();
        void DrawPerformanceSection(Scene *scene);
        void DrawConsoleAndAssetsSection(Scene *scene);

        void DrawAskTab(Scene *scene);
        void DrawPreviewCard(Scene *scene);

        PromptResult ProcessPrompt(const std::string &prompt);
        PromptResult BuildSelectionAnswer(Scene *scene);
        PromptResult BuildLightingAnswer(Scene *scene);
        PromptResult BuildPerformanceAnswer(Scene *scene);
        PromptResult BuildRendererAnswer();
        PromptResult BuildErrorsAnswer(Scene *scene);
        PromptResult BuildPreview(ActionKind kind);

        bool RevalidatePreview(Scene &scene, const SelectionManager &selection, std::string &outReason) const;
        bool ApplyPreview(std::string &outReason, std::string &outLabel);
        void CancelPreview();

        std::string BuildDiagnosticsJson(Scene *scene);
        void InvokeNavLink(const NavLink &link);
        void OpenPreviewInAskTab(ActionKind kind);

        char m_promptBuf[512] = {};
        bool m_focusWindow = false;
        bool m_selectAskTab = false;

        PromptResult m_lastResponse{};
        bool m_hasPreview = false;
        PendingPreview m_preview{};

        std::string m_statusMessage;
        bool m_statusIsWarning = false;
        std::string m_lastAppliedLabel;

        // Cached asset audit so filesystem existence checks never run per frame
        const Scene *m_auditScene = nullptr;
        uint32_t m_auditGeneration = 0;
        uint32_t m_auditNodeCount = 0;
        uint32_t m_auditScriptGeneration = 0;
        std::string m_auditSkyboxPath;
        std::string m_auditColorGradingLut;
        std::string m_auditColorGradingMask;
        bool m_auditDirty = true;
        std::chrono::steady_clock::time_point m_auditTime{};
        std::vector<MissingAssetRef> m_missingAssets;
        std::unordered_set<const NodeId *> m_nodesWithMissingScript;
    };
} // namespace pe
