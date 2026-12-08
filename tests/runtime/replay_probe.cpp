// SPDX-License-Identifier: Apache-2.0
// Phase 5b replay gate (docs/roadmap.md): `record <file> <ticks>` runs a scripted physics session
// (bodies, characters, structural edits, committed and rolled-back transactions) and writes the
// session; `replay <file>` replays it on the job system, fails on the first hash that differs
// from the recording and prints a digest of all hashes. ctest runs replay in three processes
// and requires identical output (Charter §4: same binary, same machine).
#include <kagami/core/hash.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/core/random.hpp>
#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <format>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace runtime = kagami::runtime;
using runtime::Entity;
using runtime::World;

namespace {

[[noreturn]] void die(std::string_view message) {
    static_cast<void>(std::fputs(std::format("replay_probe: {}\n", message).c_str(), stderr));
    std::exit(1); // NOLINT(concurrency-mt-unsafe): single-threaded at this point.
}

template <typename T>
T must(kagami::Result<T> result, std::string_view what) {
    if (!result) {
        die(std::string(what) + ": " + result.error().message);
    }
    return std::move(*result);
}

void must(const kagami::Result<void>& result, std::string_view what) {
    if (!result) {
        die(std::string(what) + ": " + result.error().message);
    }
}

Entity apply(World& world, const runtime::Command& command) {
    return must(world.apply(command), "command").entity;
}

/// The scripted session: a deterministic PRNG drives inputs and edits.
class Script {
public:
    explicit Script(World& world) : world_(&world) {}

    void step(std::uint64_t tick) {
        if (tick == 0) {
            build();
        }
        if (tick % 20 == 0) {
            for (const Entity character : characters_) {
                steer(character);
            }
        }
        if (tick % 300 == 150) {
            spawnDebris();
        }
        if (tick % 700 == 350) {
            reconfigure(pick());
        }
        if (tick % 1100 == 1099) {
            apply(*world_, runtime::SetTransform{.entity = pick(), .transform = above()});
        }
        if (tick % 1800 == 900) {
            rolledBackEdit();
        }
        if (tick % 2400 == 1200) {
            committedEdit();
        }
        // Walkers that leave the ground are brought back.
        for (const Entity character : characters_) {
            if (world_->registry().get<runtime::Transform>(character)->position.y < -20.0) {
                apply(*world_, runtime::SetTransform{.entity = character,
                                                     .transform = {.position = {0.0, 0.5, 0.0}}});
            }
        }
    }

private:
    void build() {
        apply(*world_, runtime::SpawnEntity{
                           .name = "ground",
                           .rigidBody = runtime::RigidBody{.motion = runtime::MotionType::Static,
                                                           .halfExtents = {30.0F, 0.5F, 30.0F}},
                           .transform = {.position = {0.0, -0.5, 0.0}}});
        apply(*world_,
              runtime::SpawnEntity{
                  .name = "sweeper",
                  .spin = runtime::Spin{.axis = {0.0F, 1.0F, 0.0F}, .radiansPerSecond = 0.7F},
                  .rigidBody = runtime::RigidBody{.motion = runtime::MotionType::Kinematic,
                                                  .halfExtents = {8.0F, 0.4F, 0.2F}},
                  .transform = {.position = {0.0, 0.4, 0.0}}});
        // Luau-driven state (Planning Rule 6): a kinematic paddle on a random walk whose
        // heading lives in ScriptState, pushing the debris.
        apply(*world_, runtime::SetScript{.name = "paddle", .source = R"(
function tick(self)
    local s = kagami.get(self, "ScriptState")
    local heading = s.values[1] + (kagami.random() - 0.5) * 0.2
    local t = kagami.get(self, "Transform")
    local x = math.clamp(t.position[1] + math.cos(heading) * 3 * kagami.dt, -8, 8)
    local z = math.clamp(t.position[3] + math.sin(heading) * 3 * kagami.dt, -8, 8)
    kagami.set(self, "Transform", { position = { x, t.position[2], z } })
    s.values[1] = heading
    s.values[2] = s.values[2] + 1
    kagami.set(self, "ScriptState", s)
end
)"});
        runtime::Script paddle;
        std::ranges::copy(std::string_view("paddle"), paddle.name.begin());
        apply(*world_, runtime::SpawnEntity{
                           .name = "paddle",
                           .rigidBody = runtime::RigidBody{.motion = runtime::MotionType::Kinematic,
                                                           .halfExtents = {1.0F, 0.3F, 0.3F}},
                           .script = paddle,
                           .scriptState = runtime::ScriptState{},
                           .transform = {.position = {0.0, 0.3, -4.0}}});
        for (int i = 0; i < 24; ++i) {
            debris_.push_back(apply(*world_, body(above())));
        }
        for (int i = 0; i < 4; ++i) {
            characters_.push_back(apply(
                *world_,
                runtime::SpawnEntity{.name = "walker",
                                     .character = runtime::Character{},
                                     .transform = {.position = {-10.0 + (6.0 * i), 0.0, 10.0}}}));
        }
    }

    /// A random drop point over the ground (one draw per statement: a fixed sequence).
    [[nodiscard]] runtime::Transform above() {
        const double x = (rng_.nextDouble01() * 16.0) - 8.0;
        const double y = 4.0 + (rng_.nextDouble01() * 4.0);
        const double z = (rng_.nextDouble01() * 16.0) - 8.0;
        return {.position = {x, y, z}};
    }

    [[nodiscard]] runtime::SpawnEntity body(const runtime::Transform& transform) {
        const bool sphere = rng_.nextBounded(3) == 0;
        return runtime::SpawnEntity{
            .name = "debris",
            .rigidBody =
                runtime::RigidBody{.shape = sphere ? runtime::ShapeKind::Sphere
                                                   : runtime::ShapeKind::Box,
                                   .halfExtents = {0.2F + (0.4F * rng_.nextFloat01()), 0.3F,
                                                   0.2F + (0.4F * rng_.nextFloat01())},
                                   .radius = 0.2F + (0.3F * rng_.nextFloat01()),
                                   .restitution = 0.3F * rng_.nextFloat01()},
            .transform = transform};
    }

    [[nodiscard]] Entity pick() {
        return debris_[rng_.nextBounded(static_cast<std::uint32_t>(debris_.size()))];
    }

    void steer(Entity character) {
        const auto speed = [this] { return (rng_.nextFloat01() * 6.0F) - 3.0F; };
        const float x = speed();
        const float z = speed();
        apply(*world_, runtime::SetCharacterInput{
                           .entity = character,
                           .input = {.velocity = {x, 0.0F, z},
                                     .jumpSpeed = rng_.nextBounded(5) == 0 ? 5.0F : 0.0F}});
    }

    void spawnDebris() {
        debris_.push_back(apply(*world_, body(above())));
        if (debris_.size() > 30) {
            apply(*world_, runtime::RemoveEntity{.entity = debris_.front()});
            debris_.pop_front();
        }
    }

    void reconfigure(Entity entity) {
        runtime::RigidBody changed = *world_->registry().get<runtime::RigidBody>(entity);
        changed.friction = rng_.nextFloat01();
        changed.restitution = 0.5F * rng_.nextFloat01();
        changed.shape =
            rng_.nextBounded(2) == 0 ? runtime::ShapeKind::Capsule : runtime::ShapeKind::Box;
        apply(*world_, runtime::SetRigidBody{.entity = entity, .body = changed});
    }

    /// Structural edits inside a transaction that is rolled back: the session hashes afterwards
    /// only match the replay (which never sees them) if rollback is exact.
    void rolledBackEdit() {
        must(world_->begin(), "begin");
        apply(*world_, body(above()));
        apply(*world_, runtime::RemoveEntity{.entity = debris_.front()});
        reconfigure(debris_.back());
        apply(*world_, runtime::SetTransform{.entity = characters_[0],
                                             .transform = {.position = {3.0, 6.0, 3.0}}});
        steer(characters_[1]);
        must(world_->rollback(), "rollback");
    }

    void committedEdit() {
        must(world_->begin(), "begin");
        const std::size_t victim = rng_.nextBounded(static_cast<std::uint32_t>(debris_.size()));
        apply(*world_, runtime::RemoveEntity{.entity = debris_[victim]});
        debris_.erase(debris_.begin() + static_cast<std::ptrdiff_t>(victim));
        debris_.push_back(apply(*world_, body(above())));
        must(world_->commit(), "commit");
    }

    World* world_;
    kagami::Pcg32 rng_{0x5B5B5B5BULL, 7};
    std::deque<Entity> debris_;
    std::vector<Entity> characters_;
};

void printDigest(std::span<const std::uint64_t> hashes) {
    const std::string line = std::format("ticks={} digest={:016x} last={:016x}\n", hashes.size(),
                                         kagami::hash64(std::as_bytes(hashes)), hashes.back());
    static_cast<void>(std::fputs(line.c_str(), stdout));
}

int record(const std::string& path, std::uint64_t ticks) {
    World world = must(World::create(runtime::Registry{}), "World::create");
    runtime::Session session{.start = world.snapshot()};
    session.hashes.reserve(ticks);
    Script script(world);
    for (std::uint64_t tick = 0; tick < ticks; ++tick) {
        script.step(tick);
        world.tick();
        session.hashes.push_back(world.stateHash());
    }
    if (!world.scriptErrors().empty()) {
        die("script error: " + world.scriptErrors().front().message);
    }
    session.journal = world.journal();
    const std::vector<std::byte> bytes = runtime::writeSession(session);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(bytes.data()), // NOLINT: byte buffer to ostream
               static_cast<std::streamsize>(bytes.size()));
    if (!file) {
        die("cannot write " + path);
    }
    printDigest(session.hashes);
    return 0;
}

int replay(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    const std::vector<char> text{std::istreambuf_iterator<char>(file), {}};
    if (text.empty()) {
        die("cannot read " + path);
    }
    const runtime::Session session =
        must(runtime::readSession(std::as_bytes(std::span(text))), "readSession");
    if (session.hashes.empty()) {
        die("session has no ticks");
    }
    const auto jobs = must(kagami::JobSystem::create({.workerCount = 4}), "JobSystem::create");
    const std::vector<std::uint64_t> hashes = must(
        World::replay(session.start, session.journal, session.hashes.size(), jobs.get()), "replay");
    for (std::size_t i = 0; i < hashes.size(); ++i) {
        if (hashes[i] != session.hashes[i]) {
            die(std::format("tick {}: replayed hash {:016x} != recorded {:016x}", i, hashes[i],
                            session.hashes[i]));
        }
    }
    printDigest(hashes);
    return 0;
}

int run(std::span<const std::string_view> args) {
    if (args.size() == 3 && args[0] == "record") {
        const std::uint64_t ticks = std::stoull(std::string(args[2]));
        if (ticks == 0) {
            die("record needs at least one tick");
        }
        return record(std::string(args[1]), ticks);
    }
    if (args.size() == 2 && args[0] == "replay") {
        return replay(std::string(args[1]));
    }
    static_cast<void>(
        std::fputs("usage: replay_probe record <file> <ticks> | replay <file>\n", stderr));
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    // The standard library may throw (bad tick count, allocation); this tool reports and exits.
    try {
        const std::vector<std::string_view> args(argv + 1, argv + argc); // NOLINT: argv bounds
        return run(args);
    } catch (const std::exception& error) {
        static_cast<void>(std::fputs(error.what(), stderr)); // Best effort while failing.
        return 1;
    }
}
