// SPDX-License-Identifier: Apache-2.0
#pragma once

// The simulation world (docs/data_model.md §2): a Registry advanced by a 60 Hz fixed-step
// Schedule (history, spin, animate, sound) followed by a Tier 1 physics step (Charter §15), with
// render interpolation, a per-tick state hash over registry and physics state, and frame-boundary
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
#include <kagami/navigation/navmesh.hpp>
#include <kagami/physics/world.hpp>
#include <kagami/runtime/actions.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/nav_tiles.hpp>
#include <kagami/runtime/schedule.hpp>
#include <kagami/runtime/simulation_library.hpp>
#include <kagami/runtime/ui_values.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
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
    std::optional<Flurry> flurry;
    std::optional<Decal> decal;         ///< At most kMaxDecals per world.
    std::optional<Mirror> mirror;       ///< At most kMaxMirrors per world.
    std::optional<FogVolume> fogVolume; ///< At most kMaxFogVolumes per world.
    std::optional<Joint> joint;         ///< Between entities that exist already.
    std::optional<Animator> animator;
    std::optional<AnimationGraph> animationGraph; ///< Instead of an Animator.
    std::optional<IkTarget> ikTarget;
    std::optional<FootIk> footIk;
    std::optional<VirtualCamera> virtualCamera;
    std::optional<CameraRig> cameraRig; ///< Without a RigidBody or Character.
    std::optional<Sequence> sequence;
    std::optional<NavBlocker> navBlocker;
    std::optional<NavAgent> navAgent; ///< Walks when the entity has a Character.
    std::optional<AudioSource> audioSource;
    std::optional<Persistent> persistent; ///< Its key is not 0 and new to the world.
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
/// Replaces a character (capsule, slope, groups), keeping its place and velocity.
struct SetCharacter {
    Entity entity;
    Character character;
};
/// Replaces or adds an Animator. A new clip or time shows at once, without interpolation.
struct SetAnimator {
    Entity entity;
    Animator animator;
};

/// Replaces or adds an AnimationGraph.
struct SetAnimationGraph {
    Entity entity;
    AnimationGraph graph;
};
/// Replaces or adds an IkTarget.
struct SetIkTarget {
    Entity entity;
    IkTarget target;
};
/// Replaces or adds a FootIk.
struct SetFootIk {
    Entity entity;
    FootIk feet;
};
/// Replaces or adds a VirtualCamera.
struct SetVirtualCamera {
    Entity entity;
    VirtualCamera camera;
};
/// Replaces or adds a CameraRig.
struct SetCameraRig {
    Entity entity;
    CameraRig rig;
};
/// Replaces or adds a Sequence.
struct SetSequence {
    Entity entity;
    Sequence sequence;
};
/// Replaces or adds a NavBlocker.
struct SetNavBlocker {
    Entity entity;
    NavBlocker blocker;
};
/// Replaces or adds a NavAgent, which asks for a new path.
struct SetNavAgent {
    Entity entity;
    NavAgent agent;
};
struct SetNavigation {
    Navigation navigation;
};
/// Replaces or adds an AudioSource.
struct SetAudioSource {
    Entity entity;
    AudioSource source;
};
struct SetAudioMix {
    AudioMix mix;
};
/// Starts music from its beginning or, when that asset plays already, changes to another of its
/// states at the next bar line (docs/gameplay.md §8). A null asset ends the music.
struct SetMusic {
    Guid asset;
    std::string state; ///< At most 63 bytes; empty is the first.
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
/// Creates the entities of the prefab (a cooked scene) `prefab`, moved and turned as a whole
/// (docs/gameplay.md §4). The result names the first.
struct SpawnPrefab {
    Guid prefab;
    Vec3d position;
    Quat rotation;
    std::string name; ///< Of the first entity, at most 63 bytes; empty keeps the prefab's.
    std::optional<ScriptState> state; ///< Of the first entity; none keeps the prefab's.
};
/// Queues a message for the entity's script (docs/gameplay.md §3).
struct SendMessage {
    Entity entity;
    std::string name; ///< 1-31 bytes.
    double value = 0.0;
    double delay = 0.0; ///< Seconds, in [0, 3600].
};
/// Replaces the world by the scene `scene`, which becomes the resource Level: removes every entity
/// but `keep`, with the messages to them, creates those of the scene in its order and takes its
/// resources (docs/gameplay.md §5). A failure changes nothing. The result names the first of the
/// scene.
struct LoadLevel {
    Guid scene;
    std::vector<Entity> keep;
};
/// The state of an entity with a Persistent component; what it lacked stays empty.
struct SavedEntity {
    std::uint32_t key = 0;
    std::optional<Transform> transform;
    std::optional<ScriptState> state;
};
/// A saved game in one level.
struct SavedState {
    Guid level;
    std::vector<SavedEntity> entities;  ///< By key.
    std::vector<std::uint32_t> removed; ///< Keys of the level that are gone, ascending.
};
/// Puts the entities of a saved game back, in its level: places them at rest, sets their
/// ScriptState and removes those that were gone. Skips keys that the level does not have.
struct RestoreState {
    SavedState state;
};
/// Loading and ticks set these, so no edit names them.
[[nodiscard]] constexpr bool derivedComponent(std::uint32_t id) noexcept {
    return id == kComponentId<PreviousTransform>;
}
[[nodiscard]] constexpr bool derivedResource(std::uint32_t id) noexcept {
    return id == kResourceId<PreviousCamera> || id == kResourceId<CameraView> ||
           id == kResourceId<Level>;
}
/// A component of an entity as the bytes of its struct; without any, it goes.
struct ComponentEdit {
    Entity entity;
    std::uint32_t component = 0; ///< Schema id; not a derivedComponent().
    std::vector<std::byte> value;
};
struct ResourceEdit {
    std::uint32_t resource = 0; ///< Schema id; not a derivedResource().
    std::vector<std::byte> value;
};
/// Changes any components, resources and entities at once, as an editor does: all of it, or
/// nothing when the result breaks a rule. Entities that change start at rest, like in a scene that
/// was just loaded.
struct EditScene {
    std::uint32_t created = 0; ///< New entities, empty at first: Registry::upcoming(0) and on.
    std::vector<ComponentEdit> components;
    std::vector<ResourceEdit> resources;
    std::vector<Entity> removed;
};
/// Copyable heap box for large Command alternatives (SpawnEntity) so small entries such as
/// SetActionState do not pay for SpawnEntity's footprint. Always holds a value.
template <typename T>
class Box {
public:
    Box() : value_(std::make_unique<T>()) {}
    explicit Box(T value) : value_(std::make_unique<T>(std::move(value))) {}
    Box(const Box& other) : value_(std::make_unique<T>(*other.value_)) {}
    Box& operator=(const Box& other) {
        if (this != &other) {
            if (value_) {
                *value_ = *other.value_;
            } else {
                value_ = std::make_unique<T>(*other.value_);
            }
        }
        return *this;
    }
    Box(Box&&) noexcept = default;
    Box& operator=(Box&&) noexcept = default;
    ~Box() = default;

    [[nodiscard]] T& operator*() noexcept { return *value_; }
    [[nodiscard]] const T& operator*() const noexcept { return *value_; }
    [[nodiscard]] T* operator->() noexcept { return value_.get(); }
    [[nodiscard]] const T* operator->() const noexcept { return value_.get(); }

private:
    std::unique_ptr<T> value_;
};

using Command =
    std::variant<Box<SpawnEntity>, RemoveEntity, SetTransform, SetLight, SetCamera, SetRigidBody,
                 SetCharacterInput, SetActionState, SetScript, SetUiValue, CallUiScript, SetJoint,
                 SetCharacter, SetAnimator, SetAnimationGraph, SetIkTarget, SetFootIk,
                 SetVirtualCamera, SetCameraRig, SetSequence, SetNavBlocker, SetNavAgent,
                 SetNavigation, SetAudioSource, SetAudioMix, SetMusic, SpawnPrefab, SendMessage,
                 LoadLevel, RestoreState, EditScene>;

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
/// Fails when `source` is longer than that or does not compile.
[[nodiscard]] Result<void> checkScript(std::string_view source);

/// A script tick that failed (Luau error or instruction/memory budget overrun); only that
/// entity's handler was aborted, and none of its writes of that tick were applied. Or what a
/// Sequence cannot play in this world.
struct ScriptError {
    std::uint64_t tick = 0;
    Entity entity;
    std::string message;
};

/// A message for `event(self, event)` of a script. The delay makes it a timer.
struct Message {
    std::uint64_t tick = 0; ///< That delivers it.
    Entity to;
    Entity from; ///< Invalid: SendMessage.
    std::string name;
    double value = 0.0;
};
inline constexpr std::size_t kMaxMessages = 4096;
inline constexpr std::size_t kMaxMessageName = 31;

/// A sound that a script started with kagami.play_sound, or a Sequence.
struct SoundStart {
    std::uint64_t tick = 0; ///< That started it.
    Guid sound;
    float gain = 1.0F;
    float pitch = 1.0F;
    float minDistance = 1.0F;
    AudioBus bus = AudioBus::Effects;
    std::optional<Vec3d> position; ///< None: at the listener's ears.
};
/// The world went back to `tick`: what started then or later never happened.
struct SoundRewind {
    std::uint64_t tick = 0;
};
/// For the audio player; not part of the simulation state.
using SoundEvent = std::variant<SoundStart, SoundRewind>;

/// Everything a tick reads: the registry, the loaded scripts, the physics step state, the pending
/// messages and the action input, at a tick index.
struct Snapshot {
    Registry registry;
    std::vector<ScriptSource> scripts; ///< Sorted by name.
    std::vector<std::byte> physics;    ///< Entity physics ids, then physics::World::saveState().
    /// The colliders and physics materials the registry uses, and the prefabs and scripts loaded so
    /// far. A command or script may name others after the snapshot.
    std::vector<AssetVersion> assets;
    std::uint64_t tick = 0;
    ActionState actions;
    std::vector<Message> messages; ///< Not delivered yet: by tick, then in the order of sending.
    /// Committed transactions when taken: replay skips journal entries numbered up to this, so it
    /// accepts the whole world journal or only the entries recorded after the snapshot.
    std::uint64_t transactions = 0;
};

/// What a command changed, for history resets and MCP replies.
struct CommandResult {
    Entity entity; ///< Spawned / affected entity (invalid for camera edits).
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

/// The names that scripts and MCP use.
[[nodiscard]] std::string_view nameOf(physics::ContactPhase phase) noexcept;
[[nodiscard]] std::string_view nameOf(physics::GroundState ground) noexcept;

/// The box, sphere or capsule of a RigidBody, for queries. Fails when it is invalid or a Collider.
[[nodiscard]] Result<physics::ShapeDesc> queryShape(const RigidBody& body);

/// The text of a string64 field.
[[nodiscard]] std::string_view textOf(const std::array<char, 64>& field) noexcept;
/// The name of an entity, or an empty view.
[[nodiscard]] std::string_view nameOf(const Registry& registry, Entity entity) noexcept;
/// Moves every entity Transform, joint to the world, CameraRig box, NavAgent goal, the Navigation
/// box and the Camera by `offset` (places a scene in the world).
void translateScene(Registry& registry, const Vec3d& offset);

/// The Tier 1 physics world of a World and the physics ids of its entities. Ids are dense and
/// independent of entity indices (runtime/src/physics_sync.hpp).
struct EntityPhysics {
    physics::World world;
    SimulationLibrary* library = nullptr;          ///< Null: components cannot name cooked assets.
    std::vector<physics::BodyId> bodyOf;           ///< By entity index, with characters.
    std::vector<physics::CharacterId> characterOf; ///< By entity index; invalid when none.
    std::vector<Entity> ownerOf;                   ///< By body slot: the entity of the body.
    std::uint64_t staticEdits = 0; ///< Grows with every change of a static body; no state.
};

class Navigator;
struct NavigatorDeleter {
    void operator()(Navigator* navigator) const noexcept;
};
class ScriptHost;
struct ScriptWorld;
struct ScriptHostDeleter {
    void operator()(ScriptHost* host) const noexcept;
};

class World {
public:
    static constexpr std::uint32_t kTicksPerSecond = 60;

    /// Every entity with a Transform gets a PreviousTransform equal to it; physics bodies start
    /// at rest. Fails on invalid physics components or placements (rotations of physics
    /// entities are normalized). `jobs` may be null. `library` resolves the colliders and physics
    /// materials of RigidBody, the scripts whose name is a GUID and the prefabs, and must outlive
    /// the world; without it, a body that names an asset is an error.
    [[nodiscard]] static Result<World> create(Registry initial, JobSystem* jobs = nullptr,
                                              SimulationLibrary* library = nullptr);
    /// Resumes from a snapshot exactly. Fails when its components are invalid, when `library`
    /// holds other content for its assets, or when its physics state belongs to other bodies or
    /// characters. The physics state bytes themselves are
    /// trusted: they must come from snapshot() of the same binary (Jolt parses them).
    [[nodiscard]] static Result<World> create(const Snapshot& snapshot, JobSystem* jobs = nullptr,
                                              SimulationLibrary* library = nullptr);

    [[nodiscard]] Snapshot snapshot() const;

    [[nodiscard]] const Registry& registry() const noexcept { return registry_; }
    [[nodiscard]] const Camera& camera() const noexcept { return registry_.resource<Camera>(); }
    /// camera() between the last two ticks, as renderTransform().
    [[nodiscard]] Camera renderCamera() const;
    [[nodiscard]] const Environment& environment() const noexcept {
        return registry_.resource<Environment>();
    }

    /// Applies a command now (call at a frame boundary). Outside a transaction it commits
    /// immediately as a single-command transaction, and is appended to journal() when journaling()
    /// is enabled.
    [[nodiscard]] Result<CommandResult> apply(const Command& command);
    [[nodiscard]] Result<CommandResult> apply(const SpawnEntity& command) {
        return apply(Command(Box<SpawnEntity>(command)));
    }
    [[nodiscard]] Result<CommandResult> apply(SpawnEntity&& command) {
        return apply(Command(Box<SpawnEntity>(std::move(command))));
    }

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

    /// The contact events of the last tick, sorted by entity pair (docs/physics.md §4).
    /// entityFromPacked() gives the entities of `a` and `b`; after an Exit they may be gone.
    /// Valid until the next tick or rollback.
    [[nodiscard]] std::span<const physics::ContactEvent> contacts() const noexcept {
        return physics_.world.contacts();
    }

    /// For rays, sweeps and overlaps over the RigidBody shapes and Character capsules as last
    /// applied (live edits of an open transaction included). A body's `user` is its packed entity.
    [[nodiscard]] const physics::World& physicsWorld() const noexcept { return physics_.world; }
    /// physics::World::overlapShape() for any number of entities.
    [[nodiscard]] Result<std::vector<Entity>>
    overlapShape(const physics::ShapeDesc& shape, const physics::Pose& pose, float tolerance,
                 const physics::QueryFilter& filter = {}) const;
    /// The entities whose bodies the RigidBody of `entity` penetrates deeper than `tolerance`
    /// meters, without sensors; empty when it has none.
    [[nodiscard]] std::vector<Entity> overlaps(Entity entity, float tolerance) const;

    /// The shortest way for the agents of the resource Navigation, over the static bodies and
    /// blockers as last applied. None when it is not active, or `from` or `to` is not near the
    /// mesh.
    [[nodiscard]] std::optional<navigation::Path> findPath(const Vec3d& from,
                                                           const Vec3d& to) const;
    /// The tiles of the navigation mesh, for the cooker.
    [[nodiscard]] NavTiles navTiles() const;
    /// The sides of the polygons of the navigation mesh, to look at. Empty without a mesh.
    [[nodiscard]] std::vector<std::array<Vec3d, 2>> navigationEdges() const;

    /// None when `entity` has no Character.
    [[nodiscard]] std::optional<CharacterState> characterState(Entity entity) const;

    /// Pauses ticks independent of transactions (accumulating captures).
    void setPaused(bool paused) noexcept { paused_ = paused; }
    [[nodiscard]] bool ticking() const noexcept { return !paused_ && !snapshot_.has_value(); }

    /// Adds wall time and runs the due ticks (none while paused), up to one whose scripts ask for
    /// a level. Returns the tick count. `beforeTick` applies the input of the next tick; its
    /// argument is how many nanoseconds before now that tick ends.
    std::uint32_t advance(std::uint64_t elapsedNanoseconds,
                          const std::function<void(std::uint64_t)>& beforeTick = {});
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
    /// The physics limit overflow that paused the world, if any. Diagnostics only: not part of
    /// the simulation state.
    [[nodiscard]] const std::optional<Error>& physicsError() const noexcept {
        return physicsError_;
    }

    /// The sound events since the last call, oldest first: of kMaxSoundEvents at most, the latest.
    /// The first of a new world is a SoundRewind to its tick.
    [[nodiscard]] std::vector<SoundEvent> takeSoundEvents() {
        return std::exchange(soundEvents_, {});
    }
    static constexpr std::size_t kMaxSoundEvents = 256;

    /// The level that a script asked for with kagami.load_level, if still pending, with those of
    /// its `keep` that are still alive. Not part of the simulation state.
    [[nodiscard]] std::optional<LoadLevel> levelRequest() const;
    /// Takes and clears the pending level request. The application answers with LoadLevel, when
    /// AssetLibrary::preload() is done.
    [[nodiscard]] std::optional<LoadLevel> takeLevelRequest();

    /// The saved game of the loaded level. Fails without one.
    [[nodiscard]] Result<SavedState> saveState() const;

    /// The action input ticks currently read (SetActionState).
    [[nodiscard]] const ActionState& actions() const noexcept { return actions_; }

    /// Messages not delivered yet, by tick and then in the order of sending.
    [[nodiscard]] const std::vector<Message>& messages() const noexcept { return messages_; }

    /// XXH3 over the registry's canonical stream, the scripts, the physics state, the action input
    /// and the pending messages.
    [[nodiscard]] std::uint64_t stateHash() const;
    /// Command journaling is opt-in (off by default; on for MCP and replay recording).
    void setJournaling(bool enabled) noexcept { journaling_ = enabled; }
    [[nodiscard]] bool journaling() const noexcept { return journaling_; }
    void clearJournal() noexcept { journal_.clear(); }
    [[nodiscard]] const std::vector<JournalEntry>& journal() const noexcept { return journal_; }
    /// Monotonic id of the latest committed non-empty transaction (0 before the first).
    [[nodiscard]] std::uint64_t transactions() const noexcept { return transactions_; }
    /// Increments on every rollback and applied command that edits the scene (renderer history
    /// resets, §21.2): not on input, messages, calls and values of scripts, or music.
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }

    /// Interpolated render transform of an entity with a Transform.
    [[nodiscard]] Transform renderTransform(Entity entity) const;

    /// Replays the entries of `journal` recorded after `start` (Snapshot::transactions) for
    /// `ticks` ticks from `start`; returns the state hash after each. Fails when the start or a
    /// command does not apply, or an entry after the snapshot is stamped before its tick.
    [[nodiscard]] static Result<std::vector<std::uint64_t>>
    replay(const Snapshot& start, const std::vector<JournalEntry>& journal, std::uint64_t ticks,
           JobSystem* jobs = nullptr, SimulationLibrary* library = nullptr);

    /// The library passed to create(), or null.
    [[nodiscard]] SimulationLibrary* library() const noexcept { return physics_.library; }

private:
    World(Registry registry, std::vector<ScriptSource> scripts, EntityPhysics physics,
          JobSystem* jobs);

    [[nodiscard]] Result<CommandResult> execute(const Command& command);
    [[nodiscard]] Result<CommandResult> setScript(const SetScript& command);
    [[nodiscard]] Result<CommandResult> spawn(const SpawnEntity& command);
    [[nodiscard]] Result<CommandResult> spawn(const SpawnPrefab& command);
    [[nodiscard]] Result<CommandResult> send(const SendMessage& command);
    [[nodiscard]] Result<CommandResult> load(const LoadLevel& command);
    [[nodiscard]] Result<CommandResult> edit(const EditScene& command);
    /// What scripts read and change, for one tick or call.
    [[nodiscard]] ScriptWorld scriptWorld() noexcept;

    Registry registry_;
    EntityPhysics physics_;
    std::vector<physics::CharacterMove> moves_; ///< Per-tick scratch.
    ActionState actions_;
    std::optional<Snapshot> snapshot_;
    std::vector<Command> pending_; ///< Commands of the open transaction, in order.
    std::vector<JournalEntry> journal_;
    std::vector<ScriptSource> scripts_;                      ///< Sorted by name.
    std::unique_ptr<ScriptHost, ScriptHostDeleter> host_;    ///< Compiled scripts_.
    std::unique_ptr<Navigator, NavigatorDeleter> navigator_; ///< Remembers the mesh; no state.
    std::vector<ScriptError> scriptErrors_;
    std::optional<Error> physicsError_;
    std::vector<SoundEvent> soundEvents_{SoundRewind{}};
    std::vector<Message> messages_; ///< By tick, then in the order of sending.
    std::optional<LoadLevel> levelRequest_;
    Schedule schedule_;
    JobSystem* jobs_;
    FixedStepClock clock_{kTicksPerSecond};
    std::uint64_t tickIndex_ = 0;
    std::uint64_t revision_ = 0;
    std::uint64_t transactions_ = 0; ///< Committed non-empty transactions, journaled or not.
    bool journaling_ = false;
    bool transactionCommands_ = false; ///< Whether the open transaction applied any command.
    bool paused_ = false;
};

} // namespace kagami::runtime
