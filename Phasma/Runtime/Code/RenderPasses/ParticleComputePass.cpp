#include "ParticleComputePass.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Descriptor.h"
#include "API/Pipeline.h"
#include "API/RHI.h"
#include "API/RenderGraph.h"
#include "API/Shader.h"
#include "Particles/ParticleManager.h"
#include "Project/ProjectSelection.h"
#include "Render/RenderPassShaderReload.h"
#include "Render/SceneRenderTargets.h"
#include "Scene/Scene.h"
#include "Scene/SceneAccess.h"

namespace pe
{
    void ParticleComputePass::Init()
    {
    }

    void ParticleComputePass::UpdatePassInfo()
    {
        m_passInfo->name = "ParticleCompute_pipeline";
        m_passInfo->pCompShader = Shader::Create({.sourcePath = Path::RuntimeAssets + "Shaders/Particle/ParticleCS.hlsl", .entryPoint = "mainCS", .stage = PE_SHADER_STAGE_COMPUTE, .defines = std::vector<Define>{}});
        m_passInfo->Update();

        m_compactDisabled = false;
        m_compact.name = "ParticleCompact_pipeline";
        Shader *previous = m_compact.pCompShader;
        try
        {
            m_compact.pCompShader = Shader::Create({
                .sourcePath = Path::RuntimeAssets + "Shaders/Particle/ParticleCompactCS.hlsl",
                .entryPoint = "mainCS",
                .stage = PE_SHADER_STAGE_COMPUTE,
                .defines = std::vector<Define>{},
            });
            if (m_compact.pCompShader)
                m_compact.Update();
        }
        catch (const std::exception &error)
        {
            if (previous)
                throw; // RenderPassShaderReload restores the previous shader and descriptors together.

            Shader::Destroy(m_compact.pCompShader);

            PE_WARN("Particle compaction unavailable: %s", error.what());
        }

        // Browser and Android players cannot compile a variant when a sparse emitter first appears.
#if !defined(PE_WEB)
        static const bool bake = (SceneUsesWebProfile() && ReadRuntimeBakeWebShaders()) || ReadRuntimeBakeAndroidShaders();
        if (bake && !m_schedule)
        {
            m_schedule.emplace();
            m_indirect.emplace();
        }
#endif
        if (m_schedule)
            UpdateSimulationShaders();
    }

    void ParticleComputePass::UpdateSimulationShaders()
    {
        auto load = [](PassInfo &pass, const char *name)
        {
            pass.name = name;
            pass.pCompShader = Shader::Create({
                .sourcePath = Path::RuntimeAssets + "Shaders/Particle/" + name + ".hlsl",
                .entryPoint = "mainCS",
                .stage = PE_SHADER_STAGE_COMPUTE,
                .defines = std::vector<Define>{},
            });
            if (!pass.pCompShader)
                throw std::runtime_error("Missing particle simulation shader");

            pass.Update();
        };

        load(*m_schedule, "ParticleScheduleCS");
        load(*m_indirect, "ParticleSimIndirectCS");
    }

    bool ParticleComputePass::PrepareSchedule(ParticleManager &pm, uint32_t frame)
    {
        if (!m_compact.pCompShader || m_compactDisabled)
            return false;

        if (m_failedSchedule == ShaderReloadRevision())
            return false;

        const bool initializing = !m_schedule;
        try
        {
            if (initializing)
            {
                m_schedule.emplace();
                m_indirect.emplace();
                UpdateSimulationShaders();
            }

            if (!pm.PrepareDrawBuffers(frame))
                return false;

            for (PassInfo *pass : {&*m_schedule, &*m_indirect})
            {
                const auto &sets = pass->GetDescriptors(frame);
                if (sets.empty() || !sets[0])
                    return false;

                sets[0]->SetBuffer(0, pm.GetParticleBuffer());
                sets[0]->SetBuffer(1, pm.GetEmitterBuffer(frame));
                sets[0]->SetBuffer(2, pm.GetDrawableIndices(frame));
                if (pass == &*m_schedule)
                    sets[0]->SetBuffer(3, pm.GetParticleDrawArgs(frame));

                sets[0]->Update();
            }

            return true;
        }
        catch (const std::exception &error)
        {
            if (initializing)
            {
                m_schedule.reset();
                m_indirect.reset();
            }

            PE_WARN("Indirect particle simulation unavailable: %s", error.what());
            m_failedSchedule = ShaderReloadRevision();
            return false;
        }
    }

    void ParticleComputePass::CreateUniforms(CommandBuffer *cmd)
    {
        UpdateDescriptorSets();
    }

    void ParticleComputePass::UpdateDescriptorSets()
    {
        Scene *scene = GetActiveScene();
        auto *pm = scene ? scene->GetParticleManager() : nullptr;
        if (!pm)
            return;

        Buffer *particleBuffer = pm->GetParticleBuffer();
        if (!particleBuffer)
            return;

        for (uint32_t i = 0; i < RHII.GetFrameSlotCount(); i++)
        {
            auto &descriptors = m_passInfo->GetDescriptors(i);
            if (!descriptors.empty() && descriptors[0])
            {
                descriptors[0]->SetBuffer(0, particleBuffer);
                if (Buffer *emitterBuffer = pm->GetEmitterBuffer(i))
                    descriptors[0]->SetBuffer(1, emitterBuffer);
                descriptors[0]->Update();
            }
        }
    }

    void ParticleComputePass::Update()
    {
        if (m_scene && m_scene->GetParticleManager())
        {
            if (m_scene->GetParticleManager()->GetBufferVersion() > m_lastBufferVersion)
            {
                UpdateDescriptorSets();
                m_lastBufferVersion = m_scene->GetParticleManager()->GetBufferVersion();
            }
        }
    }

    void ParticleComputePass::DeclareInputs(RGBuilder &builder)
    {
        if (Scene *scene = GetActiveScene(); scene && scene->GetParticleManager())
        {
            auto *pm = scene->GetParticleManager();
            builder.WriteBuffer(pm->GetParticleBuffer());
            if (pm->m_drawBuffers.empty())
                return;

            const uint32_t frame = RHII.GetFrameIndex();
            builder.WriteBuffer(pm->GetDrawableIndices(frame));
            builder.WriteBuffer(pm->GetParticleDrawArgs(frame));
        }
    }

    void ParticleComputePass::ExecutePass(CommandBuffer *cmd)
    {
        Scene *scene = GetActiveScene();
        auto *pm = scene ? scene->GetParticleManager() : nullptr;
        if (!pm)
            return;

        pm->ResetSimulationRanges();
#if !defined(PE_WEB)
        if (!pm->m_drawBuffers.empty())
            pm->CollectDrawableCount(RHII.GetFrameIndex());
#endif
        if (!cmd || !pm->GetEmitterCount())
            return;

        Buffer *particleBuffer = pm->GetParticleBuffer();
        if (!particleBuffer)
            return;

        const uint32_t frame = RHII.GetFrameIndex();
        Buffer *emitterBuffer = pm->PrepareEmitterBufferForFrame(frame);
        if (!emitterBuffer)
            return;

        SimulationConstants pc{};
        pc.deltaTime = static_cast<float>(FrameTimer::Instance().GetDelta()) * Settings::Get<SceneSettings>().time_scale;
        pc.emitterCount = pm->GetEmitterCount();
        PE_PROFILE_COUNTER("Particles.Count", pm->GetParticleCount());
        PE_PROFILE_COUNTER("Particles.Capacity", pm->GetParticleCapacity());
        PE_PROFILE_COUNTER("Particles.Emitters", pc.emitterCount);

        static float accumTime = 0.0f;
        accumTime += pc.deltaTime;
        pc.totalTime = accumTime;

        // Zero-count emitters still advanced the random stream before range culling.
        if (!pm->GetParticleCount())
            return;

        auto &descriptors = m_passInfo->GetDescriptors(frame);
        if (descriptors.empty() || !descriptors[0])
            return;

        pm->PrepareSimulation(cmd, pc.deltaTime);
        if (pm->GetSimulationRanges().empty())
            return;

        const bool indirect = pm->m_sparseSimulation && PrepareSchedule(*pm, frame);
        if (!indirect)
        {
            descriptors[0]->SetBuffer(0, particleBuffer);
            descriptors[0]->SetBuffer(1, emitterBuffer);
            descriptors[0]->Update();
        }

        cmd->BeginDebugRegion("ParticleComputePass");
        Simulate(cmd, *pm, frame, pc, indirect);
        cmd->EndDebugRegion();

        if (m_compact.pCompShader && !m_compactDisabled)
            Compact(cmd, *pm, frame, indirect);
    }

    void ParticleComputePass::DispatchSimulationRanges(CommandBuffer *cmd, const ParticleManager &pm,
                                                       SimulationConstants pc)
    {
        constexpr uint32_t maxBatch = 65535u * 256u;
        for (const auto &range : pm.GetSimulationRanges())
        {
            pc.firstParticle = range.first;
            const uint32_t end = range.first + range.count;
            while (pc.firstParticle < end)
            {
                const uint32_t count = std::min(maxBatch, end - pc.firstParticle);
                pc.endParticle = pc.firstParticle + count;
                cmd->SetConstants(pc);
                cmd->PushConstants();
                const uint32_t blocks = (count + 255u) / 256u;
                cmd->Dispatch(blocks, 1, 1);
                pc.blockBase += blocks;
                pc.firstParticle = pc.endParticle;
            }
        }
    }

    void ParticleComputePass::Simulate(CommandBuffer *cmd, ParticleManager &pm, uint32_t frame,
                                       SimulationConstants pc, bool indirect)
    {
        BufferBarrierInfo barrier{};
        barrier.stageMask = PE_STAGE_COMPUTE_SHADER;
        barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE;
        barrier.size = PE_WHOLE_SIZE;
        barrier.buffer = pm.GetParticleBuffer();
        cmd->BufferBarrier(barrier);

        cmd->BindPipeline(indirect ? *m_schedule : *m_passInfo);
        if (indirect)
        {
            barrier.buffer = pm.GetDrawableIndices(frame);
            cmd->BufferBarrier(barrier);
            barrier.buffer = pm.GetParticleDrawArgs(frame);
            cmd->BufferBarrier(barrier);

            // A zero end resets both counters before any range appends.
            cmd->SetConstants(pc);
            cmd->PushConstants();
            cmd->Dispatch(1, 1, 1);
            cmd->BufferBarrier(barrier);
            barrier.buffer = pm.GetDrawableIndices(frame);
            cmd->BufferBarrier(barrier);
        }

        DispatchSimulationRanges(cmd, pm, pc);
        if (!indirect)
            return;

        barrier.buffer = pm.GetParticleBuffer();
        cmd->BufferBarrier(barrier);
        barrier.buffer = pm.GetDrawableIndices(frame);
        barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
        cmd->BufferBarrier(barrier);
        barrier.buffer = pm.GetParticleDrawArgs(frame);
        barrier.stageMask = PE_STAGE_DRAW_INDIRECT;
        barrier.accessMask = PE_ACCESS_INDIRECT_COMMAND_READ;
        cmd->BufferBarrier(barrier);

        cmd->BeginDebugRegion("ParticleSimIndirect");
        cmd->BindPipeline(*m_indirect);
        cmd->SetConstants(pc);
        cmd->PushConstants();
        cmd->DispatchIndirect(barrier.buffer, 0);
        cmd->EndDebugRegion();
    }

    namespace
    {
        struct CompactConstants
        {
            uint32_t mode;
            uint32_t first;
            uint32_t count;
            uint32_t blockBase;
            uint32_t emitterCount;
        };

        uint32_t DispatchRanges(CommandBuffer *cmd, const ParticleManager &pm, uint32_t mode)
        {
            CompactConstants pc{mode, 0, 0, 0, pm.GetEmitterCount()};
            for (const auto &range : pm.GetSimulationRanges())
            {
                pc.first = range.first;
                const uint32_t end = range.first + range.count;
                while (pc.first < end)
                {
                    pc.count = std::min(65535u * 256u, end - pc.first);
                    const uint32_t blocks = (pc.count + 255u) / 256u;
                    cmd->SetConstants(pc);
                    cmd->PushConstants();
                    cmd->Dispatch(blocks, 1, 1);
                    pc.blockBase += blocks;
                    pc.first += pc.count;
                }
            }

            return pc.blockBase;
        }
    } // namespace

    void ParticleComputePass::Compact(CommandBuffer *cmd, ParticleManager &pm, uint32_t frame, bool indirect)
    {
        const auto &sets = m_compact.GetDescriptors(frame);
        if (sets.empty() || !sets[0])
            return;

        try
        {
            if (!indirect && !pm.PrepareDrawBuffers(frame))
                return;

            sets[0]->SetBuffer(0, pm.GetParticleBuffer());
            sets[0]->SetBuffer(1, pm.GetDrawableIndices(frame));
            sets[0]->SetBuffer(2, pm.GetParticleDrawArgs(frame));
            sets[0]->Update();
        }
        catch (const std::exception &error)
        {
            PE_WARN("Particle draw buffers unavailable: %s", error.what());
            m_compactDisabled = true;
            return;
        }

        cmd->BeginDebugRegion("ParticleCompact");
        BufferBarrierInfo barrier{};
        barrier.size = PE_WHOLE_SIZE;
        barrier.buffer = pm.GetParticleBuffer();
        barrier.stageMask = PE_STAGE_COMPUTE_SHADER | PE_STAGE_VERTEX_SHADER;
        barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ;
        cmd->BufferBarrier(barrier);

        barrier.stageMask = PE_STAGE_COMPUTE_SHADER;
        barrier.accessMask = PE_ACCESS_SHADER_STORAGE_READ | PE_ACCESS_SHADER_STORAGE_WRITE;
        barrier.buffer = pm.GetDrawableIndices(frame);
        cmd->BufferBarrier(barrier);
        barrier.buffer = pm.GetParticleDrawArgs(frame);
        cmd->BufferBarrier(barrier);

        cmd->BindPipeline(m_compact);
        // Mode 3 consumes the schedule's per-block occupancy before replacing it with draw counts.
        const uint32_t blocks = DispatchRanges(cmd, pm, indirect ? 3u : 0u);
        cmd->BufferBarrier(barrier);
        CompactConstants scan{1, indirect ? 1u : 0u, blocks, 0, pm.GetEmitterCount()};
        cmd->SetConstants(scan);
        cmd->PushConstants();
        cmd->Dispatch(1, 1, 1);
        cmd->BufferBarrier(barrier);
        if (indirect)
        {
            barrier.buffer = pm.GetDrawableIndices(frame);
            cmd->BufferBarrier(barrier);
        }

        DispatchRanges(cmd, pm, 2);
        cmd->EndDebugRegion();
        pm.m_compactFrame = RHII.GetFrameCounter();
        pm.m_compacted = true;
#if !defined(PE_WEB)
        pm.m_drawBuffers[frame].simSample = indirect;
        pm.RecordDrawableCount(cmd, frame);
#endif
    }

    void ParticleComputePass::Resize(uint32_t width, uint32_t height)
    {
        Init();
        UpdateDescriptorSets();
    }

    void ParticleComputePass::Destroy()
    {
    }
} // namespace pe
