// SPDX-License-Identifier: Apache-2.0
#pragma once

// The simulation world (docs/data_model.md §2): a Registry advanced by a 60 Hz fixed-step
// Schedule (history, then spin) followed by a Tier 1 physics step (Charter §15), with render
// interpolation, a per-tick state hash over registry and physics state, and frame-boundary
// transactions with a tick-stamped journal (Charter §6.2, §21). Rollback restores structure
// (bodies added, removed or reconfigured) from the registry snapshot and step state from the
// physics snapshot.
//
// Commands and transactions run on one thread at frame boundaries. Commands from other threads
// (MCP) are queued by their owner and applied through apply()/begin()/commit()/rollback(). Ticks
// may spread systems over the job system.

#include <kagami/core/clock.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/core/math.hpp>
#include <kagami/physics/world.hpp>
#include <kagami/runtime/actions.hpp>
#include <kagami/runtime/collision_library.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/schedule.hpp>
#include <kagami/runtime/ui_values.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace kagami::runtime {

// --- Commands -------------------------------------------------------------------------------

struct SpawnEntity {
    std::string name; ///< At most 63 bytes.
    std::optional<Guid> model;
    std::optional<Light> light;
    std::optional<Spin> spin;
    std::optional<RigidBody> rigidBody;
    std::optional<Character> character; ///< Driven by SetCharacterInput.
    std::optional<Script> script;       ///< The script need not be loaded yet.
    std::optional<ScriptState> scriptState;
    std::optional<ParticleEmitter> particleEmitter;
    std::optional<Decal> decal; ///< At most kMaxDecals per world.
    std::optional<Joint> joint; ///< Between entities that exist already.
    Transform transform;
};
struct RemoveEntity {
    Entity entity;
};
struct SetTransform {
    Entity entity;
    Transform transform;
};
/// Replaces a light (intensity in the native unit of its kind).
struct SetLight {
    Entity entity;
    Light light;
};
struct SetCamera {
    Camera camera;
};
/// Reconfigures a rigid body (shape, motion, material), keeping its velocities.
struct SetRigidBody {
    Entity entity;
    RigidBody body;
};
struct SetCharacterInput {
    Entity entity;
    CharacterInput input;
};
/// Replaces a joint. Its solver state survives a change of motor fields only.
struct SetJoint {
    Entity entity;
    Joint joint;
};
/// Loads, replaces (hot reload at the frame boundary) or, with an empty source, unloads a
/// Luau script that Script components name. Fails when the source does not compile.
struct SetScript {
    std::string name;   ///< 1-63 bytes of [A-Za-z0-9_.-].
    std::string source; ///< Luau source, at most kMaxScriptBytes; defines `tick(self)`.
};
/// The action input of the ticks from now on (ActionMapper::sample()). Not a scene edit: it
/// leaves revision() unchanged.
struct SetActionState {
    ActionState state;
};
/// Persistent UI binding edit; the journal stores the resolved entity rather than UI data.
struct SetUiValue {
    Entity entity;
    UiBindingSource source = UiBindingSource::Ecs;
    std::string key;
    UiValue value;
};
/// Invoke a named handler from the script attached to entity, in the normal sandbox.
struct CallUiScript {
    Entity entity;
    std::string function;
};
using Command =
    std::variant<SpawnEntity, RemoveEntity, SetTransform, SetLight, SetCamera, SetRigidBody,
                 SetCharacterInput, SetActionState, SetScript, SetUiValue, CallUiScript, SetJoint>;

struct JournalEntry {
    std::uint64_t tick = 0; ///< Applied before simulating this tick.
    std::uint64_t transaction =
        0; ///< 1-based; a command applied outside a transaction has its own.
    Command command;
};

/// A loaded Luau script.
struct ScriptSource {
    std::string name;
    std::string source;
};
inline constexpr std::size_t kMaxScriptBytes = std::size_t{64} * 1024;

/// A script tick that failed (Luau error or instruction/memory budget overrun); only that
/// entity's handler was aborted, and none of its writes of that tick were applied.
struct ScriptError {
    std::uint64_t tick = 0;
    Entity entity;
    std::string message;
};

/// Everything a tick reads: the registry, the loaded scripts, the physics step state and the
/// action input, at a
/// tick index.
struct Snapshot {
    Registry registry;
    std::vector<ScriptSource> scripts; ///< Sorted by name.
    std::vector<std::byte> physics;    ///< Entity physics ids, then physics::World::saveState().
    /// The colliders and physics materials the registry uses. A command recorded after the
    /// snapshot may name others.
    std::vector<AssetVersion> assets;
    std::uint64_t tick = 0;
    ActionState actions;
    /// Committed transactions when taken: replay skips journal entries numbered up to this, so it
    /// accepts the whole world journal or only the entries recorded after the snapshot.
    std::uint64_t transactions = 0;
};

/// What a command changed, for history resets and MCP replies.
struct CommandResult {
    Entity entity; ///< Spawned / affected entity (invalid for camera edits).
};

/// Closest surface of a RigidBody or Character along a ray.
struct RayHit {
    Entity entity;
    Vec3d position;
    Vec3 normal; ///< Outward unit surface normal.
    double distance = 0.0;
};

/// What a Character stands on and does, after the last tick.
struct CharacterState {
    Vec3 velocity;           ///< What the tick tried to move at, gravity included, even if blocked.
    float halfHeight = 0.0F; ///< Of its capsule now; see CharacterInput::halfHeight.
    physics::GroundState ground = physics::GroundState::InAir;
    Entity groundEntity; ///< What it touches below; invalid when nothing, or since removed.
    Vec3 groundNormal;   ///< Unit, or zero without a ground.
    Guid groundMaterial; ///< The physics material there, or null.
};

/// The name of an entity, or an empty view.
[[nodiscard]] std::string_view nameOf(const Registry& registry, Entity entity) noexcept;
/// Moves every entity Transform, joint to the world and the Camera by `offset` (places a scene in
/// the world).
void translateScene(Registry& registry, const Vec3d& offset);

/// The Tier 1 physics world of a World and the physics ids of its entities. Ids are dense and
/// independent of entity indices (runtime/src/physics_sync.hpp).
struct EntityPhysics {
    physics::World world;
    CollisionLibrary* collision = nullptr;         ///< Null: bodies cannot name cooked assets.
    std::vector<physics::BodyId> bodyOf;           ///< By entity index, with characters.
    std::vector<physics::CharacterId> characterOf; ///< By entity index; invalid when none.
    std::vector<Entity> ownerOf;                   ///< By body slot: the entity of the body.
};

class ScriptHost;
struct ScriptHostDeleter {
    void operator()(ScriptHost* host) const noexcept;
};

class World {
public:
    static constexpr std::uint32_t kTicksPerSecond = 60;

    /// Every entity with a Transform gets a PreviousTransform equal to it; physics bodies start
    /// at rest. Fails on invalid physics components or placements (rotations of physics
    /// entities are normalized). `jobs` may be null. `collision` resolves the colliders and
    /// physics materials of RigidBody and must outlive the world; without it, a body that names
    /// one is an error.
    [[nodiscard]] static Result<World> create(Registry initial, JobSystem* jobs = nullptr,
                                              CollisionLibrary* collision = nullptr);
    /// Resumes from a snapshot exactly. Fails when its components are invalid, when `collision`
    /// holds other content for its assets, or when its physics state belongs to other bodies or
    /// characters. The physics state bytes themselves are
    /// trusted: they must come from snapshot() of the same binary (Jolt parses them).
    [[nodiscard]] static Result<World> create(const Snapshot& snapshot, JobSystem* jobs = nullptr,
                                              CollisionLibrary* collision = nullptr);

    [[nodiscard]] Snapshot snapshot() const;

    [[nodiscard]] const Registry& registry() const noexcept { return registry_; }
    [[nodiscard]] const Camera& camera() const noexcept { return registry_.resource<Camera>(); }
    [[nodiscard]] const Environment& environment() const noexcept {
        return registry_.resource<Environment>();
    }

    /// Applies a command now (call at a frame boundary). Outside a transaction it is committed
    /// to the journal immediately as a single-command transaction.
    [[nodiscard]] Result<CommandResult> apply(const Command& command);

    /// ECS keys name scalar fields (e.g. Spin.radiansPerSecond); Luau keys name one-based
    /// numeric ScriptState slots on the named script entity (e.g. "1").
    [[nodiscard]] Result<UiValue> readUiValue(UiBindingSource source, std::string_view entity,
                                              std::string_view key) const;
    [[nodiscard]] Result<void> writeUiValue(UiBindingSource source, std::string_view entity,
                                            std::string_view key, const UiValue& value);
    /// Dispatch a journaled call at the tick boundary. Target: entity.function.
    [[nodiscard]] Result<void> callUiScript(std::string_view target);

    /// Transactions: edits apply live (visible in following frames) while simulation ticks
    /// pause; commit journals them at the current tick, rollback restores the begin snapshot.
    [[nodiscard]] Result<void> begin();
    [[nodiscard]] Result<void> commit();
    [[nodiscard]] Result<void> rollback();
    [[nodiscard]] bool transactionOpen() const noexcept { return snapshot_.has_value(); }

    // Spatial queries over the RigidBody shapes and Character capsules as last applied (live edits
    // of an open transaction included), without sensors. Results are in index order.

    /// The contact events of the last tick, sorted by entity pair (docs/physics.md §4).
    /// entityFromPacked() gives the entities of `a` and `b`; after an Exit they may be gone.
    /// Valid until the next tick or rollback.
    [[nodiscard]] std::span<const physics::ContactEvent> contacts() const noexcept {
        return physics_.world.contacts();
    }

    /// The closest body, other than those of the `ignore` entities, hit within `maxDistance`
    /// meters from `origin` along unit `direction`. Fails unless `origin` is finite,
    /// `direction` a unit vector and `maxDistance` finite and non-negative.
    [[nodiscard]] Result<std::optional<RayHit>> castRay(const Vec3d& origin, const Vec3& direction,
                                                        double maxDistance,
                                                        std::span<const Entity> ignore = {}) const;
    /// Entities whose bodies an oriented box penetrates deeper than `tolerance` meters, except
    /// the `ignore` entities. Fails on a degenerate box or a non-unit rotation.
    [[nodiscard]] Result<std::vector<Entity>> overlapBox(const Vec3d& center, const Quat& rotation,
                                                         const Vec3& halfExtents, float tolerance,
                                                         std::span<const Entity> ignore = {}) const;
    /// Entities whose bodies the RigidBody of `entity` penetrates deeper than `tolerance`
    /// meters; empty when it has none.
    [[nodiscard]] std::vector<Entity> overlaps(Entity entity, float tolerance) const;

    /// None when `entity` has no Character.
    [[nodiscard]] std::optional<CharacterState> characterState(Entity entity) const;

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

    [[nodiscard]] const std::vector<ScriptSource>& scripts() const noexcept { return scripts_; }
    /// The most recent script failures (at most kMaxScriptErrors), oldest first. Diagnostics
    /// only: not part of the simulation state.
    [[nodiscard]] const std::vector<ScriptError>& scriptErrors() const noexcept {
        return scriptErrors_;
    }
    static constexpr std::size_t kMaxScriptErrors = 64;

    /// The action input ticks currently read (SetActionState).
    [[nodiscard]] const ActionState& actions() const noexcept { return actions_; }

    /// XXH3 over the registry's canonical stream, the scripts, the physics state and the action
    /// input.
    [[nodiscard]] std::uint64_t stateHash() const;
    [[nodiscard]] const std::vector<JournalEntry>& journal() const noexcept { return journal_; }
    /// Increments on every applied command and rollback (renderer history resets, §21.2).
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }

    /// Interpolated render transform of an entity with a Transform.
    [[nodiscard]] Transform renderTransform(Entity entity) const;

    /// Replays the entries of `journal` recorded after `start` (Snapshot::transactions) for
    /// `ticks` ticks from `start`; returns the state hash after each. Fails when the start or a
    /// command does not apply, or an entry after the snapshot is stamped before its tick.
    [[nodiscard]] static Result<std::vector<std::uint64_t>>
    replay(const Snapshot& start, const std::vector<JournalEntry>& journal, std::uint64_t ticks,
           JobSystem* jobs = nullptr, CollisionLibrary* collision = nullptr);

    /// The library passed to create(), or null.
    [[nodiscard]] const CollisionLibrary* collision() const noexcept { return physics_.collision; }

private:
    World(Registry registry, std::vector<ScriptSource> scripts, EntityPhysics physics,
          JobSystem* jobs);

    [[nodiscard]] Result<CommandResult> execute(const Command& command);
    [[nodiscard]] Result<CommandResult> setScript(const SetScript& command);

    Registry registry_;
    EntityPhysics physics_;
    std::vector<physics::CharacterMove> moves_; ///< Per-tick scratch.
    ActionState actions_;
    std::optional<Snapshot> snapshot_;
    std::vector<Command> pending_; ///< Commands of the open transaction, in order.
    std::vector<JournalEntry> journal_;
    std::vector<ScriptSource> scripts_;                   ///< Sorted by name.
    std::unique_ptr<ScriptHost, ScriptHostDeleter> host_; ///< Compiled scripts_.
    std::vector<ScriptError> scriptErrors_;
    Schedule schedule_;
    JobSystem* jobs_;
    FixedStepClock clock_{kTicksPerSecond};
    std::uint64_t tickIndex_ = 0;
    std::uint64_t revision_ = 0;
    std::uint64_t transactions_ = 0; ///< Committed transactions, journaled or not.
    bool paused_ = false;
};

} // namespace kagami::runtime
