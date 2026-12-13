// SPDX-License-Identifier: Apache-2.0
#pragma once

// System scheduling with declared read/write sets (Charter §19.1, docs/data_model.md §2).
// A system runs in the earliest batch after every earlier system it conflicts with; systems of
// one batch run in parallel on the core job system. Structural changes go to the system's
// command buffer and are applied after the whole schedule, in registration order. The outcome
// therefore equals serial execution in registration order, independent of thread timing.

#include <kagami/core/assert.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/runtime/ecs.hpp>

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

namespace kagami::runtime {

struct SystemAccess {
    ComponentMask readComponents = 0;
    ComponentMask writeComponents = 0;
    std::uint64_t readResources = 0;
    std::uint64_t writeResources = 0;

    [[nodiscard]] bool conflicts(const SystemAccess& other) const noexcept {
        return (writeComponents & (other.readComponents | other.writeComponents)) != 0 ||
               (other.writeComponents & readComponents) != 0 ||
               (writeResources & (other.readResources | other.writeResources)) != 0 ||
               (other.writeResources & readResources) != 0;
    }
};

/// Deferred structural changes of one system.
class CommandBuffer {
public:
    void push(std::function<void(Registry&)> command) { commands_.push_back(std::move(command)); }
    void apply(Registry& registry);

private:
    std::vector<std::function<void(Registry&)>> commands_;
};

/// What a running system may touch. Accessors assert the declared access in every build.
class SystemContext {
public:
    SystemContext(Registry& registry, const SystemAccess& access, CommandBuffer& commands,
                  JobSystem* jobs, float tickSeconds) noexcept
        : registry_(&registry), access_(&access), commands_(&commands), jobs_(jobs),
          tickSeconds_(tickSeconds) {}

    [[nodiscard]] float tickSeconds() const noexcept { return tickSeconds_; }
    /// Commands may be pushed only from serial system code, never concurrently in eachParallel.
    [[nodiscard]] CommandBuffer& commands() noexcept { return *commands_; }

    /// `f(Entity, T&...)` per entity; `const T` is a read, `T` a write.
    template <typename... T, typename F>
    void each(const F& f) {
        (check<T>(), ...);
        registry_->each<T...>(f);
    }

    /// Same as each(), with chunks distributed over the job system (serial without one).
    template <typename... T, typename F>
    void eachParallel(const F& f) {
        (check<T>(), ...);
        constexpr ComponentMask kRequired = componentMask<T...>();
        const auto body = [&](std::uint32_t begin, std::uint32_t end) {
            registry_->forChunks(kRequired, begin, end, [&](ChunkRef ref) {
                const std::span<const Entity> entities = registry_->chunkEntities(ref);
                const std::tuple<std::span<T>...> columns{registry_->column<T>(ref)...};
                for (std::size_t row = 0; row < entities.size(); ++row) {
                    std::apply([&](auto&... column) { f(entities[row], column[row]...); }, columns);
                }
            });
        };
        const std::uint32_t count = registry_->chunkCount(kRequired);
        if (jobs_ == nullptr) {
            body(0, count);
        } else {
            jobs_->parallelFor(count, 1, body);
        }
    }

    template <typename T>
    [[nodiscard]] T& resource() noexcept {
        using Stored = std::remove_const_t<T>;
        const std::uint64_t bit = std::uint64_t{1} << kResourceId<Stored>;
        KAGAMI_ASSERT(((std::is_const_v<T> ? access_->readResources | access_->writeResources
                                           : access_->writeResources) &
                       bit) != 0,
                      "system touches a resource it did not declare");
        return registry_->resource<Stored>();
    }

private:
    template <typename T>
    void check() const {
        const ComponentMask bit = componentMask<T>();
        const ComponentMask allowed = std::is_const_v<T>
                                          ? access_->readComponents | access_->writeComponents
                                          : access_->writeComponents;
        KAGAMI_ASSERT((allowed & bit) != 0, "system touches a component it did not declare");
    }

    Registry* registry_;
    const SystemAccess* access_;
    CommandBuffer* commands_;
    JobSystem* jobs_;
    float tickSeconds_;
};

struct SystemDesc {
    std::string name;
    SystemAccess access;
    std::function<void(SystemContext&)> run;
};

class Schedule {
public:
    void add(SystemDesc system);
    /// System indices per batch, in execution order.
    [[nodiscard]] std::span<const std::vector<std::uint32_t>> batches() const noexcept {
        return batches_;
    }
    /// Runs every system once. `jobs` may be null (serial).
    void run(Registry& registry, JobSystem* jobs, float tickSeconds);

private:
    struct Task {
        Schedule* schedule;
        Registry* registry;
        CommandBuffer* commands;
        JobSystem* jobs;
        std::uint32_t system;
        float tickSeconds;
    };

    std::vector<SystemDesc> systems_;
    std::vector<std::uint32_t> batchOf_;
    std::vector<std::vector<std::uint32_t>> batches_;
    // run() scratch, sized by add(): a tick allocates nothing here.
    std::vector<CommandBuffer> commands_;
    std::vector<Task> tasks_;
    std::vector<Job> submitted_;
};

} // namespace kagami::runtime
