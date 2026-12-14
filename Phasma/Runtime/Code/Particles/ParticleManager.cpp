#include "Particles/ParticleManager.h"
#include "API/Buffer.h"
#include "API/Command.h"
#include "API/Debug.h"
#include "API/Image.h"
#include "API/Queue.h"
#include "API/RHI.h"
#include "Particles/Backends/ParticleBufferBackend.h"
#include "Render/SceneRenderTargets.h"

namespace pe
{
    namespace
    {
        constexpr uint32_t kParticleCapacityStep = 1024;
        constexpr uint32_t kEmitterCapacityMin = 128;

        ParticleEmitter MakeBurstEmitter(const ParticleBurstDesc &desc, float burstToken)
        {
            ParticleEmitter e{};
            const float lifeMin = std::max(0.01f, desc.lifeMin);
            const float lifeMax = std::max(lifeMin, desc.lifeMax);

            e.position = vec4(desc.position, burstToken);
            e.velocity = vec4(desc.velocity, std::max(desc.stretch, 0.0f));
            e.colorStart = desc.colorStart;
            e.colorEnd = desc.colorEnd;
            e.sizeLife = vec4(std::max(0.0f, desc.sizeMin), std::max(0.0f, desc.sizeMax), lifeMin, lifeMax);
            e.physics = vec4(-1.0f, std::max(0.0f, desc.spawnRadius), desc.noiseStrength, std::max(0.0f, desc.drag));
            e.gravity = vec4(desc.gravity, 0.0f);
            e.animation = vec4(1.0f, 1.0f, 1.0f, 0.0f);
            e.textureIndex = desc.textureIndex;
            e.count = std::max(desc.count, 1u);
            e.offset = 0;
            e.orientation = desc.orientation;
            return e;
        }
    } // namespace

    ParticleManager::ParticleManager()
    {
    }

    ParticleManager::~ParticleManager()
    {
        Destroy();
    }

    void ParticleManager::Init()
    {
        if (m_particleBuffer)
            return;

        m_gpuCapacity = kParticleCapacityStep;
        m_particleCount = 0;
        size_t bufferSize = m_gpuCapacity * sizeof(Particle);

        m_particleBuffer = Buffer::Create({
            .size = bufferSize,
            .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_VERTEX_BUFFER,
            .memoryUsage = ParticleBufferBackend::ParticleBufferMemoryUsage(),
            .name = "particle_buffer",
        });
        QueueParticleByteClear(0, bufferSize);

        m_emitterDataVersion++;
        m_bufferVersion++; // a new buffer: the passes write their descriptor sets (textures included) once
    }

    void ParticleManager::UpdateEmitterBuffer()
    {
        ResetSimulationRanges();

        // 1. Calculate offsets and total count
        uint32_t totalParticles = 0;
        for (auto &e : m_emitters)
        {
            if (e.count > UINT32_MAX / 6u - totalParticles)
            {
                m_particleCount = 0;
                return;
            }

            e.offset = totalParticles;
            totalParticles += e.count;
        }

        // 2. Grow the particle buffer if needed. Do not shrink on transient-burst
        // cleanup; destroying in-use buffers requires a queue idle and causes frame
        // spikes during effect-heavy gameplay.
        bool reallocate = false;
        uint32_t newCapacity = m_gpuCapacity;

        if (totalParticles > m_gpuCapacity)
        {
            newCapacity = std::max(totalParticles, std::max(kParticleCapacityStep, m_gpuCapacity * 2));
            newCapacity = ((newCapacity + kParticleCapacityStep - 1) / kParticleCapacityStep) *
                          kParticleCapacityStep;
            reallocate = true;
        }

        if (reallocate || !m_particleBuffer)
        {
            m_gpuCapacity = newCapacity;

            if (m_particleBuffer)
            {
                RHII.AddToDeletionQueue([b = m_particleBuffer]()
                                        { Buffer *buffer = b; Buffer::Destroy(buffer); });
                m_particleBuffer = nullptr;
            }
            m_pendingParticleClears.clear();

            if (m_gpuCapacity > 0)
            {
                size_t bufferSize = m_gpuCapacity * sizeof(Particle);
                m_particleBuffer = Buffer::Create({
                    .size = bufferSize,
                    .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST | PE_BUFFER_USAGE_VERTEX_BUFFER,
                    .memoryUsage = ParticleBufferBackend::ParticleBufferMemoryUsage(),
                    .name = "particle_buffer",
                });
                QueueParticleByteClear(0, bufferSize);
            }
            // Only a new buffer needs the passes' all-frames descriptor rewrite; both rebind per frame.
            m_bufferVersion++;
        }

        // Update active count for dispatch/draw
        m_particleCount = totalParticles;

        m_emitterDataVersion++;
    }

    bool ParticleManager::HasCompactedDraw() const
    {
        return m_compacted && m_compactFrame == RHII.GetFrameCounter();
    }

    void ParticleManager::TrimDrawBuffers(size_t count)
    {
        while (m_drawBuffers.size() > count)
        {
            auto &buffers = m_drawBuffers.back();
            Buffer::Destroy(buffers.indices);
            Buffer::Destroy(buffers.args);
#if !defined(PE_WEB)
            Buffer::Destroy(buffers.readback);
#endif
            m_drawBuffers.pop_back();
        }
    }

    Buffer *ParticleManager::GetDrawableIndices(uint32_t frame) const
    {
        return frame < m_drawBuffers.size() ? m_drawBuffers[frame].indices : nullptr;
    }

    Buffer *ParticleManager::GetParticleDrawArgs(uint32_t frame) const
    {
        return frame < m_drawBuffers.size() ? m_drawBuffers[frame].args : nullptr;
    }

    bool ParticleManager::PrepareDrawBuffers(uint32_t frame)
    {
        if (frame >= RHII.GetFrameSlotCount() || m_gpuCapacity > UINT32_MAX / 6u)
            return false;

        if (frame >= m_drawBuffers.size())
            m_drawBuffers.resize(frame + 1);

        auto &buffers = m_drawBuffers[frame];
        // Simulation stores its count before the absolute slots; draw scatter reuses word zero.
        const size_t bytes = sizeof(uint32_t) * (m_gpuCapacity + 1u);
        if (RHII.AlignStorage(bytes) > RHII.GetMaxStorageBufferSize())
            return false;

        // Each range adds at most one partial group. Size for emitter capacity, not changing live spans.
        const size_t emitters = GetEmitterBuffer(frame)->Size() / sizeof(ParticleEmitter);
        const size_t blocks = m_gpuCapacity / 256u + emitters;
        const size_t argsBytes = (5 + blocks) * sizeof(uint32_t);
        const uint64_t limit = uint64_t(RHII.GetMaxDrawIndirectCount()) * PE_DRAW_INDEXED_INDIRECT_COMMAND_SIZE;
        if (RHII.AlignStorage(argsBytes) > limit || RHII.AlignStorage(argsBytes) > RHII.GetMaxStorageBufferSize())
            return false;

        // Only replace the completed frame slot, never another frame's descriptors.
        if (!buffers.indices || buffers.indices->Size() < bytes)
        {
            Buffer::Destroy(buffers.indices);
            buffers.indices = Buffer::Create({
                .size = bytes,
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "ParticleDrawableIndices",
            });
        }

        if (!buffers.args || buffers.args->Size() < argsBytes)
        {
            Buffer::Destroy(buffers.args);
            buffers.args = Buffer::Create({
                .size = argsBytes,
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_INDIRECT_BUFFER | PE_BUFFER_USAGE_TRANSFER_SRC,
                .memoryUsage = PE_MEMORY_USAGE_GPU_ONLY,
                .name = "ParticleDrawArgs",
            });
        }

        return buffers.indices && buffers.args;
    }

#if !defined(PE_WEB)
    void ParticleManager::CollectDrawableCount(uint32_t frame)
    {
        if (frame >= m_drawBuffers.size())
            return;

        // WaitPreviousSceneFrameCommand already completed this slot; never wait on the current draw.
        auto &buffers = m_drawBuffers[frame];
        if (!Debug::IsGpuTimingEnabled())
            Buffer::Destroy(buffers.readback);
        else if (buffers.pending)
        {
            // Profiler::GetCounters omits zeros. Distinguish an empty draw from a missing sample.
            PE_PROFILE_COUNTER("Particles.DrawableSamples", 1);
            const auto *args = static_cast<const uint32_t *>(buffers.readback->Data());
            PE_PROFILE_COUNTER("Particles.Drawable", args[0] / 6u);
            if (buffers.simSample)
            {
                PE_PROFILE_COUNTER("Particles.SimSamples", 1);
                PE_PROFILE_COUNTER("Particles.SimSlots", args[4]);
            }
        }

        buffers.pending = false;
    }

    void ParticleManager::RecordDrawableCount(CommandBuffer *cmd, uint32_t frame)
    {
        if (!Debug::IsGpuTimingEnabled() || m_readbackDisabled)
            return;

        auto &buffers = m_drawBuffers[frame];
        if (!buffers.readback)
        {
            try
            {
                buffers.readback = Buffer::Create({
                    .size = 5 * sizeof(uint32_t),
                    .usage = PE_BUFFER_USAGE_TRANSFER_DST,
                    .memoryUsage = PE_MEMORY_USAGE_GPU_TO_CPU_PERSISTENT,
                    .name = "ParticleVertexCount",
                });
                if (!buffers.readback)
                    return;

                buffers.readback->Map();
            }
            catch (const std::exception &error)
            {
                PE_WARN("Particle draw count unavailable: %s", error.what());
                m_readbackDisabled = true;
                return;
            }
        }

        if (!buffers.readback->Data())
            return;

        BufferBarrierInfo barrier{};
        barrier.buffer = buffers.args;
        barrier.stageMask = PE_STAGE_TRANSFER | PE_STAGE_DRAW_INDIRECT;
        barrier.accessMask = PE_ACCESS_TRANSFER_READ | PE_ACCESS_INDIRECT_COMMAND_READ;
        cmd->BufferBarrier(barrier);
        cmd->CopyBuffer(buffers.args, buffers.readback, (buffers.simSample ? 5 : 1) * sizeof(uint32_t), 0, 0);

        if (RHII.GetApi() == PE_GRAPHICS_API_VULKAN)
        {
            barrier.buffer = buffers.readback;
            barrier.stageMask = PE_STAGE_HOST;
            barrier.accessMask = PE_ACCESS_MEMORY_READ;
            barrier.queueFamilyIndex = buffers.readback->GetTrackInfo().queueFamilyIndex;
            cmd->BufferBarrier(barrier);
        }

        buffers.pending = true;
    }
#endif

    Buffer *ParticleManager::GetEmitterBuffer(uint32_t frame) const
    {
        if (frame >= m_emitterBuffers.size())
            return nullptr;
        return m_emitterBuffers[frame];
    }

    Buffer *ParticleManager::PrepareEmitterBufferForFrame(uint32_t frame)
    {
        const uint32_t frameCount = RHII.GetFrameSlotCount();
        if (frameCount == 0)
            return nullptr;
        if (frame >= frameCount)
            frame %= frameCount;

        if (m_emitterBuffers.size() > frameCount)
        {
            for (size_t i = frameCount; i < m_emitterBuffers.size(); i++)
            {
                if (m_emitterBuffers[i])
                {
                    Buffer *buffer = m_emitterBuffers[i];
                    Buffer::Destroy(buffer);
                }
            }
            TrimDrawBuffers(frameCount);
            m_emitterBuffers.resize(frameCount);
            m_emitterBufferUploadVersions.resize(frameCount);
        }
        else if (m_emitterBuffers.size() < frameCount)
        {
            m_emitterBuffers.resize(frameCount, nullptr);
            m_emitterBufferUploadVersions.resize(frameCount, 0);
        }

        const size_t requiredSize = std::max<size_t>(m_emitters.size(), 1) * sizeof(ParticleEmitter);
        Buffer *&buffer = m_emitterBuffers[frame];
        if (!buffer || buffer->Size() < requiredSize)
        {
            const size_t currentCapacity = buffer ? buffer->Size() / sizeof(ParticleEmitter) : 0;
            const size_t emitterCapacity =
                std::max<size_t>(m_emitters.size(), std::max<size_t>(kEmitterCapacityMin, currentCapacity * 2));
            if (buffer)
                Buffer::Destroy(buffer);

            buffer = Buffer::Create({
                .size = emitterCapacity * sizeof(ParticleEmitter),
                .usage = PE_BUFFER_USAGE_STORAGE_BUFFER | PE_BUFFER_USAGE_TRANSFER_DST,
                .memoryUsage = PE_MEMORY_USAGE_CPU_TO_GPU,
                .name = "emitter_buffer_" + std::to_string(frame),
            });
            m_emitterBufferUploadVersions[frame] = 0;
        }

        if (!buffer)
            return nullptr;

        if (m_emitterBufferUploadVersions[frame] != m_emitterDataVersion)
        {
            if (m_emitters.empty())
            {
                ParticleEmitter emitter{};
                emitter.count = 0;
                BufferRange range = {&emitter, sizeof(ParticleEmitter), 0};
                buffer->Copy(1, &range, false);
            }
            else
            {
                BufferRange range = {m_emitters.data(), m_emitters.size() * sizeof(ParticleEmitter), 0};
                buffer->Copy(1, &range, false);
            }
            m_emitterBufferUploadVersions[frame] = m_emitterDataVersion;
        }

        return buffer;
    }

    bool ParticleManager::FillBurstPreset(std::string_view preset, ParticleBurstDesc &desc)
    {
        if (preset == "hero_take")
        {
            desc.name = "Hero Hit Taken";
            desc.velocity = vec3(0.0f, 2.5f, 0.0f);
            desc.colorStart = vec4(1.0f, 0.16f, 0.08f, 0.95f);
            desc.colorEnd = vec4(0.55f, 0.02f, 0.01f, 0.0f);
            desc.count = 48;
            desc.sizeMin = 0.035f;
            desc.sizeMax = 0.16f;
            desc.lifeMin = 0.18f;
            desc.lifeMax = 0.44f;
            desc.spawnRadius = 0.22f;
            desc.noiseStrength = 3.7f;
            desc.drag = 1.2f;
            return true;
        }
        if (preset == "hero_give")
        {
            desc.name = "Hero Hit Given";
            desc.velocity = vec3(0.0f, 1.8f, 0.0f);
            desc.colorStart = vec4(1.0f, 0.88f, 0.30f, 0.90f);
            desc.colorEnd = vec4(1.0f, 0.36f, 0.04f, 0.0f);
            desc.count = 36;
            desc.sizeMin = 0.035f;
            desc.sizeMax = 0.18f;
            desc.lifeMin = 0.14f;
            desc.lifeMax = 0.34f;
            desc.spawnRadius = 0.16f;
            desc.noiseStrength = 4.4f;
            desc.drag = 1.0f;
            return true;
        }
        if (preset == "enemy_take")
        {
            desc.name = "Enemy Hit Taken";
            desc.velocity = vec3(0.0f, 1.9f, 0.0f);
            desc.colorStart = vec4(1.0f, 0.34f, 0.08f, 0.90f);
            desc.colorEnd = vec4(0.42f, 0.02f, 0.01f, 0.0f);
            desc.count = 32;
            desc.sizeMin = 0.03f;
            desc.sizeMax = 0.14f;
            desc.lifeMin = 0.14f;
            desc.lifeMax = 0.32f;
            desc.spawnRadius = 0.14f;
            desc.noiseStrength = 3.8f;
            desc.drag = 1.1f;
            return true;
        }
        if (preset == "enemy_give")
        {
            desc.name = "Enemy Hit Given";
            desc.velocity = vec3(0.0f, 1.5f, 0.0f);
            desc.colorStart = vec4(0.62f, 0.24f, 1.0f, 0.82f);
            desc.colorEnd = vec4(0.14f, 0.04f, 0.28f, 0.0f);
            desc.count = 22;
            desc.sizeMin = 0.025f;
            desc.sizeMax = 0.12f;
            desc.lifeMin = 0.12f;
            desc.lifeMax = 0.28f;
            desc.spawnRadius = 0.12f;
            desc.noiseStrength = 2.8f;
            desc.drag = 1.3f;
            return true;
        }
        return false;
    }

    int ParticleManager::EmitBurst(const ParticleBurstDesc &desc)
    {
        const float lifeMin = std::max(0.01f, desc.lifeMin);
        const float lifeMax = std::max(lifeMin, desc.lifeMax);
        const float burstToken = static_cast<float>(m_nextBurstToken++);
        ParticleEmitter e = MakeBurstEmitter(desc, burstToken);
        const std::string name = desc.name.empty() ? "Burst" : desc.name;
        const float cleanupDelay = desc.cleanupDelay > 0.0f ? desc.cleanupDelay : lifeMax + 0.25f;

        for (TransientEmitter &transient : m_transientEmitters)
        {
            if (transient.timeRemaining > 0.0f)
                continue;

            const int index = transient.index;
            if (index < 0 || index >= static_cast<int>(m_emitters.size()))
                continue;

            const ParticleEmitter &oldEmitter = m_emitters[index];
            if (oldEmitter.count != e.count)
                continue;

            QueueParticleRangeClear(oldEmitter.offset, oldEmitter.count);
            m_emitters[index] = e;
            if (index < static_cast<int>(m_emitterNames.size()))
                m_emitterNames[index] = name;
            transient.timeRemaining = cleanupDelay;
            UpdateEmitterBuffer();
            return index;
        }

        m_emitters.push_back(e);
        m_emitterNames.push_back(name);

        const int index = static_cast<int>(m_emitters.size() - 1);
        m_transientEmitters.push_back({index, cleanupDelay});

        UpdateEmitterBuffer();
        return index;
    }

    bool ParticleManager::NeedsSimulation(const ParticleEmitter &e, SimulationState &state, float dt)
    {
        // Mirror the shader subtraction only on recorded steps. Include the last step so GPU deaths persist.
        const bool wasAlive = state.remaining > 0.f;
        state.remaining = std::max(0.f, state.remaining - dt);

        const bool burst = e.physics.x < 0.f;
        const bool newToken = !state.knownToken || state.token != e.position.w;
        const bool spawn = burst ? newToken : e.physics.x * dt > 0.f;
        if (spawn)
        {
            // Allow rounding in the GPU lerp, including reversed lifetime endpoints.
            const float magnitude = std::max(std::abs(e.sizeLife.z), std::abs(e.sizeLife.w));
            const float life = std::max(e.sizeLife.z, e.sizeLife.w) + magnitude * (8.f * FLT_EPSILON);
            state.remaining = std::max(state.remaining, life);
            state.knownToken = burst;
            state.token = e.position.w;
        }

        m_maxStoredLife = std::max(m_maxStoredLife, state.remaining);
        return wasAlive || spawn || dt < 0.f;
    }

    void ParticleManager::PrepareSimulation(CommandBuffer *cmd, float dt)
    {
        m_simulation.resize(m_emitters.size());
        for (size_t i = 0; i < m_emitters.size(); ++i)
        {
            const auto &e = m_emitters[i];
            auto &state = m_simulation[i];
            if (state.first == e.offset && state.count == e.count)
                continue;

            // Count edits can expose old GPU slots that have not aged while outside the active prefix.
            state = {e.offset, e.count};
            if (e.offset < m_usedEnd)
            {
                state.remaining = m_maxStoredLife;
                state.knownToken = false;
            }
        }

        FlushPendingParticleClears(cmd);
        m_usedEnd = std::max(m_usedEnd, m_particleCount);

        uint32_t potential = 0;
        uint32_t sparse = 0;

        for (size_t i = 0; i < m_emitters.size(); ++i)
        {
            const auto &e = m_emitters[i];
            if (!e.count || !NeedsSimulation(e, m_simulation[i], dt))
                continue;

            potential += e.count;
            // Cost heuristic only. The GPU tests every potentially spawning slot.
            if (e.count >= 16384 && e.physics.x >= 0.f)
            {
                const float horizon = std::max(dt, std::max(e.sizeLife.z, e.sizeLife.w));
                if (e.physics.x * horizon <= 1.f / 256.f)
                    sparse += e.count;
            }

            if (!m_ranges.empty() && m_ranges.back().first + m_ranges.back().count == e.offset)
                m_ranges.back().count += e.count;
            else
                m_ranges.push_back({e.offset, e.count});
        }

        // The extra dispatches cost more than they save on smaller pools.
        const bool largeSparsePool = sparse >= 524288u && sparse > potential / 2;
        m_sparseSimulation = dt >= 0.f && potential <= 65535u * 256u && largeSparsePool;
    }

    void ParticleManager::FlushPendingParticleClears(CommandBuffer *cmd)
    {
        if (m_pendingParticleClears.empty())
            return;

        if (!cmd || !m_particleBuffer)
        {
            m_pendingParticleClears.clear();
            return;
        }

        std::sort(m_pendingParticleClears.begin(), m_pendingParticleClears.end(),
                  [](const PendingParticleClear &lhs, const PendingParticleClear &rhs)
                  { return lhs.byteOffset < rhs.byteOffset; });

        const size_t bufferSize = m_particleBuffer->Size();
        PendingParticleClear merged = m_pendingParticleClears.front();
        size_t cursor = 0;
        auto flushMerged = [&]()
        {
            if (merged.byteOffset >= bufferSize || merged.byteSize == 0)
                return;

            const size_t byteSize = std::min(merged.byteSize, bufferSize - merged.byteOffset);
            cmd->FillBuffer(m_particleBuffer, merged.byteOffset, byteSize, 0);

            const size_t first = merged.byteOffset / sizeof(Particle);
            const size_t end = first + byteSize / sizeof(Particle);
            if (first == 0 && end >= m_usedEnd)
            {
                m_maxStoredLife = 0.f;
                m_usedEnd = 0;
            }

            // Sorted clears and emitter spans: a partial clear can rearm only some burst slots.
            while (cursor < m_simulation.size())
            {
                auto &state = m_simulation[cursor];
                if (state.first >= end)
                    break;

                const size_t last = state.first + state.count;
                if (state.first >= first && last <= end)
                    state = {state.first, state.count};
                else if (last > first)
                    state.knownToken = false;

                if (last > end)
                    break;

                ++cursor;
            }
        };

        for (size_t i = 1; i < m_pendingParticleClears.size(); ++i)
        {
            const PendingParticleClear &next = m_pendingParticleClears[i];
            const size_t mergedEnd = merged.byteOffset + merged.byteSize;
            if (next.byteOffset <= mergedEnd)
            {
                const size_t nextEnd = next.byteOffset + next.byteSize;
                merged.byteSize = std::max(mergedEnd, nextEnd) - merged.byteOffset;
                continue;
            }

            flushMerged();
            merged = next;
        }

        flushMerged();
        m_pendingParticleClears.clear();
    }

    void ParticleManager::QueueParticleByteClear(size_t byteOffset, size_t byteSize)
    {
        if (!m_particleBuffer || byteSize == 0 || byteOffset >= m_particleBuffer->Size())
            return;

        m_pendingParticleClears.push_back({byteOffset, byteSize});
    }

    void ParticleManager::QueueParticleRangeClear(uint32_t firstParticle, uint32_t particleCount)
    {
        if (!m_particleBuffer || particleCount == 0)
            return;

        const size_t byteOffset = static_cast<size_t>(firstParticle) * sizeof(Particle);
        const size_t byteSize = static_cast<size_t>(particleCount) * sizeof(Particle);
        QueueParticleByteClear(byteOffset, byteSize);
    }

    void ParticleManager::KillEmitterParticles(int index)
    {
        if (index < 0 || index >= static_cast<int>(m_emitters.size()))
            return;

        const ParticleEmitter &emitter = m_emitters[index];
        QueueParticleRangeClear(emitter.offset, emitter.count);
    }

    void ParticleManager::RemoveEmitterNoUpdate(int index)
    {
        if (index < 0 || index >= static_cast<int>(m_emitters.size()))
            return;

        const uint32_t oldParticleCount = m_particleCount;
        const uint32_t firstShiftedParticle = m_emitters[index].offset;
        if (firstShiftedParticle < oldParticleCount)
            QueueParticleRangeClear(firstShiftedParticle, oldParticleCount - firstShiftedParticle);

        m_emitters.erase(m_emitters.begin() + index);
        if (index < static_cast<int>(m_emitterNames.size()))
            m_emitterNames.erase(m_emitterNames.begin() + index);

        for (auto it = m_transientEmitters.begin(); it != m_transientEmitters.end();)
        {
            if (it->index == index)
                it = m_transientEmitters.erase(it);
            else
            {
                if (it->index > index)
                    --it->index;
                ++it;
            }
        }
    }

    void ParticleManager::RemoveEmitter(int index)
    {
        RemoveEmitterNoUpdate(index);
        UpdateEmitterBuffer();
    }

    void ParticleManager::ClearEmitters()
    {
        m_emitters.clear();
        m_emitterNames.clear();
        m_transientEmitters.clear();
        QueueParticleRangeClear(0, m_particleCount);
        UpdateEmitterBuffer();
    }

    void ParticleManager::Update()
    {
        if (m_transientEmitters.empty())
            return;

        const float dt = std::max(0.0f, static_cast<float>(FrameTimer::Instance().GetDelta()) *
                                            Settings::Get<SceneSettings>().time_scale);
        if (dt <= 0.0f)
            return;

        for (TransientEmitter &transient : m_transientEmitters)
            transient.timeRemaining -= dt;

        // Compact from the tail only: RemoveEmitterNoUpdate clears the particle buffer
        // from the removed emitter's offset to the end, which would wipe live particles
        // of any later emitter. A transient stranded behind an active one stays put
        // until the tail clears; its particles age out on the GPU (token mismatch
        // never re-fires once Reset() runs), so leaving the slot is visually harmless.
        bool changed = false;
        while (!m_emitters.empty())
        {
            const int tail = static_cast<int>(m_emitters.size() - 1);
            const TransientEmitter *tailTransient = nullptr;
            for (const TransientEmitter &candidate : m_transientEmitters)
            {
                if (candidate.index == tail)
                {
                    tailTransient = &candidate;
                    break;
                }
            }
            if (!tailTransient || tailTransient->timeRemaining > 0.0f)
                break;

            RemoveEmitterNoUpdate(tail);
            changed = true;
        }

        if (changed)
            UpdateEmitterBuffer();
    }

    void ParticleManager::InitTextures(CommandBuffer *cmd)
    {
        // The scene keeps its textures while the particle pass is released and initialized again (with no cmd).
        if (m_sampler)
            return;

        // Load default texture
        m_textures.push_back(Image::LoadRGBA8(cmd, Path::RuntimeAssets + "Particles/particle_white_soft.png"));
        m_textureNames.push_back("Default Soft");

        SamplerDesc samplerCI = Sampler::CreateInfoInit();
        samplerCI.addressModeU = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerCI.addressModeV = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        samplerCI.addressModeW = PE_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        m_sampler = Sampler::Create(samplerCI, "ParticleSampler");
    }

    uint32_t ParticleManager::LoadTexture(const std::string &pathInput)
    {
        std::filesystem::path path(pathInput);

        // Try to find the file
        if (!AssetFileExists(path))
        {
            // Try relative to Assets
            path = std::filesystem::path(Path::Assets) / pathInput;
            if (!AssetFileExists(path))
            {
                // Try relative to Particles
                path = std::filesystem::path(Path::Assets) / "Particles" / pathInput;
                if (!AssetFileExists(path))
                {
                    PE_ERROR("[Particles] LoadTexture: File not found: %s", pathInput.c_str());
                    return 0;
                }
            }
        }

        std::string ext = path.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

        if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".tga")
        {
            // Check for duplicates
            std::string name = path.filename().string();
            for (uint32_t i = 0; i < m_textureNames.size(); ++i)
                if (m_textureNames[i] == name)
                    return i;
            // ponytail: the web's ParticlePS has 15 texture bindings (with the scene depth, WebGPU's guaranteed 16), so
            // a 16th shares texture 0 there. To lift it: an atlas, which counts as one binding.
            if (SceneUsesWebProfile() && m_textures.size() >= 15)
            {
                PE_WARN("[Particles] LoadTexture: %s uses texture 0; the web profile holds 15 particle textures", name.c_str());
                return 0;
            }

            // ParticlePS binds textures[16], then the scene depth at binding 16: a 17th texture would index past
            // the table (a DX12 device hang) and its descriptor write would overwrite the depth.
            if (m_textures.size() >= 16)
            {
                PE_ERROR("[Particles] LoadTexture: %s needs a 17th texture; the particle table holds 16", name.c_str());
                return 0;
            }

            Queue *queue = RHII.GetMainQueue();
            CommandBuffer *cmd = queue->AcquireCommandBuffer();
            cmd->Begin();

            Image *img = Image::LoadRGBA8(cmd, path.string());

            cmd->End();
            queue->Submit(1, &cmd, nullptr, nullptr);
            cmd->Wait();
            cmd->Return();

            if (img)
            {
                m_textures.push_back(img);
                m_textureNames.push_back(name);
                m_texturesChanged = true;
                PE_INFO("ParticleManager: Loaded texture %s", name.c_str());
                return static_cast<uint32_t>(m_textures.size() - 1);
            }
            else
            {
                PE_ERROR("[Particles] Failed to load image %s", path.string().c_str());
            }
        }
        else
        {
            PE_ERROR("[Particles] Unsupported extension %s", ext.c_str());
        }
        return 0;
    }

    void ParticleManager::Destroy()
    {
        if (m_particleBuffer)
        {
            Buffer::Destroy(m_particleBuffer);
            m_particleBuffer = nullptr;
        }
        for (Buffer *&buffer : m_emitterBuffers)
        {
            if (buffer)
                Buffer::Destroy(buffer);
            buffer = nullptr;
        }
        TrimDrawBuffers(0);
        m_emitterBuffers.clear();
        m_emitterBufferUploadVersions.clear();
        m_simulation.clear();
        ResetSimulationRanges();
        m_usedEnd = 0;
        m_maxStoredLife = 0.f;
        m_particleCount = 0;
        for (auto *img : m_textures)
            Image::Destroy(img);
        m_textures.clear();
        m_textureNames.clear();
        if (m_sampler)
        {
            Sampler::Destroy(m_sampler);
            m_sampler = nullptr;
        }
        m_emitters.clear();
        m_emitterNames.clear();
        m_transientEmitters.clear();
        m_pendingParticleClears.clear();
    }
} // namespace pe
