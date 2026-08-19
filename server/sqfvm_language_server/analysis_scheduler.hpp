#ifndef SQFVM_LANGUAGE_SERVER_ANALYSIS_SCHEDULER_HPP
#define SQFVM_LANGUAGE_SERVER_ANALYSIS_SCHEDULER_HPP

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace sqfvm::language_server {
    // Executes at most one analysis at a time and retains only the newest pending
    // generation. Running work is cooperatively invalidated when a newer generation
    // is requested; callers must check is_current() before committing/publishing.
    class analysis_scheduler {
    public:
        using generation_t = std::uint64_t;
        using job_t = std::function<void(generation_t)>;

    private:
        job_t m_job;
        mutable std::mutex m_mutex;
        std::condition_variable m_condition;
        std::thread m_worker;
        std::atomic<generation_t> m_generation{0};
        generation_t m_pending_generation{0};
        bool m_pending{false};
        bool m_stopping{false};

        void run() noexcept {
            for (;;) {
                generation_t generation{};
                {
                    std::unique_lock lock(m_mutex);
                    m_condition.wait(lock, [&] { return m_stopping || m_pending; });
                    if (m_stopping)
                        return;
                    generation = m_pending_generation;
                    m_pending = false;
                }
                try {
                    m_job(generation);
                } catch (...) {
                    // The scheduler must remain usable after a failed job. Production
                    // jobs are responsible for reporting their own exceptions.
                }
            }
        }

    public:
        explicit analysis_scheduler(job_t job)
                : m_job(std::move(job)),
                  m_worker([this] { run(); }) {
        }

        analysis_scheduler(const analysis_scheduler &) = delete;
        analysis_scheduler &operator=(const analysis_scheduler &) = delete;

        ~analysis_scheduler() {
            stop();
        }

        // Invalidates running work immediately, without waking the worker. This lets
        // callers update the state associated with the returned generation first.
        [[nodiscard]] generation_t invalidate() {
            std::lock_guard lock(m_mutex);
            if (m_stopping)
                return m_generation.load(std::memory_order_relaxed);
            return m_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
        }

        [[nodiscard]] generation_t current_generation() const {
            std::lock_guard lock(m_mutex);
            return m_generation.load(std::memory_order_acquire);
        }

        // Makes an already prepared generation the sole pending request. A stale
        // generation is ignored because a newer caller is responsible for enqueueing.
        void schedule(generation_t generation) {
            {
                std::lock_guard lock(m_mutex);
                if (m_stopping || generation != m_generation.load(std::memory_order_acquire))
                    return;
                m_pending_generation = generation;
                m_pending = true;
            }
            m_condition.notify_one();
        }

        [[nodiscard]] generation_t schedule() {
            const auto generation = invalidate();
            schedule(generation);
            return generation;
        }

        [[nodiscard]] bool is_current(generation_t generation) const {
            std::lock_guard lock(m_mutex);
            return !m_stopping && generation == m_generation.load(std::memory_order_acquire);
        }

        // Linearizes a side effect (notably publishDiagnostics) with invalidate().
        // Once a newer generation exists, an older side effect cannot begin.
        template<typename Function>
        bool run_if_current(generation_t generation, Function &&function) {
            std::lock_guard lock(m_mutex);
            if (m_stopping || generation != m_generation.load(std::memory_order_acquire))
                return false;
            std::forward<Function>(function)();
            return true;
        }

        void stop() noexcept {
            {
                std::lock_guard lock(m_mutex);
                if (m_stopping)
                    return;
                m_stopping = true;
                m_pending = false;
                m_generation.fetch_add(1, std::memory_order_acq_rel);
            }
            m_condition.notify_all();
            if (m_worker.joinable())
                m_worker.join();
        }
    };
}

#endif // SQFVM_LANGUAGE_SERVER_ANALYSIS_SCHEDULER_HPP
