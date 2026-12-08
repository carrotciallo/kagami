// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/assert.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string_view>
#include <utility>

namespace kagami::runtime {
namespace {

// --- Validation (the command boundary; MCP input arrives here) --------------------------------

[[nodiscard]] bool finite(double value) noexcept {
    return std::isfinite(value);
}
[[nodiscard]] bool positive(float value) noexcept {
    return std::isfinite(value) && value > 0.0F;
}

[[nodiscard]] Result<Transform> validated(const Transform& transform) {
    const Vec3d& p = transform.position;
    const Quat& q = transform.rotation;
    const Vec3& s = transform.scale;
    if (!finite(p.x) || !finite(p.y) || !finite(p.z)) {
        return makeError(ErrorCode::InvalidArgument, "transform position must be finite");
    }
    const float qLength = std::sqrt((q.x * q.x) + (q.y * q.y) + (q.z * q.z) + (q.w * q.w));
    if (!std::isfinite(qLength) || std::abs(qLength - 1.0F) > 1e-2F) {
        return makeError(ErrorCode::InvalidArgument,
                         "transform rotation must be a unit quaternion");
    }
    if (!positive(s.x) || !positive(s.y) || !positive(s.z)) {
        return makeError(ErrorCode::InvalidArgument, "transform scale must be positive and finite");
    }
    return Transform{.position = p, .rotation = normalize(q), .scale = s};
}

[[nodiscard]] Result<void> validateColor(const Vec3& color) {
    const std::array<float, 3> c{color.x, color.y, color.z};
    const bool valid =
        std::ranges::all_of(c, [](float v) { return std::isfinite(v) && v >= 0.0F; });
    const bool lit = std::ranges::any_of(c, [](float v) { return v > 0.0F; });
    if (!valid || !lit) {
        return makeError(ErrorCode::InvalidArgument,
                         "light color must be finite, non-negative and not black");
    }
    return {};
}

[[nodiscard]] Result<void> validateLight(const Light& light) {
    if (!std::isfinite(light.intensity) || light.intensity < 0.0F) {
        return makeError(ErrorCode::InvalidArgument, "light intensity must be finite and >= 0");
    }
    if (!std::isfinite(light.outerCone) || !std::isfinite(light.innerCone) ||
        light.innerCone < 0.0F || light.innerCone > light.outerCone) {
        return makeError(ErrorCode::InvalidArgument, "spot cones need 0 <= inner <= outer");
    }
    if (!positive(light.size.x) || !positive(light.size.y)) {
        return makeError(ErrorCode::InvalidArgument, "rect light size must be positive");
    }
    return validateColor(light.color);
}

[[nodiscard]] Quat nlerp(const Quat& a, Quat b, float t) noexcept {
    if ((a.x * b.x) + (a.y * b.y) + (a.z * b.z) + (a.w * b.w) < 0.0F) {
        b = Quat{-b.x, -b.y, -b.z, -b.w};
    }
    const float s = 1.0F - t;
    return normalize(Quat{(a.x * s) + (b.x * t), (a.y * s) + (b.y * t), (a.z * s) + (b.z * t),
                          (a.w * s) + (b.w * t)});
}

constexpr std::size_t kMaxNameBytes = sizeof(Name::value) - 1;

[[nodiscard]] Result<void> validateSpin(const Spin& spin) {
    const float axisLength = length(spin.axis);
    if (!std::isfinite(axisLength) || std::abs(axisLength - 1.0F) > 1e-3F ||
        !std::isfinite(spin.radiansPerSecond)) {
        return makeError(ErrorCode::InvalidArgument, "spin needs a unit axis and a finite rate");
    }
    return {};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, const SpawnEntity& c) {
    auto transform = validated(c.transform);
    if (!transform) {
        return std::unexpected(transform.error());
    }
    if (c.name.size() > kMaxNameBytes) {
        return makeError(ErrorCode::InvalidArgument, "entity names hold at most 63 bytes");
    }
    if (c.light) {
        if (auto valid = validateLight(*c.light); !valid) {
            return std::unexpected(valid.error());
        }
    }
    if (c.spin) {
        if (auto valid = validateSpin(*c.spin); !valid) {
            return std::unexpected(valid.error());
        }
    }
    const Entity entity = registry.create(componentMask<Name, Transform, PreviousTransform>());
    std::memcpy(registry.get<Name>(entity)->value.data(), c.name.data(), c.name.size());
    *registry.get<Transform>(entity) = *transform;
    *registry.get<PreviousTransform>(entity) = PreviousTransform{.value = *transform};
    if (c.model) {
        registry.set(entity, Model{.asset = *c.model});
    }
    if (c.light) {
        registry.set(entity, *c.light);
    }
    if (c.spin) {
        registry.set(entity, *c.spin);
    }
    return CommandResult{.entity = entity};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, const RemoveEntity& c) {
    if (!registry.destroy(c.entity)) {
        return makeError(ErrorCode::NotFound, "no entity with that id");
    }
    return CommandResult{.entity = c.entity};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, const SetTransform& c) {
    auto* current = registry.get<Transform>(c.entity);
    if (current == nullptr) {
        return makeError(ErrorCode::NotFound, "no placed entity with that id");
    }
    auto transform = validated(c.transform);
    if (!transform) {
        return std::unexpected(transform.error());
    }
    // A teleport: no interpolation from the old placement.
    *current = *transform;
    registry.set(c.entity, PreviousTransform{.value = *transform});
    return CommandResult{.entity = c.entity};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, const SetLight& c) {
    auto* current = registry.get<Light>(c.entity);
    if (current == nullptr) {
        return makeError(ErrorCode::NotFound, "no light entity with that id");
    }
    Light light = *current;
    light.intensity = c.intensity;
    light.color = c.color.value_or(light.color);
    if (auto valid = validateLight(light); !valid) {
        return std::unexpected(valid.error());
    }
    *current = light;
    return CommandResult{.entity = c.entity};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, const SetCamera& c) {
    auto placement =
        validated(Transform{.position = c.camera.position, .rotation = c.camera.rotation});
    if (!placement) {
        return std::unexpected(placement.error());
    }
    constexpr float kMinEv100 = -30.0F;
    constexpr float kMaxEv100 = 30.0F;
    const float fov = c.camera.verticalFov;
    if (!positive(fov) || fov >= kPi || !std::isfinite(c.camera.ev100) ||
        c.camera.ev100 < kMinEv100 || c.camera.ev100 > kMaxEv100) {
        return makeError(ErrorCode::InvalidArgument,
                         "camera needs 0 < fov < pi and EV100 in [-30, 30]");
    }
    auto& camera = registry.resource<Camera>();
    camera = c.camera;
    camera.rotation = placement->rotation;
    return CommandResult{};
}

/// history (PreviousTransform <- Transform), then spin (Transform rotation += rate * dt).
Schedule simulation() {
    Schedule schedule;
    schedule.add(SystemDesc{
        .name = "history",
        .access = {.readComponents = componentMask<Transform>(),
                   .writeComponents = componentMask<PreviousTransform>()},
        .run =
            [](SystemContext& context) {
                context.eachParallel<const Transform, PreviousTransform>(
                    [](Entity, const Transform& current, PreviousTransform& previous) {
                        previous.value = current;
                    });
            },
    });
    schedule.add(SystemDesc{
        .name = "spin",
        .access = {.readComponents = componentMask<Spin>(),
                   .writeComponents = componentMask<Transform>()},
        .run =
            [](SystemContext& context) {
                const float dt = context.tickSeconds();
                context.eachParallel<Transform, const Spin>(
                    [dt](Entity, Transform& transform, const Spin& spin) {
                        const Quat step = quatFromAxisAngle(spin.axis, spin.radiansPerSecond * dt);
                        transform.rotation = normalize(step * transform.rotation);
                    });
            },
    });
    return schedule;
}

} // namespace

void translateScene(Registry& registry, const Vec3d& offset) {
    registry.each<Transform>([&offset](Entity, Transform& transform) {
        transform.position = transform.position + offset;
    });
    registry.resource<Camera>().position = registry.resource<Camera>().position + offset;
}

std::string_view nameOf(const Registry& registry, Entity entity) noexcept {
    const Name* name = registry.get<Name>(entity);
    if (name == nullptr) {
        return {};
    }
    const std::string_view text(name->value.data(), name->value.size());
    return text.substr(0, text.find('\0'));
}

World::World(Registry initial, JobSystem* jobs)
    : registry_(std::move(initial)), schedule_(simulation()), jobs_(jobs) {
    for (const Entity entity : registry_.entities()) {
        if (const Transform* transform = registry_.get<Transform>(entity); transform != nullptr) {
            registry_.set(entity, PreviousTransform{.value = *transform});
        }
    }
}

Result<CommandResult> World::execute(const Command& command) {
    return std::visit([this](const auto& c) { return run(registry_, c); }, command);
}
Result<CommandResult> World::apply(const Command& command) {
    auto result = execute(command);
    if (!result) {
        return result;
    }
    ++revision_;
    if (snapshot_) {
        pending_.push_back(command);
    } else {
        journal_.push_back(JournalEntry{.tick = tickIndex_, .command = command});
    }
    return result;
}

Result<void> World::begin() {
    if (snapshot_) {
        return makeError(ErrorCode::InvalidArgument, "a transaction is already open");
    }
    snapshot_ = registry_;
    return {};
}

Result<void> World::commit() {
    if (!snapshot_) {
        return makeError(ErrorCode::InvalidArgument, "no open transaction");
    }
    for (Command& command : pending_) {
        journal_.push_back(JournalEntry{.tick = tickIndex_, .command = std::move(command)});
    }
    pending_.clear();
    snapshot_.reset();
    ++revision_;
    return {};
}

Result<void> World::rollback() {
    if (!snapshot_) {
        return makeError(ErrorCode::InvalidArgument, "no open transaction");
    }
    registry_ = std::move(*snapshot_);
    snapshot_.reset();
    ++revision_;
    pending_.clear();
    return {};
}

std::uint32_t World::advance(std::uint64_t elapsedNanoseconds) {
    if (!ticking()) {
        return 0;
    }
    const std::uint32_t ticks = clock_.advance(elapsedNanoseconds);
    for (std::uint32_t i = 0; i < ticks; ++i) {
        tick();
    }
    return ticks;
}

void World::tick() {
    KAGAMI_ASSERT(!snapshot_, "tick() called while a transaction is open");
    constexpr float kTickSeconds = 1.0F / static_cast<float>(kTicksPerSecond);
    schedule_.run(registry_, jobs_, kTickSeconds);
    ++tickIndex_;
}

double World::interpolationAlpha() const noexcept {
    return ticking() ? clock_.interpolationAlpha() : 1.0;
}

Transform World::renderTransform(Entity entity) const {
    const auto* current = registry_.get<Transform>(entity);
    KAGAMI_ASSERT(current != nullptr, "renderTransform needs an entity with a Transform");
    const auto* previous = registry_.get<PreviousTransform>(entity);
    const Transform& a = previous != nullptr ? previous->value : *current;
    const Transform& b = *current;
    const double alpha = interpolationAlpha();
    const auto t = static_cast<float>(alpha);
    return Transform{
        .position = a.position + Vec3d{(b.position.x - a.position.x) * alpha,
                                       (b.position.y - a.position.y) * alpha,
                                       (b.position.z - a.position.z) * alpha},
        .rotation = nlerp(a.rotation, b.rotation, t),
        .scale = a.scale + ((b.scale - a.scale) * t),
    };
}

std::vector<std::uint64_t> World::replay(const Registry& initial,
                                         const std::vector<JournalEntry>& journal,
                                         std::uint64_t ticks, JobSystem* jobs) {
    World world(initial, jobs);
    std::vector<std::uint64_t> hashes;
    hashes.reserve(ticks);
    auto next = journal.begin();
    for (std::uint64_t tick = 0; tick < ticks; ++tick) {
        for (; next != journal.end() && next->tick == tick; ++next) {
            // Journaled commands were valid when recorded against the same state.
            const bool applied = world.execute(next->command).has_value();
            KAGAMI_ASSERT(applied, "journal replay diverged");
        }
        world.tick();
        hashes.push_back(world.stateHash());
    }
    return hashes;
}

} // namespace kagami::runtime
