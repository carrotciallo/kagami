// SPDX-License-Identifier: Apache-2.0
#include "physics_sync.hpp"
#include "script_host.hpp"
#include "validation.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace kagami::runtime {
namespace {

// --- Validation (the command boundary; MCP input arrives here) --------------------------------

[[nodiscard]] Quat nlerp(const Quat& a, Quat b, float t) noexcept {
    // Equal ends return exactly: the blend and renormalization would move the last bits with `t`,
    // and the renderer keys lighting history on a light's bytes.
    if (a == b) {
        return b;
    }
    if ((a.x * b.x) + (a.y * b.y) + (a.z * b.z) + (a.w * b.w) < 0.0F) {
        b = Quat{-b.x, -b.y, -b.z, -b.w};
    }
    const float s = 1.0F - t;
    return normalize(Quat{(a.x * s) + (b.x * t), (a.y * s) + (b.y * t), (a.z * s) + (b.z * t),
                          (a.w * s) + (b.w * t)});
}

constexpr std::size_t kMaxNameBytes = sizeof(Name::value) - 1;

[[nodiscard]] Result<void> validatePhysics(const Registry& registry, const EntityPhysics& physics,
                                           const SpawnEntity& c) {
    if (c.joint) {
        if (auto valid = validateNewJoint(registry, *c.joint); !valid) {
            return valid;
        }
    }
    if (!c.rigidBody && !c.character) {
        return {};
    }
    if (c.rigidBody && c.character) {
        return makeError(ErrorCode::InvalidArgument, std::string(kBodyOrCharacter));
    }
    if (c.rigidBody) {
        if (auto valid = loadRigidBody(physics, *c.rigidBody); !valid) {
            return valid;
        }
    }
    if (c.character) {
        if (auto valid = validateCharacter(*c.character); !valid) {
            return valid;
        }
    }
    return validateRoom(physics, c.character.has_value());
}

[[nodiscard]] Result<void> validateScripting(const SpawnEntity& c) {
    if (c.script && !validScriptName(std::string_view(c.script->name.data(),
                                                      strnlen(c.script->name.data(), 64)))) {
        return makeError(ErrorCode::InvalidArgument,
                         "script names are 1-63 bytes of [A-Za-z0-9_.-]");
    }
    if (c.scriptState &&
        !std::ranges::all_of(c.scriptState->values, [](double v) { return std::isfinite(v); })) {
        return makeError(ErrorCode::InvalidArgument, "ScriptState values must be finite");
    }
    return {};
}

/// `validate(*component)` when there is one.
template <typename T, typename F>
[[nodiscard]] Result<void> validateOptional(const std::optional<T>& component, F&& validate) {
    return component ? std::forward<F>(validate)(*component) : Result<void>{};
}

/// The optional components of a spawn, before the registry changes.
[[nodiscard]] Result<void> validateComponents(const Registry& registry, const SpawnEntity& c) {
    if (c.light) {
        if (auto valid = validateLight(*c.light); !valid) {
            return valid;
        }
        if (auto valid = validateSun(registry, Entity{}, *c.light); !valid) {
            return valid;
        }
    }
    if (auto valid = validateScripting(c); !valid) {
        return valid;
    }
    if (c.spin) {
        if (auto valid = validateSpin(*c.spin); !valid) {
            return valid;
        }
        if (auto valid = validateSpinBody(c.rigidBody ? &*c.rigidBody : nullptr,
                                          c.character ? &*c.character : nullptr);
            !valid) {
            return valid;
        }
    }
    if (c.animator) {
        if (auto valid = validated(*c.animator, nullptr); !valid) {
            return std::unexpected(valid.error());
        }
    }
    return validateOptional(c.audioSource, validateAudioSource)
        .and_then([&] { return validateOptional(c.particleEmitter, validateParticleEmitter); })
        .and_then([&] {
            return validateOptional(
                c.decal, [&](const Decal& decal) { return validateNewDecal(registry, decal); });
        });
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, EntityPhysics& physics,
                                        const SpawnEntity& c) {
    auto transform = validated(c.transform);
    if (!transform) {
        return std::unexpected(transform.error());
    }
    if (c.name.size() > kMaxNameBytes) {
        return makeError(ErrorCode::InvalidArgument, "entity names hold at most 63 bytes");
    }
    // A Name is a NUL-padded 64-byte buffer and nameOf() reads it with strnlen, so an embedded NUL
    // would silently truncate the name rather than being rejected. This is the boundary where
    // caller text enters that buffer, so it is checked here once.
    if (c.name.contains('\0')) {
        return makeError(ErrorCode::InvalidArgument, "entity names cannot contain NUL");
    }
    if (auto valid = validateComponents(registry, c); !valid) {
        return std::unexpected(valid.error());
    }
    // Everything is validated before the registry changes: a failed command leaves no trace.
    if (auto valid = validatePhysics(registry, physics, c); !valid) {
        return std::unexpected(valid.error());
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
    if (c.script) {
        registry.set(entity, *c.script);
    }
    if (c.scriptState) {
        registry.set(entity, *c.scriptState);
    }
    if (c.particleEmitter) {
        registry.set(entity, *c.particleEmitter);
    }
    if (c.animator) {
        Animator animator = *c.animator;
        animator.previousTime = animator.time;
        registry.set(entity, animator);
    }
    if (c.audioSource) {
        registry.set(entity, *c.audioSource);
    }
    if (c.decal) {
        registry.set(entity, *c.decal);
    }
    if (c.rigidBody) {
        registry.set(entity, *c.rigidBody);
        addBody(physics, entity, *c.rigidBody, *transform);
    }
    if (c.character) {
        registry.set(entity, *c.character);
        addCharacter(physics, entity, *c.character, *transform);
    }
    if (c.joint) {
        registry.set(entity, *c.joint);
        syncJoint(physics, registry, entity);
    }
    return CommandResult{.entity = entity};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, EntityPhysics& physics,
                                        const RemoveEntity& c) {
    if (!registry.alive(c.entity)) {
        return makeError(ErrorCode::NotFound, "no entity with that id");
    }
    removePhysics(physics, registry, c.entity);
    detachJoints(registry, c.entity);
    registry.destroy(c.entity);
    return CommandResult{.entity = c.entity};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, EntityPhysics& physics,
                                        const SetTransform& c) {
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
    teleportPhysics(physics, registry, c.entity, *transform);
    return CommandResult{.entity = c.entity};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, EntityPhysics& /*physics*/,
                                        const SetLight& c) {
    auto* current = registry.get<Light>(c.entity);
    if (current == nullptr) {
        return makeError(ErrorCode::NotFound, "no light entity with that id");
    }
    if (auto valid = validateLight(c.light); !valid) {
        return std::unexpected(valid.error());
    }
    if (auto valid = validateSun(registry, c.entity, c.light); !valid) {
        return std::unexpected(valid.error());
    }
    *current = c.light;
    return CommandResult{.entity = c.entity};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, EntityPhysics& /*physics*/,
                                        const SetCamera& c) {
    auto placement =
        validated(Transform{.position = c.camera.position, .rotation = c.camera.rotation});
    if (!placement) {
        return std::unexpected(placement.error());
    }
    if (auto valid = validateCamera(c.camera); !valid) {
        return std::unexpected(valid.error());
    }
    auto& camera = registry.resource<Camera>();
    camera = c.camera;
    camera.rotation = placement->rotation;
    return CommandResult{};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, EntityPhysics& physics,
                                        const SetRigidBody& c) {
    auto* current = registry.get<RigidBody>(c.entity);
    if (current == nullptr) {
        return makeError(ErrorCode::NotFound, "no rigid body entity with that id");
    }
    if (auto valid = loadRigidBody(physics, c.body); !valid) {
        return std::unexpected(valid.error());
    }
    if (registry.get<Spin>(c.entity) != nullptr) {
        if (auto valid = validateSpinBody(&c.body, nullptr); !valid) {
            return std::unexpected(valid.error());
        }
    }
    *current = c.body;
    replaceBody(physics, c.entity, c.body);
    syncJointsOf(physics, registry, c.entity);
    return CommandResult{.entity = c.entity};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, EntityPhysics& /*physics*/,
                                        const SetCharacterInput& c) {
    if (registry.get<Character>(c.entity) == nullptr) {
        return makeError(ErrorCode::NotFound, "no character entity with that id");
    }
    if (auto valid = validateCharacterInput(c.input); !valid) {
        return std::unexpected(valid.error());
    }
    registry.set(c.entity, c.input);
    return CommandResult{.entity = c.entity};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, EntityPhysics& physics,
                                        const SetJoint& c) {
    auto* current = registry.get<Joint>(c.entity);
    if (current == nullptr) {
        return makeError(ErrorCode::NotFound, "no joint entity with that id");
    }
    if (auto valid = validateNewJoint(registry, c.joint); !valid) {
        return std::unexpected(valid.error());
    }
    *current = c.joint;
    syncJoint(physics, registry, c.entity);
    return CommandResult{.entity = c.entity};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, EntityPhysics& physics,
                                        const SetCharacter& c) {
    auto* current = registry.get<Character>(c.entity);
    if (current == nullptr) {
        return makeError(ErrorCode::NotFound, "no character entity with that id");
    }
    if (auto valid = validateCharacter(c.character); !valid) {
        return std::unexpected(valid.error());
    }
    *current = c.character;
    replaceCharacter(physics, c.entity, c.character);
    return CommandResult{.entity = c.entity};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, EntityPhysics& /*physics*/,
                                        const SetAnimator& c) {
    if (!registry.alive(c.entity)) {
        return makeError(ErrorCode::NotFound, "no entity with that id");
    }
    const auto animator = validated(c.animator, registry.get<Animator>(c.entity));
    if (!animator) {
        return std::unexpected(animator.error());
    }
    registry.set(c.entity, *animator);
    return CommandResult{.entity = c.entity};
}

[[nodiscard]] Result<CommandResult> run(Registry& registry, EntityPhysics& /*physics*/,
                                        const SetAudioSource& c) {
    if (!registry.alive(c.entity)) {
        return makeError(ErrorCode::NotFound, "no entity with that id");
    }
    if (auto valid = validateAudioSource(c.source); !valid) {
        return std::unexpected(valid.error());
    }
    registry.set(c.entity, c.source);
    return CommandResult{.entity = c.entity};
}

/// history (PreviousTransform <- Transform), spin (Transform rotation += rate * dt), animate
/// (Animator time += speed * dt), then sound (AudioSource time += pitch * dt).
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
    schedule.add(SystemDesc{
        .name = "animate",
        .access = {.writeComponents = componentMask<Animator>()},
        .run =
            [](SystemContext& context) {
                context.eachParallel<Animator>([](Entity, Animator& animator) {
                    animator.previousTime = animator.time;
                    animator.time += static_cast<double>(animator.speed) / World::kTicksPerSecond;
                });
            },
    });
    schedule.add(SystemDesc{
        .name = "sound",
        .access = {.writeComponents = componentMask<AudioSource>()},
        .run =
            [](SystemContext& context) {
                context.eachParallel<AudioSource>([](Entity, AudioSource& source) {
                    if (source.playing != 0) {
                        source.time += static_cast<double>(source.pitch) / World::kTicksPerSecond;
                    }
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
    registry.each<Joint>([&offset](Entity, Joint& joint) {
        if (!joint.b.isValid()) { // anchorB is in world space.
            joint.anchorB = joint.anchorB + offset;
        }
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

World::World(Registry registry, std::vector<ScriptSource> scripts, EntityPhysics physics,
             JobSystem* jobs)
    : registry_(std::move(registry)), physics_(std::move(physics)), scripts_(std::move(scripts)),
      host_(new ScriptHost), schedule_(simulation()), jobs_(jobs) {
    host_->load(scripts_);
}

Result<World> World::create(Registry initial, JobSystem* jobs, CollisionLibrary* collision) {
    if (auto loaded = validateLoaded(initial); !loaded) {
        return std::unexpected(loaded.error());
    }
    for (const Entity entity : initial.entities()) {
        if (auto* animator = initial.get<Animator>(entity); animator != nullptr) {
            animator->previousTime = animator->time;
        }
        auto* transform = initial.get<Transform>(entity);
        if (transform == nullptr) {
            continue;
        }
        // Scene input: physics needs a finite placement and an exactly normalized rotation.
        if (initial.get<RigidBody>(entity) != nullptr ||
            initial.get<Character>(entity) != nullptr) {
            auto placement = validated(*transform);
            if (!placement) {
                return std::unexpected(placement.error());
            }
            *transform = *placement;
        }
        initial.set(entity, PreviousTransform{.value = *transform});
    }
    auto physics = createPhysics(jobs, collision);
    if (!physics) {
        return std::unexpected(physics.error());
    }
    if (auto built = rebuildPhysics(*physics, initial); !built) {
        return std::unexpected(built.error());
    }
    return World(std::move(initial), {}, std::move(*physics), jobs);
}

Result<World> World::create(const Snapshot& snapshot, JobSystem* jobs,
                            CollisionLibrary* collision) {
    for (std::size_t i = 0; i < snapshot.scripts.size(); ++i) {
        const ScriptSource& script = snapshot.scripts[i];
        if (!validScriptName(script.name) || script.source.size() > kMaxScriptBytes ||
            (i > 0 && snapshot.scripts[i - 1].name >= script.name)) {
            return makeError(ErrorCode::InvalidArgument, "snapshot scripts are malformed");
        }
        if (auto compiled = ScriptHost::compile(script.source); !compiled) {
            return std::unexpected(compiled.error());
        }
    }
    if (auto valid = validateActionState(snapshot.actions); !valid) {
        return std::unexpected(valid.error());
    }
    if (auto loaded = validateLoaded(snapshot.registry); !loaded) {
        return std::unexpected(loaded.error());
    }
    auto physics = createPhysics(jobs, collision);
    if (!physics) {
        return std::unexpected(physics.error());
    }
    if (!snapshot.assets.empty()) {
        if (collision == nullptr) {
            return makeError(ErrorCode::InvalidArgument,
                             "the snapshot uses cooked colliders or physics materials and needs a "
                             "collision library");
        }
        if (auto same = collision->check(snapshot.assets); !same) {
            return std::unexpected(same.error());
        }
    }
    if (auto restored = restorePhysics(*physics, snapshot.registry, snapshot.physics); !restored) {
        return std::unexpected(restored.error());
    }
    World world(snapshot.registry, snapshot.scripts, std::move(*physics), jobs);
    world.tickIndex_ = snapshot.tick;
    world.soundEvents_ = {SoundRewind{.tick = snapshot.tick}};
    world.actions_ = snapshot.actions;
    world.transactions_ = snapshot.transactions;
    return world;
}

Snapshot World::snapshot() const {
    BinaryWriter physics;
    savePhysics(physics_, physics);
    return Snapshot{.registry = registry_,
                    .scripts = scripts_,
                    .physics = physics.take(),
                    .assets = physics_.collision != nullptr
                                  ? physics_.collision->versions(registry_, contacts())
                                  : std::vector<AssetVersion>{},
                    .tick = tickIndex_,
                    .actions = actions_,
                    .transactions = transactions_};
}

std::uint64_t World::stateHash() const {
    BinaryWriter state;
    registry_.writeCanonical(state);
    state.u64(scripts_.size());
    for (const ScriptSource& script : scripts_) {
        state.string(script.name);
        state.string(script.source);
    }
    savePhysics(physics_, state);
    write(state, actions_);
    return hash64(state.view());
}

Result<CommandResult> World::execute(const Command& command) {
    return std::visit(
        [this]<typename C>(const C& c) -> Result<CommandResult> {
            if constexpr (std::is_same_v<C, SetActionState>) {
                if (auto valid = validateActionState(c.state); !valid) {
                    return std::unexpected(valid.error());
                }
                actions_ = c.state;
                return CommandResult{};
            } else if constexpr (std::is_same_v<C, SetScript>) {
                return setScript(c);
            } else if constexpr (std::is_same_v<C, SetUiValue>) {
                return ScriptHost::writeUiValue(registry_, physics_, c).transform([&] {
                    return CommandResult{.entity = c.entity};
                });
            } else if constexpr (std::is_same_v<C, CallUiScript>) {
                return host_->invoke(registry_, physics_, tickIndex_, c, soundEvents_)
                    .transform([&] { return CommandResult{.entity = c.entity}; });
            } else {
                return run(registry_, physics_, c);
            }
        },
        command);
}

Result<CommandResult> World::apply(const Command& command) {
    auto result = execute(command);
    if (!result) {
        return result;
    }
    if (!std::holds_alternative<SetActionState>(command)) {
        ++revision_; // Input is not a scene edit: renderer history stays valid.
    }
    if (snapshot_) {
        pending_.push_back(command);
    } else {
        journal_.push_back(
            JournalEntry{.tick = tickIndex_, .transaction = ++transactions_, .command = command});
    }
    return result;
}

Result<void> World::begin() {
    if (snapshot_) {
        return makeError(ErrorCode::InvalidArgument, "a transaction is already open");
    }
    snapshot_ = snapshot();
    return {};
}

Result<void> World::commit() {
    if (!snapshot_) {
        return makeError(ErrorCode::InvalidArgument, "no open transaction");
    }
    ++transactions_;
    for (Command& command : pending_) {
        journal_.push_back(JournalEntry{
            .tick = tickIndex_, .transaction = transactions_, .command = std::move(command)});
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
    // Structure from the registry (bodies added, removed or reconfigured since begin) under the
    // saved physics ids, then the step state. Both come from this world, so neither can fail.
    registry_ = std::move(snapshot_->registry);
    scripts_ = std::move(snapshot_->scripts);
    host_->load(scripts_);
    actions_ = snapshot_->actions;
    const bool restored = restorePhysics(physics_, registry_, snapshot_->physics).has_value();
    KAGAMI_ASSERT(restored, "rollback snapshot does not match its world");
    std::erase_if(soundEvents_, [&](const SoundEvent& event) {
        return std::visit([&](const auto& e) { return e.tick >= snapshot_->tick; }, event);
    });
    soundEvents_.emplace_back(SoundRewind{.tick = snapshot_->tick});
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
    host_->run(registry_, physics_, tickIndex_, scriptErrors_, soundEvents_);
    stepPhysics(physics_, registry_, kTickSeconds, moves_);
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

Result<std::vector<std::uint64_t>> World::replay(const Snapshot& start,
                                                 const std::vector<JournalEntry>& journal,
                                                 std::uint64_t ticks, JobSystem* jobs,
                                                 CollisionLibrary* collision) {
    auto world = create(start, jobs, collision);
    if (!world) {
        return std::unexpected(world.error());
    }
    std::vector<std::uint64_t> hashes;
    hashes.reserve(ticks);
    auto next = std::ranges::find_if(journal, [&start](const JournalEntry& entry) {
        return entry.transaction > start.transactions;
    });
    if (next != journal.end() && next->tick < start.tick) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("journal entry at tick {} follows a snapshot at tick {}",
                                     next->tick, start.tick));
    }
    for (std::uint64_t i = 0; i < ticks; ++i) {
        for (; next != journal.end() && next->tick == world->tickIndex(); ++next) {
            if (auto applied = world->execute(next->command); !applied) {
                return makeError(ErrorCode::InvalidArgument,
                                 std::format("journal command at tick {} failed: {}", next->tick,
                                             applied.error().message));
            }
        }
        world->tick();
        hashes.push_back(world->stateHash());
    }
    return hashes;
}

} // namespace kagami::runtime
