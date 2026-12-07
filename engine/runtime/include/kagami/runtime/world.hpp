// SPDX-License-Identifier: Apache-2.0
#pragma once

// Mirror-0 world (docs/prototype.md §3.3): a minimal entity store with transform, asset, light
// and spin components, a 60 Hz fixed-step simulation with render interpolation, a per-tick
// state hash, and frame-boundary transactions with a tick-stamped journal (Charter §6.2, §21).
//
// Everything here runs on one thread at frame boundaries. Commands from other threads (MCP) are
// queued by their owner and applied through apply()/begin()/commit()/rollback().

#include <kagami/core/clock.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>
#include <kagami/renderer/renderer.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace kagami::runtime {

/// Stable entity identifier; 0 is never assigned.
using EntityId = std::uint32_t;

/// Absolute placement: double-precision position in meters, unit quaternion, scale.
using Transform = renderer::Placement;

/// Light component; lights emit along their local -Z and rect lights span local X/Y.
struct Light {
    renderer::LightType type = renderer::LightType::Directional;
    float intensity = 0.0F;                       ///< lx (directional), cd (spot), nits (rect).
    std::array<float, 3> color{1.0F, 1.0F, 1.0F}; ///< Linear Rec.2020, normalized at render.
    float innerCone = 0.0F;                       ///< Spot, radians.
    float outerCone = kPi;                        ///< Spot, radians; >= pi is a point light.
    std::array<float, 2> size{1.0F, 1.0F};        ///< Rect width and height, meters.
};

/// Constant rotation driven by the simulation.
struct Spin {
    Vec3 axis{0.0F, 1.0F, 0.0F}; ///< Unit vector.
    float radiansPerSecond = 0.0F;
};

struct Entity {
    EntityId id = 0;
    std::string name;
    Transform transform;
    Transform previous; ///< Transform before the latest tick (render interpolation).
    std::optional<std::uint32_t> asset; ///< Index into the asset library.
    std::optional<Light> light;
    std::optional<Spin> spin;
};

struct Camera {
    Vec3d position;
    Quat rotation;
    float verticalFov = 1.0F; ///< Radians.
    float ev100 = 0.0F;
};

/// Everything the state hash covers; snapshots and rollback copy it whole.
struct SceneState {
    std::vector<Entity> entities; ///< Sorted by id.
    EntityId nextId = 1;
    Camera camera;
    std::array<float, 3> environment{0.0F, 0.0F, 0.0F}; ///< Uniform sky, Rec.2020 nits.
};

// --- Commands -------------------------------------------------------------------------------

struct SpawnEntity {
    std::string name;
    std::optional<std::uint32_t> asset;
    std::optional<Light> light;
    std::optional<Spin> spin;
    Transform transform;
};
struct RemoveEntity {
    EntityId id = 0;
};
struct SetTransform {
    EntityId id = 0;
    Transform transform;
};
struct SetLight {
    EntityId id = 0;
    float intensity = 0.0F; ///< Native unit of the light's kind.
    std::optional<std::array<float, 3>> color;
};
struct SetCamera {
    Camera camera;
};
using Command = std::variant<SpawnEntity, RemoveEntity, SetTransform, SetLight, SetCamera>;

struct JournalEntry {
    std::uint64_t tick = 0; ///< Applied before simulating this tick.
    Command command;
};

/// What a command changed, for history resets and MCP replies.
struct CommandResult {
    EntityId entity = 0; ///< Spawned / affected entity (0 for camera edits).
};

class World {
public:
    static constexpr std::uint32_t kTicksPerSecond = 60;

    explicit World(SceneState initial);

    [[nodiscard]] const SceneState& state() const noexcept { return state_; }
    [[nodiscard]] const Entity* find(EntityId id) const;

    /// Applies a command now (call at a frame boundary). Outside a transaction it is committed
    /// to the journal immediately as a single-command transaction.
    [[nodiscard]] Result<CommandResult> apply(const Command& command);

    /// Transactions: edits apply live (visible in following frames) while simulation ticks
    /// pause; commit journals them at the current tick, rollback restores the begin snapshot.
    [[nodiscard]] Result<void> begin();
    [[nodiscard]] Result<void> commit();
    [[nodiscard]] Result<void> rollback();
    [[nodiscard]] bool transactionOpen() const noexcept { return snapshot_.has_value(); }

    /// Pauses ticks independent of transactions (accumulating captures).
    void setPaused(bool paused) noexcept { paused_ = paused; }
    [[nodiscard]] bool ticking() const noexcept { return !paused_ && !snapshot_.has_value(); }

    /// Adds wall time and runs the due ticks (none while paused). Returns the tick count.
    std::uint32_t advance(std::uint64_t elapsedNanoseconds);
    /// Runs one simulation tick unconditionally.
    void tick();
    [[nodiscard]] std::uint64_t tickIndex() const noexcept { return tickIndex_; }
    /// Fraction of the next tick elapsed, for interpolating between previous and current.
    [[nodiscard]] double interpolationAlpha() const noexcept;

    /// FNV-1a over the canonical serialization of the scene state.
    [[nodiscard]] std::uint64_t stateHash() const;
    [[nodiscard]] const std::vector<JournalEntry>& journal() const noexcept { return journal_; }
    /// Increments on every applied command and rollback (renderer history resets, §21.2).
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }

    /// Interpolated render transform of an entity.
    [[nodiscard]] Transform renderTransform(const Entity& entity) const;

    /// Replays `journal` from `initial` for `ticks` ticks; returns the state hash after each.
    [[nodiscard]] static std::vector<std::uint64_t> replay(const SceneState& initial,
                                                           const std::vector<JournalEntry>& journal,
                                                           std::uint64_t ticks);

private:
    [[nodiscard]] Result<CommandResult> execute(const Command& command);

    SceneState state_;
    std::optional<SceneState> snapshot_;
    std::vector<Command> pending_; ///< Commands of the open transaction, in order.
    std::vector<JournalEntry> journal_;
    FixedStepClock clock_{kTicksPerSecond};
    std::uint64_t tickIndex_ = 0;
    std::uint64_t revision_ = 0;
    bool paused_ = false;
};

} // namespace kagami::runtime
