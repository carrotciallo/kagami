// SPDX-License-Identifier: Apache-2.0
#include <kagami/runtime/schedule.hpp>

#include <algorithm>

namespace kagami::runtime {

void CommandBuffer::apply(Registry& registry) {
    for (const auto& command : commands_) {
        command(registry);
    }
    commands_.clear();
}

void Schedule::add(SystemDesc system) {
    std::uint32_t batch = 0;
    for (std::uint32_t i = 0; i < systems_.size(); ++i) {
        if (systems_[i].access.conflicts(system.access)) {
            batch = std::max(batch, batchOf_[i] + 1);
        }
    }
    const auto index = static_cast<std::uint32_t>(systems_.size());
    systems_.push_back(std::move(system));
    batchOf_.push_back(batch);
    if (batches_.size() <= batch) {
        batches_.resize(batch + 1);
    }
    batches_[batch].push_back(index);
    commands_.resize(systems_.size());
    tasks_.reserve(batches_[batch].size());
    submitted_.reserve(batches_[batch].size());
}

void Schedule::run(Registry& registry, JobSystem* jobs, float tickSeconds) {
    for (const std::vector<std::uint32_t>& batch : batches_) {
        tasks_.clear();
        for (const std::uint32_t system : batch) {
            tasks_.push_back(Task{.schedule = this,
                                  .registry = &registry,
                                  .commands = &commands_[system],
                                  .jobs = jobs,
                                  .system = system,
                                  .tickSeconds = tickSeconds});
        }
        const auto runTask = [](void* data) {
            const Task& task = *static_cast<const Task*>(data);
            const SystemDesc& desc = task.schedule->systems_[task.system];
            SystemContext context(*task.registry, desc.access, *task.commands, task.jobs,
                                  task.tickSeconds);
            desc.run(context);
        };
        if (jobs == nullptr || tasks_.size() == 1) {
            for (Task& task : tasks_) {
                runTask(&task);
            }
            continue;
        }
        submitted_.clear();
        for (Task& task : tasks_) {
            submitted_.push_back(Job{.function = runTask, .userData = &task});
        }
        JobCounter counter;
        jobs->submit(submitted_, counter);
        jobs->wait(counter);
    }
    for (CommandBuffer& buffer : commands_) {
        buffer.apply(registry);
    }
}

} // namespace kagami::runtime
