// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/assert.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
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
    const auto& [p, q, s] = transform;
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

[[nodiscard]] Result<void> validateColor(const std::array<float, 3>& color) {
    const bool valid =
        std::ranges::all_of(color, [](float c) { return std::isfinite(c) && c >= 0.0F; });
    const bool lit = std::ranges::any_of(color, [](float c) { return c > 0.0F; });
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
    if (!positive(light.size[0]) || !positive(light.size[1])) {
        return makeError(ErrorCode::InvalidArgument, "rect light size must be positive");
    }
    return validateColor(light.color);
}

// --- State hash (FNV-1a, 64-bit) --------------------------------------------------------------

class Hasher {
public:
    void bytes(std::string_view data) noexcept {
        for (const char c : data) {
            byte(static_cast<std::uint8_t>(c));
        }
    }
    void u64(std::uint64_t value) noexcept {
        for (unsigned shift = 0; shift < 64U; shift += 8U) {
            byte(static_cast<std::uint8_t>(value >> shift));
        }
    }
    void f32(float value) noexcept { u64(std::bit_cast<std::uint32_t>(value)); }
    void f64(double value) noexcept { u64(std::bit_cast<std::uint64_t>(value)); }
    void transform(const Transform& t) noexcept {
        f64(t.position.x);
        f64(t.position.y);
        f64(t.position.z);
        quat(t.rotation);
        f32(t.scale.x);
        f32(t.scale.y);
        f32(t.scale.z);
    }
    void quat(const Quat& q) noexcept {
        f32(q.x);
        f32(q.y);
        f32(q.z);
        f32(q.w);
    }
    void light(const Light& light) noexcept {
        u64(std::to_underlying(light.type));
        f32(light.intensity);
        for (const float c : light.color) {
            f32(c);
        }
        f32(light.innerCone);
        f32(light.outerCone);
        f32(light.size[0]);
        f32(light.size[1]);
    }
    [[nodiscard]] std::uint64_t value() const noexcept { return state_; }

private:
    void byte(std::uint8_t b) noexcept {
        state_ ^= b;
        state_ *= 0x100000001b3ULL;
    }
    std::uint64_t state_ = 0xcbf29ce484222325ULL;
};

void hashEntity(Hasher& h, const Entity& e) {
    h.u64(e.id);
    h.u64(e.name.size());
    h.bytes(e.name);
    h.transform(e.transform);
    h.u64(e.asset.has_value() ? 1U + std::uint64_t{*e.asset} : 0U);
    h.u64(e.light.has_value() ? 1U : 0U);
    if (e.light) {
        h.light(*e.light);
    }
    h.u64(e.spin.has_value() ? 1U : 0U);
    if (e.spin) {
        h.f32(e.spin->axis.x);
        h.f32(e.spin->axis.y);
        h.f32(e.spin->axis.z);
        h.f32(e.spin->radiansPerSecond);
    }
}

[[nodiscard]] Quat nlerp(const Quat& a, Quat b, float t) noexcept {
    if ((a.x * b.x) + (a.y * b.y) + (a.z * b.z) + (a.w * b.w) < 0.0F) {
        b = Quat{-b.x, -b.y, -b.z, -b.w};
    }
    const float s = 1.0F - t;
    return normalize(Quat{(a.x * s) + (b.x * t), (a.y * s) + (b.y * t), (a.z * s) + (b.z * t),
                          (a.w * s) + (b.w * t)});
}

[[nodiscard]] Entity* findEntity(SceneState& state, EntityId id) {
    const auto it = std::ranges::lower_bound(state.entities, id, {}, &Entity::id);
    return it != state.entities.end() && it->id == id ? &*it : nullptr;
}

[[nodiscard]] Result<CommandResult> run(SceneState& state, const SpawnEntity& c) {
    auto transform = validated(c.transform);
    if (!transform) {
        return std::unexpected(transform.error());
    }
    if (c.light) {
        if (auto valid = validateLight(*c.light); !valid) {
            return std::unexpected(valid.error());
        }
    }
    if (c.spin) {
        const float axisLength = length(c.spin->axis);
        if (!std::isfinite(axisLength) || std::abs(axisLength - 1.0F) > 1e-3F ||
            !std::isfinite(c.spin->radiansPerSecond)) {
            return makeError(ErrorCode::InvalidArgument,
                             "spin needs a unit axis and a finite rate");
        }
    }
    const EntityId id = state.nextId++;
    state.entities.push_back(Entity{.id = id,
                                    .name = c.name,
                                    .transform = *transform,
                                    .previous = *transform,
                                    .asset = c.asset,
                                    .light = c.light,
                                    .spin = c.spin});
    return CommandResult{.entity = id};
}

[[nodiscard]] Result<CommandResult> run(SceneState& state, const RemoveEntity& c) {
    const auto it = std::ranges::lower_bound(state.entities, c.id, {}, &Entity::id);
    if (it == state.entities.end() || it->id != c.id) {
        return makeError(ErrorCode::NotFound, "no entity with that id");
    }
    state.entities.erase(it);
    return CommandResult{.entity = c.id};
}

[[nodiscard]] Result<CommandResult> run(SceneState& state, const SetTransform& c) {
    Entity* entity = findEntity(state, c.id);
    if (entity == nullptr) {
        return makeError(ErrorCode::NotFound, "no entity with that id");
    }
    auto transform = validated(c.transform);
    if (!transform) {
        return std::unexpected(transform.error());
    }
    // A teleport: no interpolation from the old placement.
    entity->transform = *transform;
    entity->previous = *transform;
    return CommandResult{.entity = c.id};
}

[[nodiscard]] Result<CommandResult> run(SceneState& state, const SetLight& c) {
    Entity* entity = findEntity(state, c.id);
    if (entity == nullptr || !entity->light) {
        return makeError(ErrorCode::NotFound, "no light entity with that id");
    }
    Light light = *entity->light;
    light.intensity = c.intensity;
    light.color = c.color.value_or(light.color);
    if (auto valid = validateLight(light); !valid) {
        return std::unexpected(valid.error());
    }
    entity->light = light;
    return CommandResult{.entity = c.id};
}

[[nodiscard]] Result<CommandResult> run(SceneState& state, const SetCamera& c) {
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
    state.camera = c.camera;
    state.camera.rotation = placement->rotation;
    return CommandResult{};
}

} // namespace

World::World(SceneState initial) : state_(std::move(initial)) {
    KAGAMI_ASSERT(std::ranges::is_sorted(state_.entities, {}, &Entity::id),
                  "World entities must be sorted by id");
    KAGAMI_ASSERT(state_.entities.empty() || state_.entities.back().id < state_.nextId,
                  "World nextId must exceed all entity ids");
}

const Entity* World::find(EntityId id) const {
    const auto it = std::ranges::lower_bound(state_.entities, id, {}, &Entity::id);
    return it != state_.entities.end() && it->id == id ? &*it : nullptr;
}

Result<CommandResult> World::execute(const Command& command) {
    return std::visit([this](const auto& c) { return run(state_, c); }, command);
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
    snapshot_ = state_;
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
    state_ = std::move(*snapshot_);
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
    for (Entity& entity : state_.entities) {
        entity.previous = entity.transform;
        if (entity.spin) {
            const Quat step =
                quatFromAxisAngle(entity.spin->axis, entity.spin->radiansPerSecond * kTickSeconds);
            entity.transform.rotation = normalize(step * entity.transform.rotation);
        }
    }
    ++tickIndex_;
}

double World::interpolationAlpha() const noexcept {
    return ticking() ? clock_.interpolationAlpha() : 1.0;
}

Transform World::renderTransform(const Entity& entity) const {
    const double alpha = interpolationAlpha();
    const auto t = static_cast<float>(alpha);
    const Transform& a = entity.previous;
    const Transform& b = entity.transform;
    return Transform{
        .position = a.position + Vec3d{(b.position.x - a.position.x) * alpha,
                                       (b.position.y - a.position.y) * alpha,
                                       (b.position.z - a.position.z) * alpha},
        .rotation = nlerp(a.rotation, b.rotation, t),
        .scale = a.scale + ((b.scale - a.scale) * t),
    };
}

std::uint64_t World::stateHash() const {
    Hasher h;
    h.u64(state_.nextId);
    h.u64(state_.entities.size());
    for (const Entity& entity : state_.entities) {
        hashEntity(h, entity);
    }
    const Camera& camera = state_.camera;
    h.transform(Transform{.position = camera.position, .rotation = camera.rotation});
    h.f32(camera.verticalFov);
    h.f32(camera.ev100);
    for (const float c : state_.environment) {
        h.f32(c);
    }
    return h.value();
}

std::vector<std::uint64_t> World::replay(const SceneState& initial,
                                         const std::vector<JournalEntry>& journal,
                                         std::uint64_t ticks) {
    World world(initial);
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
