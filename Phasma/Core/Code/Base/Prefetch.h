#pragma once

#include "Base/ThreadPool.h"

namespace pe
{
    // Work a pool worker may do ahead of the thread that needs its result, each key once until Clear. Take does the
    // work itself when no worker has begun, so it never waits for a queued task and falls back to nothing worse than
    // doing it there and then.
    template <class T>
    class PrefetchCache
    {
    public:
        void Add(const std::string &key, std::function<T()> make)
        {
            std::shared_ptr<Job> job;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                std::shared_ptr<Job> &entry = m_jobs[key];
                if (entry)
                    return;
                entry = job = std::make_shared<Job>();
                job->make = std::move(make);
            }
            ThreadPool::General.Enqueue([job]()
                                        { job->Run(); });
        }

        // Nothing when the key was not added, or was taken before.
        std::optional<T> Take(const std::string &key)
        {
            std::shared_ptr<Job> job;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                auto it = m_jobs.find(key);
                if (it == m_jobs.end() || it->second->taken)
                    return std::nullopt;
                job = it->second;
                job->taken = true;
            }
            job->Run();
            return job->result.get_future().get();
        }

        // Work not begun is dropped, work begun is waited for, so nothing it adds elsewhere comes after this.
        void Clear()
        {
            std::unordered_map<std::string, std::shared_ptr<Job>> jobs;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                jobs.swap(m_jobs);
            }
            for (auto &[key, job] : jobs)
            {
                if (job->claimed.exchange(true) && !job->taken)
                    job->result.get_future().wait();
            }
        }

    private:
        struct Job
        {
            std::function<T()> make;
            std::promise<T> result;
            std::atomic<bool> claimed{false};
            bool taken = false;

            void Run()
            {
                if (claimed.exchange(true))
                    return;
                try
                {
                    result.set_value(make());
                }
                catch (...)
                {
                    result.set_exception(std::current_exception());
                }
            }
        };

        std::mutex m_mutex;
        std::unordered_map<std::string, std::shared_ptr<Job>> m_jobs;
    };
} // namespace pe
