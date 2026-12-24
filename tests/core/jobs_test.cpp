// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/jobs.hpp>

#include <doctest/doctest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace {

std::unique_ptr<kagami::JobSystem> makeSystem(std::uint32_t workers, std::uint32_t capacity) {
    auto system = kagami::JobSystem::create({.workerCount = workers, .queueCapacity = capacity});
    REQUIRE(system.has_value());
    return std::move(*system);
}

void increment(void* data) {
    static_cast<std::atomic<std::uint32_t>*>(data)->fetch_add(1, std::memory_order_relaxed);
}

struct FanOut {
    kagami::JobSystem* system = nullptr;
    std::atomic<std::uint32_t>* total = nullptr;
};

/// A job that submits children and waits for them from inside a worker.
void fanOut(void* data) {
    const auto& ctx = *static_cast<FanOut*>(data);
    std::array<kagami::Job, 16> children{};
    children.fill(kagami::Job{&increment, ctx.total});
    kagami::JobCounter counter;
    ctx.system->submit(children, counter);
    ctx.system->wait(counter);
}

} // namespace

TEST_CASE("JobSystem rejects out-of-range worker counts") {
    const auto system = kagami::JobSystem::create(kagami::JobSystemDesc{.workerCount = UINT32_MAX});
    REQUIRE_FALSE(system.has_value());
    CHECK((system.error().code == kagami::ErrorCode::InvalidArgument));
}

TEST_CASE("JobSystem runs every submitted job") {
    auto system = makeSystem(4, 1024);
    std::atomic<std::uint32_t> total{0};
    std::vector<kagami::Job> jobs(1000, kagami::Job{&increment, &total});
    kagami::JobCounter counter;
    system->submit(jobs, counter);
    system->wait(counter);
    CHECK(counter.isDone());
    CHECK(total.load() == 1000);
}

TEST_CASE("Jobs may submit and wait on nested jobs") {
    auto system = makeSystem(3, 256);
    std::atomic<std::uint32_t> total{0};
    FanOut ctx{system.get(), &total};
    std::vector<kagami::Job> parents(64, kagami::Job{&fanOut, &ctx});
    kagami::JobCounter counter;
    system->submit(parents, counter);
    system->wait(counter);
    CHECK(total.load() == 64 * 16);
}

TEST_CASE("A full queue runs jobs inline instead of dropping them") {
    auto system = makeSystem(1, 2);
    std::atomic<std::uint32_t> total{0};
    std::vector<kagami::Job> jobs(100, kagami::Job{&increment, &total});
    kagami::JobCounter counter;
    system->submit(jobs, counter);
    system->wait(counter);
    CHECK(total.load() == 100);
}

TEST_CASE("parallelFor covers the range exactly once") {
    auto system = makeSystem(0, 4096);
    constexpr std::uint32_t kCount = 100'003;
    std::vector<std::atomic<std::uint8_t>> visits(kCount);
    system->parallelFor(kCount, 97, [&visits](std::uint32_t begin, std::uint32_t end) {
        for (std::uint32_t i = begin; i < end; ++i) {
            visits[i].fetch_add(1, std::memory_order_relaxed);
        }
    });
    std::uint32_t wrong = 0;
    for (const auto& v : visits) {
        wrong += v.load() == 1 ? 0U : 1U;
    }
    CHECK(wrong == 0);
}

TEST_CASE("A wait runs no background job but its own") {
    auto system = makeSystem(1, 64);
    // Keeps the only worker busy, so that every other job runs on the thread that waits.
    struct Gate {
        std::atomic<bool> started{false};
        std::atomic<bool> release{false};
    } gate;
    kagami::JobCounter busy;
    const kagami::Job block{.function =
                                [](void* data) {
                                    auto& g = *static_cast<Gate*>(data);
                                    g.started.store(true);
                                    g.release.wait(false);
                                },
                            .userData = &gate};
    system->submitBackground(block, busy);
    while (!gate.started.load()) {
        std::this_thread::yield();
    }

    std::atomic<std::uint32_t> other{0};
    std::atomic<std::uint32_t> awaited{0};
    std::atomic<std::uint32_t> frame{0};
    std::array<kagami::JobCounter, 3> counters;
    system->submitBackground({&increment, &other}, counters[0]);
    system->submitBackground({&increment, &awaited}, counters[1]);
    const kagami::Job tick{&increment, &frame};
    system->submit({&tick, 1}, counters[2]);
    system->wait(counters[2]);
    system->parallelFor(100, 1, [&frame](std::uint32_t, std::uint32_t) { ++frame; });
    CHECK(frame.load() == 101);
    CHECK(awaited.load() == 0);
    system->wait(counters[1]);
    CHECK(awaited.load() == 1);
    CHECK(other.load() == 0);

    gate.release.store(true);
    gate.release.notify_all();
    system->wait(busy);
    system->wait(counters[0]);
    CHECK(other.load() == 1);
}

TEST_CASE("A single worker finishes the background jobs that its own job waits for") {
    auto system = makeSystem(1, 64);
    struct Context {
        kagami::JobSystem* system;
        std::atomic<std::uint32_t> total{0};
    } context{system.get()};
    kagami::JobCounter counter;
    const kagami::Job outer{.function =
                                [](void* data) {
                                    auto& c = *static_cast<Context*>(data);
                                    kagami::JobCounter inner;
                                    for (int i = 0; i < 3; ++i) {
                                        c.system->submitBackground({&increment, &c.total}, inner);
                                    }
                                    c.system->wait(inner);
                                },
                            .userData = &context};
    system->submitBackground(outer, counter);
    while (!counter.isDone()) {
        std::this_thread::yield();
    }
    CHECK(context.total.load() == 3);
}

TEST_CASE("Stress: concurrent submitters, nested waits and repeated pool lifetimes") {
    for (int round = 0; round < 20; ++round) {
        auto system = makeSystem(4, 64);
        std::atomic<std::uint32_t> total{0};
        FanOut ctx{system.get(), &total};
        std::array<kagami::JobCounter, 4> counters;
        {
            // Several external threads contend on the injection path at the same time.
            std::array<std::jthread, 4> submitters;
            for (std::size_t i = 0; i < submitters.size(); ++i) {
                submitters[i] = std::jthread([&system, &ctx, &counter = counters[i]] {
                    std::array<kagami::Job, 32> parents{};
                    parents.fill(kagami::Job{&fanOut, &ctx});
                    system->submit(parents, counter);
                });
            }
        }
        for (auto& counter : counters) {
            system->wait(counter);
        }
        REQUIRE(total.load() == 4U * 32U * 16U);
    }
}
