// SPDX-License-Identifier: Apache-2.0
// Step benchmark (P-perf of docs/physics.md §9): 1,000 dynamic boxes, kept awake, and 100 walking
// characters on a cooked mesh. Two equal worlds take every step in turn, one of which reports the
// contacts of all bodies, so that both meet the same load and the same noise of the machine. Fails
// when the events change the simulation.
//
// Usage: kagami_physics_bench [workers] [ticks]
//
// This is a measurement tool, not a gate: no wall-clock threshold is checked. Use a release build.
#include <kagami/core/assert.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/core/random.hpp>
#include <kagami/physics/collider.hpp>
#include <kagami/physics/world.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace physics = kagami::physics;
using kagami::Vec3;

namespace {

constexpr float kDt = 1.0F / 60.0F;
constexpr std::uint32_t kBoxes = 1000;
constexpr std::uint32_t kCharacters = 100;
/// Until the boxes have landed.
constexpr int kWarmup = 180;

[[noreturn]] void die(std::string_view message) {
    std::println(stderr, "physics_bench: {}", message);
    std::exit(1); // NOLINT(concurrency-mt-unsafe): single-threaded at this point.
}

template <typename T>
T must(kagami::Result<T> result) {
    if (!result) {
        die(result.error().message);
    }
    return std::move(*result);
}

/// 64 x 64 squares of 0.75 m, gently rolling.
physics::Collider ground() {
    constexpr std::uint32_t kSide = 64;
    std::vector<Vec3> corners;
    std::vector<std::uint32_t> indices;
    for (std::uint32_t z = 0; z <= kSide; ++z) {
        for (std::uint32_t x = 0; x <= kSide; ++x) {
            const float px = (static_cast<float>(x) - 32.0F) * 0.75F;
            const float pz = (static_cast<float>(z) - 32.0F) * 0.75F;
            corners.push_back({px, 0.2F * std::sin(px * 0.5F) * std::cos(pz * 0.5F), pz});
            if (x < kSide && z < kSide) {
                const std::uint32_t i = (z * (kSide + 1)) + x;
                const std::uint32_t below = i + kSide + 1;
                for (const std::uint32_t corner : {i, below, below + 1, i, below + 1, i + 1}) {
                    indices.push_back(corner);
                }
            }
        }
    }
    const std::vector<std::uint32_t> slots(indices.size() / 3, 0);
    const auto cooked = must(physics::cookMeshCollider(corners, indices, slots, 1));
    const std::array<std::optional<physics::Surface>, 1> surfaces{};
    return must(physics::Collider::load(cooked.stream, surfaces));
}

struct Scene {
    physics::World world;
    std::vector<physics::BodyId> boxes;
    std::vector<physics::CharacterId> characters;
    std::vector<double> milliseconds;
    std::size_t events = 0;

    Scene(const physics::Collider& mesh, kagami::JobSystem* jobs, bool report)
        : world(must(physics::World::create({}, jobs))) {
        std::uint64_t user = 1;
        static_cast<void>(
            must(world.addBody({.shape = {.type = physics::ShapeType::Collider, .collider = &mesh},
                                .motion = physics::Motion::Static,
                                .user = user++})));
        kagami::Pcg32 random(17, 5);
        for (std::uint32_t i = 0; i < kBoxes; ++i) {
            // Columns of ten.
            const double x = (static_cast<double>(i % 10) * 1.1) - 5.0;
            const double z = (static_cast<double>(i / 10 % 10) * 1.1) - 5.0;
            const std::uint32_t layer = i / 100;
            const double jitter = random.nextDouble01() * 0.3;
            boxes.push_back(must(
                world.addBody({.shape = {.halfExtents = {0.3F, 0.2F, 0.25F}},
                               .pose = {.position = {x + jitter, 1.0 + (0.6 * layer), z - jitter}},
                               .user = user++,
                               .reportContacts = report})));
        }
        for (std::uint32_t i = 0; i < kCharacters; ++i) {
            const double angle = 0.0628318 * i;
            characters.push_back(must(world.addCharacter(
                {.pose = {.position = {12.0 * std::cos(angle), 1.0, 12.0 * std::sin(angle)}},
                 .user = user++,
                 .reportContacts = report})));
        }
    }

    void step(int tick) {
        std::vector<physics::CharacterMove> moves;
        for (std::uint32_t i = 0; i < kCharacters; ++i) {
            // Through the boxes and back.
            const float angle = 0.0628318F * static_cast<float>(i);
            const float speed = tick / 240 % 2 == 0 ? -4.0F : 4.0F;
            moves.push_back({.id = characters[i],
                             .velocity = {speed * std::cos(angle), 0.0F, speed * std::sin(angle)}});
        }
        if (tick % 30 == 0) {
            kagami::Pcg32 random(static_cast<std::uint64_t>(tick), 3);
            for (const physics::BodyId box : boxes) {
                const float x = random.nextFloat01() - 0.5F;
                const float z = random.nextFloat01() - 0.5F;
                world.addImpulse(box, {200.0F * x, 100.0F, 200.0F * z});
            }
        }
        const auto start = std::chrono::steady_clock::now();
        KAGAMI_ASSERT(world.step(kDt, moves).has_value(), "benchmark step overflowed");
        const std::chrono::duration<double, std::milli> spent =
            std::chrono::steady_clock::now() - start;
        if (tick >= kWarmup) {
            milliseconds.push_back(spent.count());
            events += world.contacts().size();
        }
    }
};

double quantile(std::vector<double> values, double q) {
    std::ranges::sort(values);
    return values[static_cast<std::size_t>(q * static_cast<double>(values.size() - 1))];
}

double mean(std::span<const double> values) {
    double sum = 0.0;
    for (const double value : values) {
        sum += value;
    }
    return sum / static_cast<double>(values.size());
}

void run(std::uint32_t workers, int ticks) {
    const auto jobs = workers > 0 ? must(kagami::JobSystem::create({.workerCount = workers}))
                                  : std::unique_ptr<kagami::JobSystem>{};
    const physics::Collider mesh = ground();
    Scene quiet(mesh, jobs.get(), false);
    Scene loud(mesh, jobs.get(), true);
    for (int tick = 0; tick < kWarmup + ticks; ++tick) {
        Scene& first = tick % 2 == 0 ? quiet : loud;
        Scene& second = tick % 2 == 0 ? loud : quiet;
        first.step(tick);
        second.step(tick);
    }
    for (std::uint32_t i = 0; i < kBoxes; ++i) {
        const physics::BodyState a = quiet.world.bodyState(quiet.boxes[i]);
        const physics::BodyState b = loud.world.bodyState(loud.boxes[i]);
        if (a.pose.position != b.pose.position || a.linearVelocity != b.linearVelocity) {
            die("reporting contacts changed the simulation");
        }
    }
    const auto line = [](std::string_view name, const Scene& scene) {
        std::println("{:<11} median {:.3f} ms, mean {:.3f} ms, p95 {:.3f} ms, {} events per step",
                     name, quantile(scene.milliseconds, 0.5), mean(scene.milliseconds),
                     quantile(scene.milliseconds, 0.95), scene.events / scene.milliseconds.size());
    };
    std::println("{} workers, {} steps", workers, ticks);
    line("no events", quiet);
    line("events", loud);
    std::println("events add {:.1f} % (mean {:.1f} %)",
                 100.0 *
                     ((quantile(loud.milliseconds, 0.5) / quantile(quiet.milliseconds, 0.5)) - 1),
                 100.0 * ((mean(loud.milliseconds) / mean(quiet.milliseconds)) - 1));
}

} // namespace

int main(int argc, char** argv) {
    // The standard library may throw (bad arguments, allocation); this tool reports and exits.
    try {
        const std::vector<std::string> args(argv + 1, argv + argc); // NOLINT: argv bounds
        const int workers = args.empty() ? 4 : std::stoi(args[0]);
        const int ticks = args.size() < 2 ? 1200 : std::stoi(args[1]);
        if (workers < 0 || ticks < 1) {
            die("needs workers >= 0 and ticks >= 1");
        }
        run(static_cast<std::uint32_t>(workers), ticks);
    } catch (const std::exception& error) {
        static_cast<void>(std::fputs(error.what(), stderr)); // Best effort while failing.
        return 1;
    }
    return 0;
}
