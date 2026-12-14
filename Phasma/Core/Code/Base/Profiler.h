#pragma once

#include <memory>

#ifdef PE_TRACY
#include <tracy/Tracy.hpp>
#endif

namespace pe
{
#if defined(PE_WEB)
    // performance.now() through one emscripten_get_now import. std::chrono's clocks reach it through WASI clock_time_get
    // and a BigInt conversion: switching saved the Sponza web editor 0.11-0.14 ms a frame (2026-11-19 profile).
    struct ProfilerClock
    {
        using duration = std::chrono::duration<double, std::milli>;
        using rep = duration::rep;
        using period = duration::period;
        using time_point = std::chrono::time_point<ProfilerClock>;
        static constexpr bool is_steady = true;

        static time_point now();
    };
#else
    using ProfilerClock = std::chrono::high_resolution_clock;
#endif

    class Profiler
    {
    public:
        struct Entry
        {
            const char *name;
            float timeMs;
            float startOffsetMs;
            uint32_t depth;
            std::shared_ptr<const std::string> nameOwner;
        };

        struct Counter
        {
            const char *name;
            uint64_t value;
        };

        static void BeginFrame();
        static void EndFrame();

        static void BeginScope(const char *name, const std::shared_ptr<const std::string> *owner = nullptr);
        static void EndScope();
        static void AddCounter(const char *name, uint64_t value = 1);

        static const std::vector<Entry> &GetEntries();
        static const std::vector<Counter> &GetCounters();
        static float GetFrameTimeMs();

    private:
        struct ActiveScope
        {
            ProfilerClock::time_point start;
            uint32_t entryIndex;
            uint32_t writeIndex;
            uint64_t generation;
        };

        static std::vector<Entry> s_entries[2];
        static std::vector<Counter> s_counters[2];
        static float s_frameTimes[2];
        static ProfilerClock::time_point s_frameStart;
        static thread_local std::vector<ActiveScope> s_scopeStack;
        static thread_local uint32_t s_currentDepth;
        static uint32_t s_writeIndex;
        static uint64_t s_frameGeneration;
    };

    struct CpuProfileScope
    {
        CpuProfileScope(const char *name) { Profiler::BeginScope(name); }

        explicit CpuProfileScope(const std::shared_ptr<const std::string> &name)
        {
            Profiler::BeginScope(name->c_str(), &name);
        }

        ~CpuProfileScope() { Profiler::EndScope(); }
    };
} // namespace pe

#define PE_CONCAT_IMPL(a, b) a##b
#define PE_CONCAT(a, b) PE_CONCAT_IMPL(a, b)
#define PE_PROFILE_COUNTER(name, value) pe::Profiler::AddCounter(name, value)

#ifdef PE_TRACY
#define PE_PROFILE_SCOPE(name) \
    ZoneScopedN(name);         \
    pe::CpuProfileScope PE_CONCAT(_peProfile_, __LINE__)(name)
#define PE_PROFILE_SCOPE_DYNAMIC(name)                              \
    ZoneTransientN(PE_CONCAT(_peTracyZone_, __LINE__), name, true); \
    pe::CpuProfileScope PE_CONCAT(_peProfile_, __LINE__)(name)
#define PE_FRAME_MARK FrameMark
#else
#define PE_PROFILE_SCOPE(name) pe::CpuProfileScope PE_CONCAT(_peProfile_, __LINE__)(name)
#define PE_PROFILE_SCOPE_DYNAMIC(name) pe::CpuProfileScope PE_CONCAT(_peProfile_, __LINE__)(name)
#define PE_FRAME_MARK ((void)0)
#endif
