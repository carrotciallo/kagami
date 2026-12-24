// SPDX-License-Identifier: Apache-2.0
// Replay gate (docs/roadmap.md, Phase 5b; P-replay of docs/physics.md §9): `record <file> <ticks>`
// runs a scripted physics session (bodies, characters, structural edits, committed and rolled-back
// transactions, an animation graph and the course of replay_course.hpp) and writes it, together
// with a session of its last tenth that starts from a snapshot (<file>.tail) and the collision
// assets (<file>.assets). `replay <file>` replays both sessions on the job system, fails on the
// first hash that differs from the recording and prints a digest of all hashes. ctest runs replay
// in three processes and requires identical output (Charter §4: same binary, same machine).
#include "collision_fixture.hpp"
#include "replay_course.hpp"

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
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace runtime = kagami::runtime;
using kagami::test::apply;
using kagami::test::die;
using kagami::test::must;
using runtime::Entity;
using runtime::World;

namespace {

/// The scripted session: a deterministic PRNG drives inputs and edits.
class Script {
public:
    explicit Script(World& world) : world_(&world), course_(world) {}

    /// Aborts unless the session did what it is there for.
    void finish() const {
        course_.finish();
        if (world_->registry().get<runtime::ScriptState>(dancer_)->values[0] == 0.0) {
            die("the dancer made no step");
        }
    }

    void step(std::uint64_t tick) {
        if (tick == 0) {
            build();
        }
        course_.step(tick);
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
    if s.values[2] % 60 == 0 then
        kagami.set(self, "AudioSource", { time = 0, pitch = 1 + s.values[1] % 1 })
        kagami.play_sound("00000000-0000-0000-0000-000000000001", { position = t.position })
        kagami.mix({ music = kagami.random(), duck = kagami.random() })
        kagami.music("00000000-0000-0000-0000-000000000002", if kagami.random() < 0.5 then "a" else "b")
    end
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
                           .audioSource = runtime::AudioSource{},
                           .transform = {.position = {0.0, 0.3, -4.0}}});
        // Prefabs, messages and teleports: it keeps the last 8 pairs of crates.
        apply(*world_, runtime::SetScript{.name = "spawner",
                                          .source = std::format(R"(
function event(self, event)
    local s = kagami.get(self, "ScriptState")
    local slot = event.value + 1
    if s.values[slot] ~= 0 then
        kagami.remove(s.values[slot])
        kagami.remove(kagami.find("partner"))
        kagami.remove(kagami.find("bolt"))
    end
    s.values[slot] = kagami.spawn("{}", {{
        position = {{ kagami.random() * 10 - 5, 6, kagami.random() * 10 - 5 }}, name = "pair" }})
    kagami.set(self, "ScriptState", s)
    kagami.send(self, "next", {{ value = (event.value + 1) % 8, delay = 0.3 + kagami.random() }})
    kagami.send(self, "never", {{ delay = 100 }})
    kagami.cancel(self, "never")
end
function tick(self)
    if kagami.tick() == 0 then kagami.send(self, "next") end
    local pair = kagami.find("pair")
    if pair and kagami.random() < 0.01 then
        kagami.teleport(pair, {{ position = {{ 0, 5, 0 }} }})
    end
end
)",
                                                                toString(kagami::test::kCrates))});
        runtime::Script spawner;
        std::ranges::copy(std::string_view("spawner"), spawner.name.begin());
        apply(*world_, runtime::SpawnEntity{.name = "spawner",
                                            .script = spawner,
                                            .scriptState = runtime::ScriptState{}});
        buildDancer();
        buildAgents();
        for (int i = 0; i < 24; ++i) {
            debris_.push_back(apply(*world_, body(above())));
        }
        for (int i = 0; i < 4; ++i) {
            characters_.push_back(apply(
                *world_,
                runtime::SpawnEntity{
                    .name = "walker",
                    .character = runtime::Character{},
                    .animator = runtime::Animator{.speed = 0.5F + (0.25F * static_cast<float>(i))},
                    .transform = {.position = {-10.0 + (6.0 * i), 0.0, 10.0}}}));
        }
    }

    /// A character that its clips move, by a graph whose parameters change at every step.
    void buildDancer() {
        apply(*world_, runtime::SetScript{.name = "dancer", .source = R"(
function event(self, event)
    if event.kind ~= "animation" then return end
    local s = kagami.get(self, "ScriptState")
    s.values[1] += 1
    kagami.set(self, "ScriptState", s)
    kagami.animate(self, { speed = kagami.random() * 4, angry = kagami.random() * 2.4 - 1.2 })
end
function tick(self)
    if kagami.tick() % 90 == 0 then kagami.animate(self, { speed = 2, angry = 0 }) end
    local p = kagami.get(self, "Transform").position
    if math.abs(p[1]) > 12 or math.abs(p[3]) > 12 then
        kagami.teleport(self, { position = { 0, 1, 0 } })
    end
end
)"});
        runtime::Script script;
        std::ranges::copy(std::string_view("dancer"), script.name.begin());
        dancer_ =
            apply(*world_,
                  runtime::SpawnEntity{.name = "dancer",
                                       .model = kagami::test::kWalker,
                                       .character = runtime::Character{},
                                       .script = script,
                                       .scriptState = runtime::ScriptState{},
                                       .animationGraph = runtime::AnimationGraph{
                                           .graph = kagami::test::kLocomotion, .rootMotion = 1}});
        film();
    }

    /// A rig that follows the dancer and a sequence that starts again 3 s after it ended.
    void film() {
        apply(*world_, runtime::SetScript{.name = "projector", .source = R"(
            function event(self, event)
                if event.name == "ended" then
                    kagami.send(self, "again", {delay = 3})
                else
                    kagami.set(self, "Sequence", {time = 0, playing = 1})
                end
            end)"});
        apply(*world_, runtime::SpawnEntity{.name = "follower",
                                            .virtualCamera = runtime::VirtualCamera{},
                                            .cameraRig = runtime::CameraRig{.target = dancer_}});
        apply(*world_, runtime::SpawnEntity{.name = "still",
                                            .virtualCamera = runtime::VirtualCamera{.active = 0}});
        runtime::Script script;
        std::ranges::copy(std::string_view("projector"), script.name.begin());
        apply(*world_,
              runtime::SpawnEntity{.name = "projector",
                                   .script = script,
                                   .sequence = runtime::Sequence{.asset = kagami::test::kReel}});
    }

    /// Agents that walk to a new place when they are at the last one, around a gate that turns.
    void buildAgents() {
        apply(*world_, runtime::SetNavigation{{.boundsMin = {-30.0, -1.0, -30.0},
                                               .boundsMax = {30.0, 5.0, 30.0},
                                               .active = 1}});
        apply(*world_, runtime::SetScript{.name = "wanderer", .source = R"(
            function tick(self)
                local agent = kagami.get(self, "NavAgent")
                local walking = agent.active == 1 and agent.status == "Moving"
                if walking and kagami.tick() % 400 ~= 0 then return end
                local goal = { kagami.random() * 40 - 20, 0, kagami.random() * 40 - 20 }
                local from = kagami.get(self, "Transform").position
                local points, reached = kagami.find_path(from, goal)
                if not points then
                    kagami.teleport(self, { position = { 0, 0.5, 15 } })
                elseif reached then
                    kagami.set(self, "NavAgent", { active = 1, goal = goal, speed = 1 + #points })
                end
            end)"});
        apply(*world_, runtime::SetScript{.name = "gate", .source = R"(
            function tick(self)
                if kagami.tick() % 150 ~= 0 then return end
                local half = kagami.random() * 3
                kagami.set(self, "Transform", { rotation = { 0, math.sin(half), 0, math.cos(half) } })
                kagami.set(self, "NavBlocker", { active = kagami.random() < 0.8 and 1 or 0 })
            end)"});
        runtime::Script wanderer;
        std::ranges::copy(std::string_view("wanderer"), wanderer.name.begin());
        runtime::Script gate;
        std::ranges::copy(std::string_view("gate"), gate.name.begin());
        for (int i = 0; i < 3; ++i) {
            apply(*world_,
                  runtime::SpawnEntity{.name = "wanderer",
                                       .character = runtime::Character{},
                                       .script = wanderer,
                                       .navAgent = runtime::NavAgent{},
                                       .transform = {.position = {-4.0 + (4.0 * i), 0.0, 15.0}}});
        }
        apply(*world_, runtime::SpawnEntity{
                           .name = "gate",
                           .script = gate,
                           .navBlocker = runtime::NavBlocker{.halfExtents = {8.0F, 1.0F, 0.2F}},
                           .transform = {.position = {0.0, 1.0, 8.0}}});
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
        const float jumpSpeed = rng_.nextBounded(5) == 0 ? 5.0F : 0.0F;
        const float halfHeight = rng_.nextBounded(3) == 0 ? 0.25F : 0.0F; // Crouches.
        apply(*world_, runtime::SetCharacterInput{.entity = character,
                                                  .input = {.velocity = {x, 0.0F, z},
                                                            .jumpSpeed = jumpSpeed,
                                                            .facing = {x, 0.0F, z},
                                                            .halfHeight = halfHeight}});
        if (jumpSpeed > 0.0F) {
            runtime::Animator animator = *world_->registry().get<runtime::Animator>(character);
            std::ranges::copy(std::string_view("jump"), animator.clip.begin());
            animator.time = 0.0;
            apply(*world_, runtime::SetAnimator{.entity = character, .animator = animator});
        }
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
        course_.edit();
        must(world_->rollback(), "rollback");
    }

    void committedEdit() {
        must(world_->begin(), "begin");
        const std::size_t victim = rng_.nextBounded(static_cast<std::uint32_t>(debris_.size()));
        apply(*world_, runtime::RemoveEntity{.entity = debris_[victim]});
        debris_.erase(debris_.begin() + static_cast<std::ptrdiff_t>(victim));
        debris_.push_back(apply(*world_, body(above())));
        course_.edit();
        must(world_->commit(), "commit");
        course_.committed();
    }

    World* world_;
    kagami::test::ReplayCourse course_;
    kagami::Pcg32 rng_{0x5B5B5B5BULL, 7};
    std::deque<Entity> debris_;
    Entity dancer_;
    std::vector<Entity> characters_;
};

void printDigest(std::span<const std::uint64_t> hashes) {
    const std::string line = std::format("ticks={} digest={:016x} last={:016x}\n", hashes.size(),
                                         kagami::hash64(std::as_bytes(hashes)), hashes.back());
    static_cast<void>(std::fputs(line.c_str(), stdout));
}

std::string assetsOf(const std::string& session) {
    return session + ".assets";
}

std::string tailOf(const std::string& session) {
    return session + ".tail";
}

void writeFile(const std::string& path, const runtime::Session& session) {
    const std::vector<std::byte> bytes = runtime::writeSession(session);
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(bytes.data()), // NOLINT: byte buffer to ostream
               static_cast<std::streamsize>(bytes.size()));
    if (!file) {
        die("cannot write " + path);
    }
}

int record(const std::string& path, std::uint64_t ticks) {
    std::filesystem::create_directories(assetsOf(path));
    const auto library = kagami::test::CollisionAssets(assetsOf(path)).open();
    World world = must(World::create(runtime::Registry{}, nullptr, library.get()), "World::create");
    world.setJournaling(true);
    runtime::Session session{.start = world.snapshot()};
    runtime::Session tail;
    session.hashes.reserve(ticks);
    Script script(world);
    const std::uint64_t tailStart = ticks - (ticks / 10);
    for (std::uint64_t tick = 0; tick < ticks; ++tick) {
        if (tick == tailStart) {
            tail.start = world.snapshot();
        }
        script.step(tick);
        world.tick();
        session.hashes.push_back(world.stateHash());
    }
    if (!world.scriptErrors().empty()) {
        die("script error: " + world.scriptErrors().front().message);
    }
    script.finish();
    session.journal = world.journal();
    writeFile(path, session);
    tail.journal = world.journal();
    tail.hashes.assign(session.hashes.begin() + static_cast<std::ptrdiff_t>(tailStart),
                       session.hashes.end());
    writeFile(tailOf(path), tail);
    printDigest(session.hashes);
    return 0;
}

void replaySession(const std::string& path, kagami::JobSystem& jobs,
                   runtime::SimulationLibrary& library) {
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
    const std::vector<std::uint64_t> hashes =
        must(World::replay(session.start, session.journal, session.hashes.size(), &jobs, &library),
             "replay");
    for (std::size_t i = 0; i < hashes.size(); ++i) {
        if (hashes[i] != session.hashes[i]) {
            die(std::format("tick {}: replayed hash {:016x} != recorded {:016x}",
                            session.start.tick + i, hashes[i], session.hashes[i]));
        }
    }
    printDigest(hashes);
}

int replay(const std::string& path) {
    const auto jobs = must(kagami::JobSystem::create({.workerCount = 4}), "JobSystem::create");
    runtime::SimulationLibrary library =
        must(runtime::SimulationLibrary::open(assetsOf(path)), "SimulationLibrary::open");
    replaySession(path, *jobs, library);
    replaySession(tailOf(path), *jobs, library);
    return 0;
}

int run(std::span<const std::string_view> args) {
    if (args.size() == 3 && args[0] == "record") {
        const std::uint64_t ticks = std::stoull(std::string(args[2]));
        if (ticks < 10) {
            die("record needs at least ten ticks");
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
