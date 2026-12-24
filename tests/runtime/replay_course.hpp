// SPDX-License-Identifier: Apache-2.0
#pragma once

// The part of the replay probe that exercises Phase 8b (docs/physics.md): cooked colliders and
// physics materials, a sensor, contact events, sweeping bodies, joints with script-driven motors,
// characters that meet each other, and script queries and impulses.

#include "collision_fixture.hpp"

#include <kagami/core/random.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::test {

[[noreturn]] inline void die(std::string_view message) {
    static_cast<void>(std::fputs(std::format("replay_probe: {}\n", message).c_str(), stderr));
    std::exit(1); // NOLINT(concurrency-mt-unsafe): single-threaded at this point.
}

template <typename T>
T must(Result<T> result, std::string_view what) {
    if (!result) {
        die(std::string(what) + ": " + result.error().message);
    }
    return std::move(*result);
}

inline void must(const Result<void>& result, std::string_view what) {
    if (!result) {
        die(std::string(what) + ": " + result.error().message);
    }
}

template <typename C>
inline runtime::Entity apply(runtime::World& world, const C& command) {
    return must(world.apply(command), "command").entity;
}

class ReplayCourse {
public:
    explicit ReplayCourse(runtime::World& world) : world_(&world) {}

    void step(std::uint64_t tick) {
        if (tick == 0) {
            build();
        }
        if (tick % 120 == 0) {
            place(bullet_, kMuzzle);
        }
        if (tick % 200 == 100) {
            place(hulls_[rng_.nextBounded(static_cast<std::uint32_t>(hulls_.size()))],
                  aboveSheet());
        }
        if (tick % 900 == 450) {
            edit();
        }
        if (tick % 1500 == 750) {
            cut();
        }
        if (tick % 1500 == 1000) {
            relink();
        }
        // The guards look for the edge of the ground, but can be pushed over it.
        for (const runtime::Entity guard : guards_) {
            if (world_->registry().get<runtime::Transform>(guard)->position.y < -5.0) {
                place(guard, {-12.0, 0.5, -10.0});
            }
        }
        doorOpened_ = doorOpened_ || positionOf(door_).z < kHinge.z - 0.25;
        riderRode_ = riderRode_ || (positionOf(rider_).y > 1.0 && positionOf(rider_).x > 15.5);
    }

    /// One edit of every kind that the phase added. The caller may roll it back.
    void edit() {
        runtime::Joint hinge = *world_->registry().get<runtime::Joint>(hinge_);
        hinge.limitMax = 1.0F + rng_.nextFloat01();
        apply(*world_, runtime::SetJoint{.entity = hinge_, .joint = hinge});

        runtime::Character guard = *world_->registry().get<runtime::Character>(guards_[0]);
        guard.radius = 0.25F + (0.1F * rng_.nextFloat01());
        apply(*world_, runtime::SetCharacter{.entity = guards_[0], .character = guard});

        const std::size_t i = rng_.nextBounded(static_cast<std::uint32_t>(hulls_.size()));
        runtime::RigidBody hull = *world_->registry().get<runtime::RigidBody>(hulls_[i]);
        const float scale = 0.3F + (0.3F * rng_.nextFloat01());
        hull.shapeScale = {scale, 0.4F, scale};
        hull.material = rng_.nextBounded(2) == 0 ? kIce : kRubber;
        apply(*world_, runtime::SetRigidBody{.entity = hulls_[i], .body = hull});

        apply(*world_, runtime::RemoveEntity{.entity = hulls_[i]});
        hull.offset.x = 0.2F * rng_.nextFloat01();
        const runtime::Entity again =
            apply(*world_,
                  runtime::SpawnEntity{.rigidBody = hull, .transform = {.position = aboveSheet()}});
        if (!world_->transactionOpen()) {
            hulls_[i] = again;
        } else {
            edited_ = {i, again};
        }
    }

    /// Takes over what edit() did in a transaction that was committed.
    void committed() { hulls_[edited_.first] = edited_.second; }

    /// Dies unless every part of the course did something.
    void finish() const {
        const auto count = [this](runtime::Entity entity, std::size_t slot) {
            return world_->registry().get<runtime::ScriptState>(entity)->values.at(slot);
        };
        double turns = 0.0;
        double landings = 0.0;
        for (const runtime::Entity guard : guards_) {
            turns += count(guard, 1);
            landings += count(guard, 2);
        }
        const std::string report = std::format(
            "guards turned {} times and landed {} times, the zone threw {} bodies and saw {} "
            "leave, the bullet hit {} times, door {}, rider {}",
            turns, landings, count(zone_, 0), count(zone_, 1), count(bullet_, 0),
            doorOpened_ ? "opened" : "stuck", riderRode_ ? "rode" : "fell");
        if (turns == 0.0 || landings == 0.0 || count(zone_, 0) == 0.0 || count(zone_, 1) == 0.0 ||
            count(bullet_, 0) == 0.0 || !doorOpened_ || !riderRode_) {
            die("the course is idle: " + report);
        }
        static_cast<void>(std::fputs((report + "\n").c_str(), stderr));
    }

private:
    using Script = runtime::Script;
    static constexpr std::uint32_t kGuards = 2;
    static constexpr Vec3d kMuzzle{-20.0, 0.6, -24.0};
    static constexpr Vec3d kHinge{18.0, 1.1, -10.0};
    static constexpr Vec3d kZone{-12.0, 1.0, -13.0};

    [[nodiscard]] Vec3d positionOf(runtime::Entity entity) const {
        return world_->registry().get<runtime::Transform>(entity)->position;
    }

    void place(runtime::Entity entity, const Vec3d& position) {
        apply(*world_,
              runtime::SetTransform{.entity = entity, .transform = {.position = position}});
    }

    /// Over the sheet, one draw per statement.
    [[nodiscard]] Vec3d aboveSheet() {
        const double x = -14.0 + (4.0 * rng_.nextDouble01());
        const double y = 5.0 + (2.0 * rng_.nextDouble01());
        const double z = -21.0 + (4.0 * rng_.nextDouble01());
        return {x, y, z};
    }

    /// An entity that runs `source`.
    runtime::Entity scripted(std::string_view name, std::string source,
                             runtime::SpawnEntity entity) {
        apply(*world_, runtime::SetScript{.name = std::string(name), .source = std::move(source)});
        entity.name = name;
        entity.script.emplace();
        std::ranges::copy(name, entity.script->name.begin());
        entity.scriptState.emplace();
        return apply(*world_, entity);
    }

    void build() {
        buildSlide();
        buildBullet();
        buildDoor();
        buildPlatform();
        link();
        buildGuards();
    }

    /// Hulls slide down an icy mesh into a sensor that throws them back.
    void buildSlide() {
        using runtime::MotionType;
        using runtime::RigidBody;
        using runtime::ShapeKind;
        apply(*world_, runtime::SpawnEntity{
                           .name = "sheet",
                           .rigidBody = RigidBody{.motion = MotionType::Static,
                                                  .shape = ShapeKind::Collider,
                                                  .collider = kIceSheet,
                                                  .shapeScale = {0.5F, 1.0F, 0.6F}},
                           .transform = {.position = {-12.0, 2.0, -19.0},
                                         .rotation = {0.17364818F, 0.0F, 0.0F, 0.9848077F}}});
        for (int i = 0; i < 6; ++i) {
            RigidBody hull{.shape = ShapeKind::Collider,
                           .density = 200.0F,
                           .linearDamping = 0.1F,
                           .gravityFactor = 0.8F,
                           .material = kRubber,
                           .collider = i % 3 == 0 ? kDumbbell : kHull,
                           .shapeScale = {0.4F, 0.4F, 0.4F},
                           .reportContacts = static_cast<std::uint32_t>(i % 2)};
            hull.offset.y = 0.1F;
            if (i % 2 == 0) { // Passes through the guards.
                hull.groups = 4;
                hull.collidesWith = physics::kAllGroups & ~kGuards;
            }
            hulls_.push_back(
                apply(*world_, runtime::SpawnEntity{.name = "hull",
                                                    .rigidBody = hull,
                                                    .transform = {.position = aboveSheet()}}));
        }
        zone_ = scripted("zone", R"(
function tick(self)
    local s = kagami.get(self, "ScriptState")
    for _, event in kagami.contacts(self) do
        local body = kagami.get(event.id, "RigidBody")
        if event.phase == "Enter" and body and body.motion == "Dynamic" then
            kagami.impulse(event.id, { 0, 200, -300 }, event.position)
            s.values[1] += 1
        elseif event.phase == "Exit" then
            s.values[2] += 1
        end
    end
    kagami.set(self, "ScriptState", s)
end
)",
                         {.rigidBody = RigidBody{.motion = MotionType::Static,
                                                 .halfExtents = {4.0F, 1.0F, 1.0F},
                                                 .role = runtime::BodyRole::Sensor},
                          .transform = {.position = kZone}});
    }

    /// A small fast body along the edge of the ground, against a thin wall.
    void buildBullet() {
        using runtime::RigidBody;
        apply(*world_,
              runtime::SpawnEntity{.name = "wall",
                                   .rigidBody = RigidBody{.motion = runtime::MotionType::Static,
                                                          .halfExtents = {0.02F, 1.0F, 2.0F}},
                                   .transform = {.position = {-6.0, 1.0, -24.0}}});
        bullet_ = scripted("bullet", R"(
function tick(self)
    if kagami.tick() % 120 == 0 then
        kagami.impulse(self, { 250, 0, 0 })
    end
    for _, event in kagami.contacts(self) do
        if event.phase == "Enter" and event.impulse > 100 then
            local s = kagami.get(self, "ScriptState")
            s.values[1] += 1
            kagami.set(self, "ScriptState", s)
        end
    end
end
)",
                           {.rigidBody = RigidBody{.shape = runtime::ShapeKind::Sphere,
                                                   .radius = 0.1F,
                                                   .sweep = runtime::SweepMode::Linear,
                                                   .gravityFactor = 0.0F,
                                                   .lockedAxes = 0b111000U,
                                                   .reportContacts = 1},
                            .transform = {.position = kMuzzle}});
    }

    /// Opens for whoever comes near, and every 20 s: in a short session nobody may come.
    void buildDoor() {
        door_ =
            apply(*world_, runtime::SpawnEntity{
                               .name = "door",
                               .rigidBody = runtime::RigidBody{.halfExtents = {0.5F, 1.0F, 0.05F}},
                               .transform = {.position = {kHinge.x + 0.5, kHinge.y, kHinge.z}}});
        hinge_ = scripted("hinge", R"(
function tick(self)
    local door = kagami.get(self, "Joint").a
    local near = kagami.overlap({ halfExtents = { 3, 0.8, 3 } }, { 18.5, 1.1, -10 }, { ignore = door })
    kagami.set(self, "Joint", { motorTarget = if #near > 0 or kagami.tick() % 1200 < 240 then 0.9 else 0 })
end
)",
                          {.joint = runtime::Joint{.a = door_,
                                                   .anchorA = {-0.5, 0.0, 0.0},
                                                   .anchorB = kHinge,
                                                   .kind = runtime::JointKind::Hinge,
                                                   .limitMin = -0.1F,
                                                   .limitMax = 1.5F,
                                                   .motor = runtime::JointMotor::Position,
                                                   .motorLimit = 2000.0F,
                                                   .frequency = 1.0F}});
    }

    /// Carries a character to and fro.
    void buildPlatform() {
        const Vec3d center{14.0, 1.0, -18.0};
        const runtime::Entity platform = apply(
            *world_,
            runtime::SpawnEntity{.name = "platform",
                                 .rigidBody = runtime::RigidBody{.halfExtents = {1.5F, 0.1F, 1.5F}},
                                 .transform = {.position = center}});
        scripted("slider", R"(
function tick(self)
    kagami.set(self, "Joint", { motorTarget = 2 * math.sin(kagami.tick() / 90) })
end
)",
                 {.joint = runtime::Joint{.a = platform,
                                          .anchorB = center,
                                          .axisA = {1.0F, 0.0F, 0.0F},
                                          .normalA = {0.0F, 1.0F, 0.0F},
                                          .axisB = {1.0F, 0.0F, 0.0F},
                                          .normalB = {0.0F, 1.0F, 0.0F},
                                          .kind = runtime::JointKind::Slider,
                                          .limitMin = -2.5F,
                                          .limitMax = 2.5F,
                                          .motor = runtime::JointMotor::Position,
                                          .motorLimit = 1e5F,
                                          .frequency = 2.0F}});
        rider_ = apply(*world_,
                       runtime::SpawnEntity{.name = "rider",
                                            .character = runtime::Character{.reportContacts = 1},
                                            .transform = {.position = {14.0, 1.1, -18.0}}});
    }

    /// A chain of rods from a hook, with two hulls glued together at its end.
    void link() {
        runtime::Entity above;
        Vec3d anchor{6.0, 5.0, -18.0};
        const auto hang = [&](const runtime::RigidBody& body, const runtime::Joint& joint) {
            anchor.x += 0.6;
            const runtime::Entity entity =
                apply(*world_,
                      runtime::SpawnEntity{.rigidBody = body, .transform = {.position = anchor}});
            runtime::Joint held = joint;
            held.a = entity;
            held.b = above;
            chain_.push_back(entity);
            chain_.push_back(apply(*world_, runtime::SpawnEntity{.joint = held}));
            above = entity;
        };
        for (int i = 0; i < 4; ++i) {
            hang({.shape = runtime::ShapeKind::Sphere, .radius = 0.15F},
                 {.anchorB = i == 0 ? Vec3d{6.0, 5.0, -18.0} : Vec3d{},
                  .kind = runtime::JointKind::Distance,
                  .limitMin = 0.4F,
                  .limitMax = 0.6F,
                  .frequency = i == 1 ? 4.0F : 0.0F});
        }
        const runtime::RigidBody hull{.shape = runtime::ShapeKind::Collider,
                                      .collider = kHull,
                                      .shapeScale = {0.25F, 0.25F, 0.25F}};
        hang(hull, {.anchorA = {-0.3, 0.0, 0.0}, .anchorB = {0.3, 0.0, 0.0}});
        hang(hull, {.anchorA = {-0.3, 0.0, 0.0}, .anchorB = {0.3, 0.0, 0.0}});
    }

    /// Cuts the chain in the middle, which leaves two joints without one of their bodies.
    void cut() {
        apply(*world_, runtime::RemoveEntity{.entity = chain_[4]});
        chain_.erase(chain_.begin() + 4);
    }

    void relink() {
        must(world_->begin(), "begin");
        for (const runtime::Entity entity : chain_) {
            apply(*world_, runtime::RemoveEntity{.entity = entity});
        }
        chain_.clear();
        link();
        must(world_->commit(), "commit");
    }

    /// Characters that walk about, turn at what they sweep into or at the edge of the ground, push
    /// it and crouch now and then.
    void buildGuards() {
        for (int i = 0; i < 3; ++i) {
            guards_.push_back(
                scripted("guard", R"(
function tick(self)
    local s = kagami.get(self, "ScriptState")
    local p = kagami.get(self, "Transform").position
    local me = kagami.character(self)
    local way = { math.cos(s.values[1]), 0, math.sin(s.values[1]) }
    local ahead = { p[1] + way[1], p[2] + 1, p[3] + way[3] }
    local hit = kagami.sweep({ shape = "Sphere", radius = 0.25 }, { p[1], p[2] + 0.5, p[3] }, way,
                             { ignore = { self } })
    if hit and hit.distance > 0 or not kagami.raycast(ahead, { 0, -1, 0 }, 4) then
        s.values[1] = (s.values[1] + 1.5 + kagami.random()) % (2 * math.pi)
        s.values[2] += 1
        local body = hit and kagami.get(hit.id, "RigidBody")
        if body and body.motion == "Dynamic" then
            kagami.impulse(hit.id, { way[1] * 100, 20, way[3] * 100 }, hit.position)
        end
    end
    for _, event in kagami.contacts(self) do
        if event.phase == "Enter" and event.id == me.groundId then s.values[3] += 1 end
    end
    kagami.set(self, "ScriptState", s)
    kagami.set(self, "CharacterInput", {
        velocity = { way[1] * 2, 0, way[3] * 2 },
        facing = way,
        jumpSpeed = if me.ground == "OnGround" and kagami.random() < 0.005 then 4 else 0,
        halfHeight = if kagami.tick() % 400 < 100 then 0.25 else 0,
    })
end
)",
                         {.character = runtime::Character{.groups = kGuards, .reportContacts = 1},
                          .transform = {.position = {-16.0 + (4.0 * i), 0.0, -8.0}}}));
            apply(*world_, runtime::SetCharacterInput{.entity = guards_.back(), .input = {}});
        }
    }

    runtime::World* world_;
    Pcg32 rng_{0x8B8B8B8BULL, 9};
    std::vector<runtime::Entity> hulls_;
    std::vector<runtime::Entity> chain_; ///< Bodies and joints in turn, from the hook down.
    std::vector<runtime::Entity> guards_;
    std::pair<std::size_t, runtime::Entity> edited_;
    runtime::Entity zone_;
    runtime::Entity bullet_;
    runtime::Entity door_;
    runtime::Entity hinge_;
    runtime::Entity rider_;
    bool doorOpened_ = false;
    bool riderRode_ = false;
};

} // namespace kagami::test
