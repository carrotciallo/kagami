// SPDX-License-Identifier: Apache-2.0
#include "commands.hpp"

#include "animate.hpp"
#include "physics_sync.hpp"
#include "script_host.hpp"
#include "structure.hpp"
#include "validation.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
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
        .and_then([&] { return validateOptional(c.particleEmitter, validateParticleEmitter); })
        .and_then([&] {
            return validateOptional(
                c.decal, [&](const Decal& decal) { return validateNewDecal(registry, decal); });
        });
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
    const Entity entity = registry.create(componentMask<Name, Transform, PreviousTransform>());
    std::memcpy(registry.get<Name>(entity)->value.data(), c.name.data(), c.name.size());
    *registry.get<Transform>(entity) = *transform;
    *registry.get<PreviousTransform>(entity) = PreviousTransform{.value = *transform};
    if (c.model) {
        registry.set(entity, model);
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
    if (c.animationGraph) {
        AnimationGraph graph = *c.animationGraph;
        settle(graph);
        registry.set(entity, graph);
    }
    if (c.ikTarget) {
        registry.set(entity, *c.ikTarget);
    }
    if (c.footIk) {
        registry.set(entity, *c.footIk);
    }
    if (c.audioSource) {
        registry.set(entity, *c.audioSource);
    }
    if (c.decal) {
        registry.set(entity, *c.decal);
    }
    if (c.persistent) {
        registry.set(entity, *c.persistent);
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
    auto& camera = registry.resource<Camera>();
    camera = c.camera;
    camera.rotation = placement->rotation;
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
    if (!registry.alive(c.entity)) {
        return makeError(ErrorCode::NotFound, "no entity with that id");
    }
    if (auto valid = validateAudioSource(c.source); !valid) {
        return std::unexpected(valid.error());
    }
    registry.set(c.entity, c.source);
    return CommandResult{.entity = c.entity};
}

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& /*physics*/,
                                 const SetIkTarget& c) {
    if (!registry.alive(c.entity)) {
        return makeError(ErrorCode::NotFound, "no entity with that id");
    }
    if (auto valid = validateIkTarget(registry, c.target); !valid) {
        return std::unexpected(valid.error());
    }
    registry.set(c.entity, c.target);
    return CommandResult{.entity = c.entity};
}

Result<CommandResult> runCommand(Registry& registry, EntityPhysics& /*physics*/,
                                 const SetFootIk& c) {
    if (!registry.alive(c.entity)) {
        return makeError(ErrorCode::NotFound, "no entity with that id");
    }
    if (auto valid = validateFootIk(c.feet); !valid) {
        return std::unexpected(valid.error());
    }
    registry.set(c.entity, c.feet);
    return CommandResult{.entity = c.entity};
}

} // namespace kagami::runtime
