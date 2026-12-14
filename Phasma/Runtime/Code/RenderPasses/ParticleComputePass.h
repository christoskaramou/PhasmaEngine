#pragma once

#include "API/Pipeline.h"
#include <optional>

namespace pe
{
    class CommandBuffer;
    class ParticleManager;
    class Scene;
    class Buffer;

    class ParticleComputePass : public IRenderPassComponent
    {
    public:
        void Init() override;
        void UpdatePassInfo() override;
        void CreateUniforms(CommandBuffer *cmd) override;
        void UpdateDescriptorSets() override;
        void Update() override;
        void DeclareInputs(RGBuilder &builder) override;
        void ExecutePass(CommandBuffer *cmd) override;
        void Resize(uint32_t width, uint32_t height) override;
        void Destroy() override;

        void SetScene(Scene *scene) { m_scene = scene; }

        std::vector<PassInfo *> GetPassInfos() noexcept override
        {
            if (m_schedule)
                return {m_passInfo.get(), &m_compact, &*m_schedule, &*m_indirect};

            return {m_passInfo.get(), &m_compact};
        }

    private:
        struct SimulationConstants
        {
            uint32_t firstParticle;
            float deltaTime;
            uint32_t endParticle;
            float totalTime;
            uint32_t emitterCount;
            uint32_t blockBase;
        };

        void UpdateSimulationShaders();
        bool PrepareSchedule(ParticleManager &pm, uint32_t frame);
        void DispatchSimulationRanges(CommandBuffer *cmd, const ParticleManager &pm, SimulationConstants pc);
        void Simulate(CommandBuffer *cmd, ParticleManager &pm, uint32_t frame, SimulationConstants pc, bool indirect);
        void Compact(CommandBuffer *cmd, ParticleManager &pm, uint32_t frame, bool indirect);

        std::optional<PassInfo> m_schedule;
        std::optional<PassInfo> m_indirect;
        std::optional<size_t> m_failedSchedule;

        PassInfo m_compact;
        bool m_compactDisabled = false;

        Scene *m_scene = nullptr;
        uint32_t m_lastBufferVersion = 0;
    };
} // namespace pe
