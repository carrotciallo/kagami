// SPDX-License-Identifier: Apache-2.0
#pragma once

// The engine's single job system (Charter §6.4). All CPU parallelism runs here; third-party
// libraries are adapted onto it and never spawn their own worker pools.
//
// Model: each worker owns a bounded deque. A worker pushes and pops its own jobs LIFO at the
// back and steals FIFO from the front of other deques; threads that are not workers submit to
// a shared injection queue. Completion is tracked with JobCounter; wait() executes pending
// jobs while it waits, so waiting inside a job cannot deadlock the pool.
//
// Background jobs (pipeline compiles, impulse responses, glyphs) have a queue of their own. Workers
// take from it when nothing else is queued, and a thread that waits runs only those it waits for: a
// frame never ends up behind a long job that it does not need.
//
// Queues are bounded and preallocated at creation, so submission never allocates. When a
// queue is full the job runs inline on the submitting thread.

#include <kagami/core/error.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace kagami {

class JobSystemAccess;

struct Job {
    void (*function)(void* userData) = nullptr;
    void* userData = nullptr;
};

/// Counts unfinished jobs from one or more submit() calls. Must outlive the jobs it tracks.
class JobCounter {
public:
    JobCounter() = default;
    JobCounter(const JobCounter&) = delete;
    JobCounter& operator=(const JobCounter&) = delete;
    JobCounter(JobCounter&&) = delete;
    JobCounter& operator=(JobCounter&&) = delete;
    ~JobCounter() = default;

    [[nodiscard]] bool isDone() const noexcept {
        return pending_.load(std::memory_order_acquire) == 0;
    }

private:
    friend class JobSystemAccess;
    std::atomic<std::uint64_t> pending_{0};
};

struct JobSystemDesc {
    /// 0 selects hardware_concurrency() - 1 (at least 1).
    std::uint32_t workerCount = 0;
    /// Capacity of each worker deque and of the two shared queues (rounded up to a power of 2).
    std::uint32_t queueCapacity = 4096;
};

class JobSystem {
public:
    [[nodiscard]] static Result<std::unique_ptr<JobSystem>> create(const JobSystemDesc& desc);

    ~JobSystem();
    JobSystem(const JobSystem&) = delete;
    JobSystem& operator=(const JobSystem&) = delete;
    JobSystem(JobSystem&&) = delete;
    JobSystem& operator=(JobSystem&&) = delete;

    /// Queues `jobs`; `counter` reaches zero when all of them have finished.
    void submit(std::span<const Job> jobs, JobCounter& counter);

    /// Queues a job that may take longer than a frame can wait.
    void submitBackground(const Job& job, JobCounter& counter);

    /// Returns once `counter` is zero, executing queued jobs meanwhile; of the background jobs only
    /// those of `counter`.
    void wait(JobCounter& counter);

    /// Calls `body(begin, end)` over [0, count) split into chunks of at most `grain` items,
    /// in parallel, and returns when all chunks are done. `body` is invoked concurrently from
    /// several threads, hence the const reference.
    template <typename Body>
    void parallelFor(std::uint32_t count, std::uint32_t grain, const Body& body);

    [[nodiscard]] std::uint32_t workerCount() const noexcept;

    struct Impl;

private:
    /// Wakes the workers for `count` new jobs.
    void wakeWorkers(std::size_t count);
    explicit JobSystem(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

template <typename Body>
void JobSystem::parallelFor(std::uint32_t count, std::uint32_t grain, const Body& body) {
    if (count == 0) {
        return;
    }
    grain = grain == 0 ? 1 : grain;
    std::atomic<std::uint64_t> next{0}; // 64 bits: every thread counts past the end once.
    auto run = [&next, &body, count, grain] {
        const auto take = [&] { return next.fetch_add(grain, std::memory_order_relaxed); };
        for (std::uint64_t begin = take(); begin < count; begin = take()) {
            body(static_cast<std::uint32_t>(begin),
                 static_cast<std::uint32_t>(std::min<std::uint64_t>(begin + grain, count)));
        }
    };
    std::array<Job, 64> jobs{};
    jobs.fill(
        {.function = [](void* data) { (*static_cast<decltype(run)*>(data))(); }, .userData = &run});
    JobCounter counter;
    // This thread takes chunks too.
    std::uint32_t helpers = std::min((count - 1) / grain, workerCount());
    while (helpers > 0) {
        const std::uint32_t batch = std::min(helpers, static_cast<std::uint32_t>(jobs.size()));
        submit(std::span<const Job>(jobs).first(batch), counter);
        helpers -= batch;
    }
    run();
    wait(counter);
}

} // namespace kagami
