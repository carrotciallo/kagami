// SPDX-License-Identifier: Apache-2.0
#pragma once

// Jolt's job interface on the core job system (Charter §6.4): Jolt jobs become core jobs, so
// physics never spawns a worker pool of its own. Barrier waits (JobSystemWithBarrier) also
// execute ready jobs, so a step progresses even when every core worker is busy. A core job
// keeps its Jolt job's pool slot until a worker runs it, so the stepping thread calls drain()
// after each step (core waits execute pending jobs) to keep slots from piling up across steps.

#include "jolt.hpp"

#include <kagami/core/jobs.hpp>

#include <Jolt/Core/FixedSizeFreeList.h>
#include <Jolt/Core/JobSystemWithBarrier.h>

namespace kagami::physics {

class CoreJobSystem final : public JPH::JobSystemWithBarrier {
public:
    CoreJobSystem(kagami::JobSystem& jobs, JPH::uint maxJobs, JPH::uint maxBarriers);
    CoreJobSystem(const CoreJobSystem&) = delete;
    CoreJobSystem& operator=(const CoreJobSystem&) = delete;
    CoreJobSystem(CoreJobSystem&&) = delete;
    CoreJobSystem& operator=(CoreJobSystem&&) = delete;
    /// Waits for core jobs still holding Jolt jobs.
    ~CoreJobSystem() override;

    /// Runs or waits for every core job still holding a Jolt job.
    void drain();

    [[nodiscard]] int GetMaxConcurrency() const override;
    JPH::JobHandle CreateJob(const char* name, JPH::ColorArg color, const JobFunction& function,
                             JPH::uint32 dependencies) override;
    void CreateJobs(const char* name, JPH::ColorArg color, const JobFunction& function,
                    JPH::JobHandle* jobs, JPH::uint32 count, JPH::uint32 dependencies) override;

protected:
    void QueueJob(Job* job) override;
    void QueueJobs(Job** jobs, JPH::uint count) override;
    void FreeJob(Job* job) override;

private:
    [[nodiscard]] Job* allocate(const char* name, JPH::ColorArg color, const JobFunction& function,
                                JPH::uint32 dependencies);

    kagami::JobSystem* jobs_; ///< Qualified: `JobSystem` alone names Jolt's base here.
    JPH::FixedSizeFreeList<Job> pool_;
    JobCounter inFlight_; ///< Core jobs that still reference a Jolt job.
};

} // namespace kagami::physics
