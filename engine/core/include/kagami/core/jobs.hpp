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
// Queues are bounded and preallocated at creation, so submission never allocates. When a
// queue is full the job runs inline on the submitting thread.

#include <kagami/core/error.hpp>

#include <array>
#include <atomic>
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
    /// Capacity of each worker deque and of the injection queue (rounded up to a power of 2).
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

    /// Returns once `counter` is zero, executing queued jobs meanwhile.
    void wait(JobCounter& counter);

    /// Calls `body(begin, end)` over [0, count) split into chunks of at most `grain` items,
    /// in parallel, and returns when all chunks are done. `body` is invoked concurrently from
    /// several threads, hence the const reference.
    template <typename Body>
    void parallelFor(std::uint32_t count, std::uint32_t grain, const Body& body);

    [[nodiscard]] std::uint32_t workerCount() const noexcept;

    struct Impl;

private:
    explicit JobSystem(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

template <typename Body>
void JobSystem::parallelFor(std::uint32_t count, std::uint32_t grain, const Body& body) {
    if (count == 0) {
        return;
    }
    grain = grain == 0 ? 1 : grain;
    struct Range {
        const Body* body;
        std::uint32_t begin;
        std::uint32_t end;
    };
    constexpr std::uint32_t kBatch = 64;
    std::array<Range, kBatch> ranges{};
    std::array<Job, kBatch> jobs{};
    JobCounter counter;
    std::uint32_t begin = 0;
    while (begin < count) {
        std::uint32_t batch = 0;
        for (; batch < kBatch && begin < count; ++batch) {
            const std::uint32_t end = count - begin > grain ? begin + grain : count;
            ranges[batch] = Range{&body, begin, end};
            jobs[batch] = Job{[](void* data) {
                                  const auto* range = static_cast<const Range*>(data);
                                  (*range->body)(range->begin, range->end);
                              },
                              &ranges[batch]};
            begin = end;
        }
        submit(std::span<const Job>(jobs.data(), batch), counter);
        wait(counter);
    }
}

} // namespace kagami
