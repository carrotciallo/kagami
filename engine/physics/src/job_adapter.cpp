// SPDX-License-Identifier: Apache-2.0
#include "job_adapter.hpp"

#include <span>
#include <thread>

namespace kagami::physics {

CoreJobSystem::CoreJobSystem(kagami::JobSystem& jobs, JPH::uint maxJobs, JPH::uint maxBarriers)
    : jobs_(&jobs) {
    JobSystemWithBarrier::Init(maxBarriers);
    pool_.Init(maxJobs, maxJobs);
}

CoreJobSystem::~CoreJobSystem() {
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
        for (const JPH::JobHandle& handle : handles) {
            QueueJob(handle.GetPtr());
        }
    }
}

void CoreJobSystem::QueueJob(Job* job) {
    job->AddRef(); // Released by the core job after execution.
    const kagami::Job core{.function =
                               [](void* data) {
                                   Job* queued = static_cast<Job*>(data);
                                   // A barrier may have run it already; Execute() runs it once.
                                   queued->Execute();
                                   queued->Release();
                               },
                           .userData = job};
    jobs_->submit(std::span(&core, 1), inFlight_);
}

void CoreJobSystem::QueueJobs(Job** jobs, JPH::uint count) {
    for (Job* job : std::span(jobs, count)) {
        QueueJob(job);
    }
}

void CoreJobSystem::FreeJob(Job* job) {
    pool_.DestructObject(job);
}

} // namespace kagami::physics
