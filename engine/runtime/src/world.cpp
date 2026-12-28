// SPDX-License-Identifier: Apache-2.0
#include "animate.hpp"
#include "camera.hpp"
#include "commands.hpp"
#include "edit_scene.hpp"
#include "level.hpp"
#include "navigate.hpp"
#include "physics_sync.hpp"
#include "script_host.hpp"
#include "sequence.hpp"
#include "soundtrack.hpp"
#include "structure.hpp"
#include "validation.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/core/log.hpp>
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

/// The pending messages of a snapshot from outside.
[[nodiscard]] Result<void> validateMessages(const Snapshot& snapshot) {
    const std::vector<Message>& messages = snapshot.messages;
    const bool ordered = std::ranges::is_sorted(messages, {}, &Message::tick) &&
                         (messages.empty() || messages.front().tick >= snapshot.tick);
    if (!ordered || messages.size() > kMaxMessages ||
        !std::ranges::all_of(messages, [&](const Message& message) {
            return validateMessage(message).has_value() &&
                   snapshot.registry.get<Script>(message.to) != nullptr;
        })) {
        return makeError(ErrorCode::InvalidArgument, "snapshot messages are malformed");
    }
    return {};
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

/// What ticks need for the clips, graphs and sequences of every entity.
[[nodiscard]] Result<void> loadPlayed(SimulationLibrary* library, const Registry& registry) {
    for (const Entity entity : registry.entities()) {
        if (auto loaded = loadMotion(library, MotionParts::of(registry, entity)); !loaded) {
            return loaded;
        }
        const auto* sequence = registry.get<Sequence>(entity);
        if (sequence == nullptr) {
            continue;
        }
        if (auto loaded = loadSequence(library, *sequence); !loaded) {
            return loaded;
        }
    }
    return {};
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
    registry.each<CameraRig>([&offset](Entity, CameraRig& rig) {
        rig.boundsMin = rig.boundsMin + offset;
        rig.boundsMax = rig.boundsMax + offset;
    });
    registry.each<NavAgent>([&offset](Entity, NavAgent& agent) { moveAgent(agent, offset); });
    auto& navigation = registry.resource<Navigation>();
    navigation.boundsMin = navigation.boundsMin + offset;
    navigation.boundsMax = navigation.boundsMax + offset;
    registry.resource<Camera>().position = registry.resource<Camera>().position + offset;
}

std::string_view textOf(const std::array<char, 64>& field) noexcept {
    const std::string_view text(field.data(), field.size());
    return text.substr(0, text.find('\0'));
}

std::string_view nameOf(const Registry& registry, Entity entity) noexcept {
    const Name* name = registry.get<Name>(entity);
    return name != nullptr ? textOf(name->value) : std::string_view{};
}

World::World(Registry registry, std::vector<ScriptSource> scripts, EntityPhysics physics,
             JobSystem* jobs)
    : registry_(std::move(registry)), physics_(std::move(physics)), scripts_(std::move(scripts)),
      host_(new ScriptHost), navigator_(new Navigator(jobs)), schedule_(simulation()), jobs_(jobs) {
}

Result<World> World::create(Registry initial, JobSystem* jobs, SimulationLibrary* library) {
    if (auto loaded = validateLoaded(initial); !loaded) {
        return std::unexpected(loaded.error());
    }
    for (const Entity entity : initial.entities()) {
        settlePlayback(initial, entity);
        auto* transform = initial.get<Transform>(entity);
        if (transform == nullptr) {
            continue;
        }
        *transform = *validated(*transform); // Normalizes the rotation.
        initial.set(entity, PreviousTransform{.value = *transform});
    }
    if (auto loaded = loadPlayed(library, initial); !loaded) {
        return std::unexpected(loaded.error());
    }
    auto physics = createPhysics(jobs, library);
    if (!physics) {
        return std::unexpected(physics.error());
    }
    if (auto built = rebuildPhysics(*physics, initial); !built) {
        return std::unexpected(built.error());
    }
    startView(initial, *physics);
    startMusic(initial.resource<Music>(), Music{}, 0);
    const Guid level = initial.resource<Level>().scene;
    if (library != nullptr && !level.isNull()) {
        if (auto loaded = library->preload(level); !loaded) {
            return std::unexpected(loaded.error());
        }
    }
    World world(std::move(initial), {}, std::move(*physics), jobs);
    world.host_->load({});
    if (auto loaded = world.host_->loadAssets(world.scripts_, library, world.registry_); !loaded) {
        return std::unexpected(loaded.error());
    }
    return world;
}

Result<World> World::create(const Snapshot& snapshot, JobSystem* jobs, SimulationLibrary* library) {
    std::vector<std::string> compiledScripts;
    compiledScripts.reserve(snapshot.scripts.size());
    for (std::size_t i = 0; i < snapshot.scripts.size(); ++i) {
        const ScriptSource& script = snapshot.scripts[i];
        if (!validScriptName(script.name) || script.source.size() > kMaxScriptBytes ||
            (i > 0 && snapshot.scripts[i - 1].name >= script.name)) {
            return makeError(ErrorCode::InvalidArgument, "snapshot scripts are malformed");
        }
        auto compiled = ScriptHost::compile(script.source);
        if (!compiled) {
            return std::unexpected(compiled.error());
        }
        compiledScripts.push_back(std::move(*compiled));
    }
    if (auto valid = validateActionState(snapshot.actions); !valid) {
        return std::unexpected(valid.error());
    }
    if (auto loaded = validateLoaded(snapshot.registry); !loaded) {
        return std::unexpected(loaded.error());
    }
    if (auto valid = validateMessages(snapshot); !valid) {
        return std::unexpected(valid.error());
    }
    for (const Camera& camera : {snapshot.registry.resource<PreviousCamera>().value,
                                 snapshot.registry.resource<CameraView>().from}) {
        if (auto valid = validateCamera(camera); !valid) {
            return std::unexpected(valid.error());
        }
    }
    auto physics = createPhysics(jobs, library);
    if (!physics) {
        return std::unexpected(physics.error());
    }
    if (!snapshot.assets.empty()) {
        if (library == nullptr) {
            return makeError(ErrorCode::InvalidArgument,
                             "the snapshot uses cooked colliders or physics materials and needs a "
                             "simulation library");
        }
        if (auto same = library->check(snapshot.assets); !same) {
            return std::unexpected(same.error());
        }
    }
    if (auto loaded = loadPlayed(library, snapshot.registry); !loaded) {
        return std::unexpected(loaded.error());
    }
    if (auto restored = restorePhysics(*physics, snapshot.registry, snapshot.physics); !restored) {
        return std::unexpected(restored.error());
    }
    World world(snapshot.registry, snapshot.scripts, std::move(*physics), jobs);
    world.host_->load(world.scripts_, compiledScripts);
    world.tickIndex_ = snapshot.tick;
    world.soundEvents_ = {SoundRewind{.tick = snapshot.tick}};
    world.actions_ = snapshot.actions;
    world.messages_ = snapshot.messages;
    world.transactions_ = snapshot.transactions;
    return world;
}

Snapshot World::snapshot() const {
    BinaryWriter physics;
    savePhysics(physics_, physics);
    return Snapshot{.registry = registry_,
                    .scripts = scripts_,
                    .physics = physics.take(),
                    .assets = physics_.library != nullptr
                                  ? physics_.library->versions(registry_, contacts())
                                  : std::vector<AssetVersion>{},
                    .tick = tickIndex_,
                    .actions = actions_,
                    .messages = messages_,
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
    state.u64(messages_.size());
    for (const Message& message : messages_) {
        write(state, message);
    }
    return hash64(state.view());
}

ScriptWorld World::scriptWorld() noexcept {
    return {.registry = &registry_,
            .physics = &physics_,
            .scripts = &scripts_,
            .messages = &messages_,
            .sounds = &soundEvents_,
            .level = &levelRequest_,
            .actions = &actions_,
            .navigator = navigator_.get(),
            .tick = tickIndex_};
}

Result<CommandResult> World::spawn(const SpawnEntity& command) {
    const std::optional<Guid> script =
        command.script && physics_.library != nullptr ? scriptAsset(*command.script) : std::nullopt;
    if (script) { // Before anything changes; then loadAssets() cannot fail.
        if (auto loaded = physics_.library->script(*script); !loaded) {
            return std::unexpected(loaded.error());
        }
    }
    auto spawned = runCommand(registry_, physics_, command);
    if (spawned && script) {
        const bool loaded = host_->loadAssets(scripts_, physics_.library, registry_).has_value();
        KAGAMI_ASSERT(loaded, "the script is resident");
    }
    return spawned;
}

Result<CommandResult> World::spawn(const SpawnPrefab& command) {
    if (physics_.library == nullptr) {
        return makeError(ErrorCode::InvalidArgument,
                         "this world has no simulation library for prefabs");
    }
    const auto prefab = physics_.library->prefab(command.prefab);
    if (!prefab) {
        return std::unexpected(prefab.error());
    }
    return validateSpawn(registry_, physics_, **prefab, command)
        .and_then([&] { return host_->loadAssets(scripts_, physics_.library, **prefab); })
        .transform([&] {
            return CommandResult{.entity = spawnPrefab(registry_, physics_, **prefab, command)};
        });
}

Result<CommandResult> World::edit(const EditScene& command) {
    auto edited = editedRegistry(registry_, physics_.library, command);
    if (!edited) {
        return std::unexpected(edited.error());
    }
    return host_->loadAssets(scripts_, physics_.library, *edited).transform([&] {
        applyEdit(registry_, physics_, messages_, std::move(*edited), command, tickIndex_);
        return CommandResult{};
    });
}

Result<CommandResult> World::load(const LoadLevel& command) {
    if (physics_.library == nullptr) {
        return makeError(ErrorCode::InvalidArgument,
                         "this world has no simulation library for levels");
    }
    const auto scene = physics_.library->prefab(command.scene);
    if (!scene) {
        return std::unexpected(scene.error());
    }
    return validateLevel(registry_, **scene, command)
        .and_then([&] { return host_->loadAssets(scripts_, physics_.library, **scene); })
        .transform([&] {
            return CommandResult{
                .entity = loadLevel(registry_, physics_, messages_, **scene, command, tickIndex_)};
        });
}

std::optional<LoadLevel> World::levelRequest() const {
    if (!levelRequest_) {
        return std::nullopt;
    }
    LoadLevel request = *levelRequest_;
    std::erase_if(request.keep, [this](Entity entity) { return !registry_.alive(entity); });
    return request;
}

std::optional<LoadLevel> World::takeLevelRequest() {
    auto request = levelRequest();
    levelRequest_.reset();
    return request;
}

Result<SavedState> World::saveState() const {
    const Guid level = registry_.resource<Level>().scene;
    if (physics_.library == nullptr || level.isNull()) {
        return makeError(ErrorCode::InvalidArgument, "no level is loaded");
    }
    return physics_.library->prefab(level).transform(
        [this](const Registry* scene) { return runtime::saveState(registry_, *scene); });
}

Result<CommandResult> World::send(const SendMessage& command) {
    if (registry_.get<Script>(command.entity) == nullptr) {
        return makeError(ErrorCode::NotFound, "no entity with that id and a Script");
    }
    if (messages_.size() >= kMaxMessages) {
        return makeError(ErrorCode::OutOfMemory,
                         std::format("a world holds at most {} messages", kMaxMessages));
    }
    Message message{.to = command.entity, .name = command.name, .value = command.value};
    if (auto valid = validateMessage(message); !valid) {
        return std::unexpected(valid.error());
    }
    // The next tick is the first that starts now or later.
    return delayTicks(command.delay).transform([&](std::uint64_t ticks) {
        message.tick = tickIndex_ + ticks;
        queueMessage(messages_, std::move(message));
        return CommandResult{.entity = command.entity};
    });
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
            } else if constexpr (std::is_same_v<C, RemoveEntity>) {
                if (!registry_.alive(c.entity)) {
                    return makeError(ErrorCode::NotFound, "no entity with that id");
                }
                removeEntity(registry_, physics_, messages_, c.entity);
                return CommandResult{.entity = c.entity};
            } else if constexpr (std::is_same_v<C, Box<SpawnEntity>>) {
                return spawn(*c);
            } else if constexpr (std::is_same_v<C, SpawnPrefab>) {
                return spawn(c);
            } else if constexpr (std::is_same_v<C, SendMessage>) {
                return send(c);
            } else if constexpr (std::is_same_v<C, LoadLevel>) {
                return load(c);
            } else if constexpr (std::is_same_v<C, EditScene>) {
                return edit(c);
            } else if constexpr (std::is_same_v<C, RestoreState>) {
                return restoreState(registry_, physics_, messages_, c.state).transform([] {
                    return CommandResult{};
                });
            } else if constexpr (std::is_same_v<C, SetMusic>) {
                return changeMusic(registry_.resource<Music>(), c, tickIndex_).transform([] {
                    return CommandResult{};
                });
            } else if constexpr (std::is_same_v<C, SetUiValue>) {
                return ScriptHost::writeUiValue(registry_, physics_, c).transform([&] {
                    return CommandResult{.entity = c.entity};
                });
            } else if constexpr (std::is_same_v<C, CallUiScript>) {
                return host_->invoke(scriptWorld(), c).transform([&] {
                    return CommandResult{.entity = c.entity};
                });
            } else {
                return runCommand(registry_, physics_, c);
            }
        },
        command);
}

namespace {

/// Whether the renderer drops its history. Not for input, and not for what only reaches scripts or
/// the music: a script changes the scene as it does in a tick, by motion.
[[nodiscard]] bool editsScene(const Command& command) {
    if (const auto* value = std::get_if<SetUiValue>(&command)) {
        return value->source != UiBindingSource::Luau;
    }
    return !std::holds_alternative<SetActionState>(command) &&
           !std::holds_alternative<SendMessage>(command) &&
           !std::holds_alternative<CallUiScript>(command) &&
           !std::holds_alternative<SetMusic>(command);
}

} // namespace

Result<CommandResult> World::apply(const Command& command) {
    auto result = execute(command);
    if (!result) {
        return result;
    }
    if (editsScene(command)) {
        ++revision_;
    }
    if (snapshot_) {
        if (journaling_) {
            pending_.push_back(command);
        }
        transactionCommands_ = true;
    } else {
        ++transactions_;
        if (journaling_) {
            journal_.push_back(
                JournalEntry{.tick = tickIndex_, .transaction = transactions_, .command = command});
        }
    }
    return result;
}

Result<void> World::begin() {
    if (snapshot_) {
        return makeError(ErrorCode::InvalidArgument, "a transaction is already open");
    }
    snapshot_ = snapshot();
    transactionCommands_ = false;
    return {};
}

Result<void> World::commit() {
    if (!snapshot_) {
        return makeError(ErrorCode::InvalidArgument, "no open transaction");
    }
    if (transactionCommands_) {
        ++transactions_;
        for (Command& command : pending_) {
            journal_.push_back(JournalEntry{
                .tick = tickIndex_, .transaction = transactions_, .command = std::move(command)});
        }
    }
    pending_.clear();
    transactionCommands_ = false;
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
    messages_ = std::move(snapshot_->messages);
    const bool restored = restorePhysics(physics_, registry_, snapshot_->physics).has_value();
    KAGAMI_ASSERT(restored, "rollback snapshot does not match its world");
    std::erase_if(soundEvents_, [&](const SoundEvent& event) {
        return std::visit([&](const auto& e) { return e.tick >= snapshot_->tick; }, event);
    });
    if (soundEvents_.size() == kMaxSoundEvents) {
        soundEvents_.erase(soundEvents_.begin());
    }
    soundEvents_.emplace_back(SoundRewind{.tick = snapshot_->tick});
    levelRequest_.reset();
    physicsError_.reset();
    snapshot_.reset();
    ++revision_;
    pending_.clear();
    transactionCommands_ = false;
    return {};
}

std::uint32_t World::advance(std::uint64_t elapsedNanoseconds,
                             const std::function<void(std::uint64_t)>& beforeTick) {
    if (!ticking()) {
        return 0;
    }
    const std::uint32_t ticks = clock_.advance(elapsedNanoseconds);
    constexpr double kTickNanoseconds = 1e9 / kTicksPerSecond;
    for (std::uint32_t i = 0; i < ticks; ++i) {
        if (beforeTick) {
            const auto laterTicks = static_cast<double>(ticks - 1 - i);
            beforeTick(static_cast<std::uint64_t>((laterTicks + clock_.interpolationAlpha()) *
                                                  kTickNanoseconds));
        }
        tick();
        if (levelRequest_ || paused_) {
            return i + 1;
        }
    }
    return ticks;
}

void World::tick() {
    KAGAMI_ASSERT(!snapshot_, "tick() called while a transaction is open");
    constexpr float kTickSeconds = 1.0F / static_cast<float>(kTicksPerSecond);
    schedule_.run(registry_, jobs_, kTickSeconds);
    stepSequences(scriptWorld(), scriptErrors_);
    advanceGraphs(registry_, physics_.library);
    host_->run(scriptWorld(), scriptErrors_);
    navigator_->stepAgents(registry_, physics_, kTickSeconds);
    moveByRoot(registry_, physics_.library);
    if (auto stepped = stepPhysics(physics_, registry_, kTickSeconds, moves_); !stepped) {
        physicsError_ = stepped.error();
        paused_ = true;
        logError("physics step failed at tick {}: {}", tickIndex_, stepped.error().message);
    } else {
        physicsError_.reset();
    }
    stepRigs(registry_, physics_, kTickSeconds);
    stepView(registry_, physics_.library, kTickSeconds);
    ++tickIndex_;
}

double World::interpolationAlpha() const noexcept {
    return ticking() ? clock_.interpolationAlpha() : 1.0;
}

Camera World::renderCamera() const {
    return blend(registry_.resource<PreviousCamera>().value, camera(), interpolationAlpha());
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
                                                 SimulationLibrary* library) {
    auto world = create(start, jobs, library);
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
        if (world->physicsError()) {
            return std::unexpected(*world->physicsError());
        }
        hashes.push_back(world->stateHash());
    }
    return hashes;
}

} // namespace kagami::runtime
