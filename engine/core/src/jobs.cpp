// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/assert.hpp>
#include <kagami/core/jobs.hpp>

#include <algorithm>
#include <bit>
#include <condition_variable>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

// Design note: deques are guarded by a per-queue mutex rather than a lock-free Chase-Lev deque.
// Contention is low (owners touch the back, thieves the front, and stealing only happens when
// a thread runs dry), and a mutex keeps the implementation obviously correct under TSan. A
// lock-free deque is a measured optimisation for later, behind this same interface.

namespace kagami {

namespace {

struct QueuedJob {
    Job job;
    JobCounter* counter = nullptr;
};

/// Bounded ring-buffer deque.
class alignas(64) WorkQueue {
public:
    explicit WorkQueue(std::uint32_t capacity) : ring_(capacity), mask_(capacity - 1) {}

    bool pushBack(const QueuedJob& item) {
        const std::scoped_lock lock(mutex_);
        if (size_ == ring_.size()) {
            return false;
        }
        ring_[(head_ + size_) & mask_] = item;
        ++size_;
        return true;
    }

    bool popBack(QueuedJob& out) {
        const std::scoped_lock lock(mutex_);
        if (size_ == 0) {
            return false;
        }
        --size_;
        out = ring_[(head_ + size_) & mask_];
        return true;
    }

    bool popFront(QueuedJob& out) {
        const std::scoped_lock lock(mutex_);
        if (size_ == 0) {
            return false;
        }
        out = ring_[head_];
        head_ = (head_ + 1) & mask_;
        --size_;
        return true;
    }

    /// Takes the oldest job of `counter`.
    bool popOf(const JobCounter& counter, QueuedJob& out) {
        const std::scoped_lock lock(mutex_);
        std::size_t found = 0;
        while (found < size_ && ring_[(head_ + found) & mask_].counter != &counter) {
            ++found;
        }
        if (found == size_) {
            return false;
        }
        out = ring_[(head_ + found) & mask_];
        for (; found > 0; --found) {
            ring_[(head_ + found) & mask_] = ring_[(head_ + found - 1) & mask_];
        }
        head_ = (head_ + 1) & mask_;
        --size_;
        return true;
    }

private:
    std::mutex mutex_;
    std::vector<QueuedJob> ring_;
    std::size_t mask_;
    std::size_t head_ = 0;
    std::size_t size_ = 0;
};

constexpr std::uint32_t kNotAWorker = UINT32_MAX;

} // namespace

struct JobSystem::Impl {
    std::uint32_t workerCount = 0;
    /// Worker deques [0, workerCount) followed by the injection and the background queue.
    std::vector<std::unique_ptr<WorkQueue>> queues;
    std::vector<std::thread> threads;
    std::atomic<bool> stopping{false};
    std::atomic<std::uint64_t> epoch{0};
    std::mutex sleepMutex;
    std::condition_variable wake;

    [[nodiscard]] WorkQueue& injection() const { return *queues[workerCount]; }
    [[nodiscard]] WorkQueue& background() const { return *queues[workerCount + 1]; }
};

namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): per-thread worker identity
thread_local const JobSystem::Impl* tWorkerOwner = nullptr;
thread_local std::uint32_t tWorkerIndex = kNotAWorker;
thread_local std::uint32_t tStealCursor = 0;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

std::uint32_t currentWorkerIndex(const JobSystem::Impl& impl) noexcept {
    return tWorkerOwner == &impl ? tWorkerIndex : kNotAWorker;
}

bool tryTakeJob(JobSystem::Impl& impl, std::uint32_t self, QueuedJob& out) {
    if (self != kNotAWorker && impl.queues[self]->popBack(out)) {
        return true;
    }
    if (impl.injection().popFront(out)) {
        return true;
    }
    const std::uint32_t start = self != kNotAWorker ? self : tStealCursor++;
    for (std::uint32_t k = 1; k <= impl.workerCount; ++k) {
        const std::uint32_t victim = (start + k) % impl.workerCount;
        if (victim != self && impl.queues[victim]->popFront(out)) {
            return true;
        }
    }
    return false;
}

} // namespace

class JobSystemAccess {
public:
    static void addPending(JobCounter& counter, std::uint64_t count) noexcept {
        counter.pending_.fetch_add(count, std::memory_order_relaxed);
    }
    static void complete(JobCounter& counter) noexcept {
        const std::uint64_t previous = counter.pending_.fetch_sub(1, std::memory_order_acq_rel);
        KAGAMI_ASSERT(previous > 0, "JobCounter underflow");
    }
};

namespace {

void run(const QueuedJob& item) {
    item.job.function(item.job.userData);
    JobSystemAccess::complete(*item.counter);
}

void workerMain(JobSystem::Impl& impl, std::uint32_t index) {
    tWorkerOwner = &impl;
    tWorkerIndex = index;
    while (true) {
        const std::uint64_t seen = impl.epoch.load(std::memory_order_acquire);
        QueuedJob item;
        if (tryTakeJob(impl, index, item) || impl.background().popFront(item)) {
            run(item);
            continue;
        }
        if (impl.stopping.load(std::memory_order_acquire)) {
            break;
        }
        std::unique_lock lock(impl.sleepMutex);
        impl.wake.wait(lock, [&impl, seen] {
            return impl.epoch.load(std::memory_order_relaxed) != seen ||
                   impl.stopping.load(std::memory_order_relaxed);
        });
    }
    tWorkerOwner = nullptr;
    tWorkerIndex = kNotAWorker;
}

} // namespace

Result<std::unique_ptr<JobSystem>> JobSystem::create(const JobSystemDesc& desc) {
    std::uint32_t workers = desc.workerCount;
    if (workers == 0) {
        const unsigned hardware = std::thread::hardware_concurrency();
        workers = hardware > 1 ? hardware - 1 : 1;
    }
    constexpr std::uint32_t kMaxWorkers = 1024;
    if (workers > kMaxWorkers) {
        return makeError(ErrorCode::InvalidArgument, "JobSystem workerCount out of range");
    }
    if (desc.queueCapacity == 0 || desc.queueCapacity > (1U << 24U)) {
        return makeError(ErrorCode::InvalidArgument, "JobSystem queueCapacity out of range");
    }
    const std::uint32_t capacity = std::bit_ceil(desc.queueCapacity);

    auto impl = std::make_unique<Impl>();
    impl->workerCount = workers;
    impl->queues.reserve(workers + 2);
    for (std::uint32_t i = 0; i < workers + 2; ++i) {
        impl->queues.push_back(std::make_unique<WorkQueue>(capacity));
    }

    std::unique_ptr<JobSystem> system(new JobSystem(std::move(impl)));
    Impl& state = *system->impl_;
    state.threads.reserve(workers);
    try {
        for (std::uint32_t i = 0; i < workers; ++i) {
            state.threads.emplace_back(workerMain, std::ref(state), i);
        }
    } catch (const std::system_error& error) {
        // The destructor stops and joins the threads that did start.
        return makeError(ErrorCode::Platform,
                         std::string("failed to start job worker thread: ") + error.what());
    }
    return system;
}

JobSystem::JobSystem(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

JobSystem::~JobSystem() {
    {
        const std::scoped_lock lock(impl_->sleepMutex);
        impl_->stopping.store(true, std::memory_order_release);
    }
    impl_->wake.notify_all();
    for (std::thread& thread : impl_->threads) {
        thread.join();
    }
}

void JobSystem::submit(std::span<const Job> jobs, JobCounter& counter) {
    if (jobs.empty()) {
        return;
    }
    JobSystemAccess::addPending(counter, jobs.size());
    const std::uint32_t self = currentWorkerIndex(*impl_);
    WorkQueue& queue = self != kNotAWorker ? *impl_->queues[self] : impl_->injection();
    for (const Job& job : jobs) {
        KAGAMI_ASSERT(job.function != nullptr, "Job without a function");
        const QueuedJob item{job, &counter};
        if (!queue.pushBack(item)) {
            // Queue full: run inline rather than allocate or block.
            run(item);
        }
    }
    wakeWorkers(jobs.size());
}

void JobSystem::submitBackground(const Job& job, JobCounter& counter) {
    KAGAMI_ASSERT(job.function != nullptr, "Job without a function");
    JobSystemAccess::addPending(counter, 1);
    const QueuedJob item{job, &counter};
    if (!impl_->background().pushBack(item)) {
        run(item);
        return;
    }
    wakeWorkers(1);
}

void JobSystem::wakeWorkers(std::size_t count) {
    {
        const std::scoped_lock lock(impl_->sleepMutex);
        impl_->epoch.fetch_add(1, std::memory_order_release);
    }
    if (count == 1) {
        impl_->wake.notify_one();
    } else {
        impl_->wake.notify_all();
    }
}

void JobSystem::wait(JobCounter& counter) {
    const std::uint32_t self = currentWorkerIndex(*impl_);
    std::uint32_t idleSpins = 0;
    while (!counter.isDone()) {
        QueuedJob item;
        if (tryTakeJob(*impl_, self, item) || impl_->background().popOf(counter, item)) {
            run(item);
            idleSpins = 0;
            continue;
        }
        // Nothing left to help with: the remaining jobs are running on other threads.
        if (++idleSpins > 64) {
            std::this_thread::yield();
        }
    }
}

std::uint32_t JobSystem::workerCount() const noexcept {
    return impl_->workerCount;
}

} // namespace kagami
