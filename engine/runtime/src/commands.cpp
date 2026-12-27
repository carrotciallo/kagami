// SPDX-License-Identifier: Apache-2.0
#include "commands.hpp"

#include "animate.hpp"
#include "camera.hpp"
#include "navigate.hpp"
#include "physics_sync.hpp"
#include "script_host.hpp"
#include "sequence.hpp"
#include "structure.hpp"
#include "validation.hpp"

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

// --- Validation (the command boundary; MCP input arrives here) --------------------------------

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
        if (auto valid = loadRigidBody(physics.library, *c.rigidBody); !valid) {
            return valid;
        }
    }
    if (c.character) {
        if (auto valid = validateCharacter(*c.character); !valid) {
            return valid;
        }
    }
    return validateRoom(physics, 1, c.character ? 1 : 0);
}

/// `validate(*component)` when there is one.
template <typename T, typename F>
[[nodiscard]] Result<void> validateOptional(const std::optional<T>& component, F&& validate) {
    return component ? std::forward<F>(validate)(*component) : Result<void>{};
}

[[nodiscard]] Result<void> validateScripting(const SpawnEntity& c) {
    if (c.script && !validScriptName(textOf(c.script->name))) {
        return makeError(ErrorCode::InvalidArgument,
                         "script names are 1-63 bytes of [A-Za-z0-9_.-]");
    }
    return validateOptional(c.scriptState, validateScriptState);
}

[[nodiscard]] Result<void> validateNewCounts(const Registry& registry, const SpawnEntity& c) {
    return validateCounts(c.decal ? countOf<Decal>(registry) + 1 : 0,
                          c.mirror ? countOf<Mirror>(registry) + 1 : 0,
                          c.fogVolume ? countOf<FogVolume>(registry) + 1 : 0);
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
    if (c.persistent) {
        std::vector<std::uint32_t> keys{c.persistent->key};
        registry.each<const Persistent>(
            [&keys](Entity, const Persistent& other) { keys.push_back(other.key); });
        if (auto valid = validateKeys(std::move(keys)); !valid) {
            return valid;
        }
    }
    return validateOptional(c.audioSource, validateAudioSource)
        .and_then([&] { return validateOptional(c.footIk, validateFootIk); })
        .and_then([&] {
            return validateOptional(c.ikTarget, [&](const IkTarget& target) {
                return validateIkTarget(registry, target);
            });
        })
        .and_then([&] { return validateOptional(c.virtualCamera, validateVirtualCamera); })
        .and_then([&] {
            return validateOptional(c.cameraRig, [&](const CameraRig& rig) {
                return c.rigidBody || c.character
                           ? makeError(ErrorCode::InvalidArgument, std::string(kRigOrBody))
                           : validateCameraRig(registry, Entity{}, rig);
            });
        })
        .and_then([&] { return validateOptional(c.navBlocker, validateNavBlocker); })
        .and_then([&] { return validateOptional(c.navAgent, validateNavAgent); })
        .and_then([&] { return validateOptional(c.particleEmitter, validateParticleEmitter); })
        .and_then([&] { return validateOptional(c.flurry, validateFlurry); })
        .and_then([&] { return validateOptional(c.decal, validateDecal); })
        .and_then([&] { return validateOptional(c.mirror, validateMirror); })
        .and_then([&] { return validateOptional(c.fogVolume, validateFogVolume); })
        .and_then([&] { return validateNewCounts(registry, c); });
}

template <typename T>
void setOptional(Registry& registry, Entity entity, const std::optional<T>& component) {
    if (component) {
        registry.set(entity, *component);
    }
}

/// Replaces or adds a component that nothing outside of the registry depends on.
template <typename T>
[[nodiscard]] Result<CommandResult> setComponent(Registry& registry, Entity entity,
                                                 const T& component, const Result<void>& valid) {
    if (!registry.alive(entity)) {
        return makeError(ErrorCode::NotFound, "no entity with that id");
    }
    if (!valid) {
        return std::unexpected(valid.error());
    }
    registry.set(entity, component);
    return CommandResult{.entity = entity};
}

} // namespace

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics, const SpawnEntity& c) {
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
    const Model model{.asset = c.model.value_or(Guid{})};
    if (auto loaded =
            loadMotion(physics.library, {.model = c.model ? &model : nullptr,
                                         .animator = c.animator ? &*c.animator : nullptr,
                                         .graph = c.animationGraph ? &*c.animationGraph : nullptr});
        !loaded) {
        return std::unexpected(loaded.error());
    }
    if (auto loaded = validateOptional(
            c.sequence,
            [&](const Sequence& sequence) { return loadSequence(physics.library, sequence); });
        !loaded) {
        return std::unexpected(loaded.error());
    }
    const Entity entity = registry.create(componentMask<Name, Transform, PreviousTransform>());
    std::memcpy(registry.get<Name>(entity)->value.data(), c.name.data(), c.name.size());
    *registry.get<Transform>(entity) = *transform;
    *registry.get<PreviousTransform>(entity) = PreviousTransform{.value = *transform};
    if (c.model) {
        registry.set(entity, model);
    }
    setOptional(registry, entity, c.light);
    setOptional(registry, entity, c.spin);
    setOptional(registry, entity, c.script);
    setOptional(registry, entity, c.scriptState);
    setOptional(registry, entity, c.particleEmitter);
    setOptional(registry, entity, c.animator);
    setOptional(registry, entity, c.animationGraph);
    setOptional(registry, entity, c.ikTarget);
    setOptional(registry, entity, c.footIk);
    setOptional(registry, entity, c.virtualCamera);
    setOptional(registry, entity, c.cameraRig);
    settlePlayback(registry, entity);
    setOptional(registry, entity, c.sequence);
    setOptional(registry, entity, c.navBlocker);
    setOptional(registry, entity, c.navAgent);
    setOptional(registry, entity, c.audioSource);
    setOptional(registry, entity, c.flurry);
    setOptional(registry, entity, c.decal);
    setOptional(registry, entity, c.mirror);
    setOptional(registry, entity, c.fogVolume);
    setOptional(registry, entity, c.persistent);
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

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                 const SetTransform& c) {
    if (registry.get<Transform>(c.entity) == nullptr) {
        return makeError(ErrorCode::NotFound, "no placed entity with that id");
    }
    auto transform = validated(c.transform);
    if (!transform) {
        return std::unexpected(transform.error());
    }
    // A teleport: no interpolation from the old placement.
    teleportEntity(registry, physics, c.entity, *transform);
    return CommandResult{.entity = c.entity};
}

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& /*physics*/,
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

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& /*physics*/,
                                 const SetCamera& c) {
    auto placement =
        validated(Transform{.position = c.camera.position, .rotation = c.camera.rotation});
    if (!placement) {
        return std::unexpected(placement.error());
    }
    if (auto valid = validateCamera(c.camera); !valid) {
        return std::unexpected(valid.error());
    }
    Camera camera = c.camera;
    camera.rotation = placement->rotation;
    placeCamera(registry, camera);
    return CommandResult{};
}

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                 const SetRigidBody& c) {
    auto* current = registry.get<RigidBody>(c.entity);
    if (current == nullptr) {
        return makeError(ErrorCode::NotFound, "no rigid body entity with that id");
    }
    if (auto valid = loadRigidBody(physics.library, c.body); !valid) {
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

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& /*physics*/,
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

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics, const SetJoint& c) {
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

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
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

Result<CommandResult> runCommand(Registry& registry, const EntityPhysics& physics,
                                 const SetAnimator& c) {
    if (!registry.alive(c.entity)) {
        return makeError(ErrorCode::NotFound, "no entity with that id");
    }
    const auto animator = validated(c.animator, registry.get<Animator>(c.entity));
    if (!animator) {
        return std::unexpected(animator.error());
    }
    MotionParts parts = MotionParts::of(registry, c.entity);
    parts.animator = &*animator;
    if (auto loaded = loadMotion(physics.library, parts); !loaded) {
        return std::unexpected(loaded.error());
    }
    registry.set(c.entity, *animator);
    return CommandResult{.entity = c.entity};
}

Result<CommandResult> runCommand(Registry& registry, const EntityPhysics& physics,
                                 const SetAnimationGraph& c) {
    if (!registry.alive(c.entity)) {
        return makeError(ErrorCode::NotFound, "no entity with that id");
    }
    MotionParts parts = MotionParts::of(registry, c.entity);
    parts.graph = &c.graph;
    if (auto loaded = loadMotion(physics.library, parts); !loaded) {
        return std::unexpected(loaded.error());
    }
    registry.set(c.entity, c.graph);
    return CommandResult{.entity = c.entity};
}

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& /*physics*/,
                                 const SetAudioSource& c) {
    return setComponent(registry, c.entity, c.source, validateAudioSource(c.source));
}

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& /*physics*/,
                                 const SetIkTarget& c) {
    return setComponent(registry, c.entity, c.target, validateIkTarget(registry, c.target));
}

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& /*physics*/,
                                 const SetFootIk& c) {
    return setComponent(registry, c.entity, c.feet, validateFootIk(c.feet));
}

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& /*physics*/,
                                 const SetVirtualCamera& c) {
    return setComponent(registry, c.entity, c.camera, validateVirtualCamera(c.camera));
}

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& /*physics*/,
                                 const SetCameraRig& c) {
    return setComponent(registry, c.entity, c.rig, validateCameraRig(registry, c.entity, c.rig));
}

Result<CommandResult> runCommand(Registry& registry, const EntityPhysics& physics,
                                 const SetSequence& c) {
    return setComponent(registry, c.entity, c.sequence, loadSequence(physics.library, c.sequence));
}

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& /*physics*/,
                                 const SetNavBlocker& c) {
    return setComponent(registry, c.entity, c.blocker, validateNavBlocker(c.blocker));
}

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& /*physics*/,
                                 const SetNavAgent& c) {
    NavAgent agent = c.agent;
    agent.replan = 0;
    if (const auto* present = registry.get<NavAgent>(c.entity); present != nullptr) {
        agent.status = present->status; // One that walks still has to stop.
    }
    return setComponent(registry, c.entity, agent, validateNavAgent(agent));
}

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& /*physics*/,
                                 const SetNavigation& c) {
    return validateNavigation(c.navigation).transform([&] {
        registry.resource<Navigation>() = c.navigation;
        return CommandResult{};
    });
}

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& /*physics*/,
                                 const SetAudioMix& c) {
    return validateAudioMix(c.mix).transform([&] {
        registry.resource<AudioMix>() = c.mix;
        return CommandResult{};
    });
}

} // namespace kagami::runtime
