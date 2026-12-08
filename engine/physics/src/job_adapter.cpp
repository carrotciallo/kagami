// SPDX-License-Identifier: Apache-2.0
#include "job_adapter.hpp"

#include <array>
#include <span>
#include <thread>

namespace kagami::physics {

namespace {
/// Jobs per core submit() call.
constexpr JPH::uint kBatch = 64;
} // namespace

CoreJobSystem::CoreJobSystem(kagami::JobSystem& jobs, JPH::uint maxJobs, JPH::uint maxBarriers)
    : jobs_(&jobs) {
    JobSystemWithBarrier::Init(maxBarriers);
    pool_.Init(maxJobs, maxJobs);
}

CoreJobSystem::~CoreJobSystem() {
    drain();
}

void CoreJobSystem::drain() {
    jobs_->wait(inFlight_);
}

int CoreJobSystem::GetMaxConcurrency() const {
    return static_cast<int>(jobs_->workerCount()) + 1;
}

CoreJobSystem::Job* CoreJobSystem::allocate(const char* name, JPH::ColorArg color,
                                            const JobFunction& function, JPH::uint32 dependencies) {
    for (;;) {
        const JPH::uint32 index = pool_.ConstructObject(name, color, this, function, dependencies);
        if (index != JPH::FixedSizeFreeList<Job>::cInvalidObjectIndex) {
            return &pool_.Get(index);
        }
        // The pool is full: running jobs free their slots as they finish.
        std::this_thread::yield();
    }
}

JPH::JobHandle CoreJobSystem::CreateJob(const char* name, JPH::ColorArg color,
                                        const JobFunction& function, JPH::uint32 dependencies) {
    Job* job = allocate(name, color, function, dependencies);
    JPH::JobHandle handle(job); // Holds a reference before the job can run and release.
    if (dependencies == 0) {
        QueueJob(job);
    }
    return handle;
}

void CoreJobSystem::CreateJobs(const char* name, JPH::ColorArg color, const JobFunction& function,
                               JPH::JobHandle* jobs, JPH::uint32 count, JPH::uint32 dependencies) {
    const std::span handles(jobs, count);
    for (JPH::JobHandle& handle : handles) {
        handle = JPH::JobHandle(allocate(name, color, function, dependencies));
    }
    if (dependencies == 0) {
        std::array<Job*, kBatch> batch{};
        JPH::uint pending = 0;
        for (const JPH::JobHandle& handle : handles) {
            batch.at(pending++) = handle.GetPtr();
            if (pending == kBatch) {
                QueueJobs(batch.data(), pending);
                pending = 0;
            }
        }
        QueueJobs(batch.data(), pending);
    }
}

void CoreJobSystem::QueueJob(Job* job) {
    QueueJobs(&job, 1);
}

void CoreJobSystem::QueueJobs(Job** jobs, JPH::uint count) {
    std::array<kagami::Job, kBatch> batch{};
    JPH::uint pending = 0;
    for (Job* job : std::span(jobs, count)) {
        job->AddRef(); // Released by the core job after execution.
        batch.at(pending++) = kagami::Job{.function =
                                              [](void* data) {
                                                  Job* queued = static_cast<Job*>(data);
                                                  // A barrier may have run it already;
                                                  // Execute() runs it once.
                                                  queued->Execute();
                                                  queued->Release();
                                              },
                                          .userData = job};
        if (pending == kBatch) {
            jobs_->submit(std::span(batch.data(), pending), inFlight_);
            pending = 0;
        }
    }
    if (pending != 0) {
        jobs_->submit(std::span(batch.data(), pending), inFlight_);
    }
}

void CoreJobSystem::FreeJob(Job* job) {
    pool_.DestructObject(job);
}

} // namespace kagami::physics
