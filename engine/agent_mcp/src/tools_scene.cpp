// SPDX-License-Identifier: Apache-2.0
// Scene tools: describe, entity edits through the generated struct schemas, camera, save.
#include "catalog.hpp"
#include "security.hpp"
#include "tools.hpp"

#include <kagami/agent_mcp/perception.hpp>
#include <kagami/core/assert.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <numbers>
#include <string>
#include <system_error>
#include <utility>

namespace kagami::agent_mcp {
namespace {

/// Nominal source luminance. Disk lights use the equivalent uniform disk with the same
/// axial illuminance. Delta lights have no emitting area.
[[nodiscard]] std::optional<double> lightLuminance(const runtime::Light& light) {
    switch (light.kind) {
    case runtime::LightKind::Rect:
        return light.intensity;
    case runtime::LightKind::Spot:
        if (light.radius > 0.0F) {
            return light.intensity / (std::numbers::pi * double{light.radius} * light.radius);
        }
        return std::nullopt;
    case runtime::LightKind::Directional:
    case runtime::LightKind::Sun:
        if (light.angularRadius > 0.0F) {
            const double sine = std::sin(double{light.angularRadius});
            return light.intensity / (std::numbers::pi * sine * sine);
        }
        return std::nullopt;
    }
    KAGAMI_ASSERT(false, "invalid light kind");
}

/// Rotation whose -Z axis points along `direction`, with no roll.
[[nodiscard]] Quat lookRotation(const Vec3d& direction) {
    const double yaw = std::atan2(-direction.x, -direction.z);
    const double pitch = std::atan2(direction.y, std::hypot(direction.x, direction.z));
    return normalize(quatFromAxisAngle({0.0F, 1.0F, 0.0F}, static_cast<float>(yaw)) *
                     quatFromAxisAngle({1.0F, 0.0F, 0.0F}, static_cast<float>(pitch)));
}

[[nodiscard]] std::optional<Vec3d> point(yyjson_val* args, const char* key) {
    const auto p = json::numbers<3>(args, key);
    return p ? std::optional(Vec3d{(*p)[0], (*p)[1], (*p)[2]}) : std::nullopt;
}

/// Adds `value` under a key that need not be null-terminated.
void addMember(yyjson_mut_doc* doc, yyjson_mut_val* obj, std::string_view key,
               yyjson_mut_val* value) {
    yyjson_mut_obj_add(obj, yyjson_mut_strncpy(doc, key.data(), key.size()), value);
}

/// One struct in scene-file form, with entity ids.
[[nodiscard]] yyjson_mut_val* structJson(yyjson_mut_doc* doc, const reflect::TypeInfo& info,
                                         const void* storage) {
    const std::span bytes(static_cast<const std::byte*>(storage), info.size);
    yyjson_mut_val* out = json::embed(doc, runtime::writeStructJson(info, bytes));
    for (const reflect::FieldInfo& field : info.fields) {
        if (field.kind == reflect::FieldKind::Entity) {
            // writeStructJson() has no scene ids to write.
            runtime::Entity entity;
            std::memcpy(&entity, bytes.subspan(field.offset).data(), sizeof(entity));
            yyjson_mut_set_uint(yyjson_mut_obj_getn(out, field.name.data(), field.name.size()),
                                entity.packed());
        }
    }
    return out;
}

/// An entity's id, name, components (scene-file form), asset and world bounds.
[[nodiscard]] yyjson_mut_val* entityJson(yyjson_mut_doc* doc, const runtime::World& world,
                                         runtime::Entity entity,
                                         const runtime::AssetLibrary& assets) {
    const runtime::Registry& registry = world.registry();
    yyjson_mut_val* obj = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, obj, "id", entity.packed());
    const std::string_view name = runtime::nameOf(registry, entity);
    yyjson_mut_obj_add_strncpy(doc, obj, "name", name.data(), name.size());
    yyjson_mut_val* components = yyjson_mut_obj(doc);
    for (std::uint32_t id = 0; id < runtime::kComponents.size(); ++id) {
        const reflect::TypeInfo& info = *runtime::kComponents[id].info;
        const void* storage = registry.component(entity, id);
        // PreviousTransform is interpolation state, not scene content.
        if (storage != nullptr && info.name != "PreviousTransform") {
            addMember(doc, components, info.name, structJson(doc, info, storage));
        }
    }
    yyjson_mut_obj_add_val(doc, obj, "components", components);
    if (const auto* model = registry.get<runtime::Model>(entity); model != nullptr) {
        if (const auto index = assets.find(model->asset)) {
            const std::string& asset = assets.at(*index).name;
            yyjson_mut_obj_add_strncpy(doc, obj, "asset", asset.data(), asset.size());
        }
    }
    if (const auto* motion = registry.get<runtime::AnimationGraph>(entity);
        motion != nullptr && motion->layers > 0) {
        const runtime::MotionGraph& graph = *world.library()->findMotionGraph(motion->graph);
        const std::string& state = graph.states[motion->states.at(motion->layers - 1)].name;
        yyjson_mut_obj_add_strncpy(doc, obj, "animation_state", state.data(), state.size());
    }
    const auto* transform = registry.get<runtime::Transform>(entity);
    if (const auto box = localBox(world, entity, assets); box && transform != nullptr) {
        const auto [lo, hi] = worldBounds(*box, *transform);
        yyjson_mut_obj_add_val(doc, obj, "world_bounds_min", json::vec3(doc, lo));
        yyjson_mut_obj_add_val(doc, obj, "world_bounds_max", json::vec3(doc, hi));
    }
    return obj;
}

/// Name and GUID of every cooked asset of the type.
[[nodiscard]] yyjson_mut_val* cookedJson(yyjson_mut_doc* doc, const runtime::Manifest& manifest,
                                         runtime::cooked::AssetType type) {
    yyjson_mut_val* list = yyjson_mut_arr(doc);
    for (const runtime::cooked::ManifestEntry& entry : manifest.entries) {
        if (entry.type != type) {
            continue;
        }
        yyjson_mut_val* obj = yyjson_mut_arr_add_obj(doc, list);
        const std::string_view name = runtime::Manifest::nameOf(entry);
        yyjson_mut_obj_add_strncpy(doc, obj, "name", name.data(), name.size());
        yyjson_mut_obj_add_strcpy(doc, obj, "guid", toString(entry.guid).c_str());
    }
    return list;
}

/// Names and durations (seconds) of the clips.
[[nodiscard]] yyjson_mut_val* clipsJson(yyjson_mut_doc* doc, const animation::AnimationSet& set) {
    yyjson_mut_val* clips = yyjson_mut_arr(doc);
    for (std::uint32_t i = 0; i < set.clipCount(); ++i) {
        yyjson_mut_val* clip = yyjson_mut_arr_add_obj(doc, clips);
        const std::string_view name = set.clipName(i);
        yyjson_mut_obj_add_strncpy(doc, clip, "name", name.data(), name.size());
        yyjson_mut_obj_add_real(doc, clip, "duration", static_cast<double>(set.clipDuration(i)));
    }
    return clips;
}

/// Merges `args.value` over the entity's current T and applies make(entity, merged).
template <typename T, typename Make, typename Apply>
[[nodiscard]] ToolOutput setComponent(const runtime::Registry& registry, const yyjson_val* args,
                                      const reflect::TypeInfo& info, Make make, Apply apply) {
    const auto entity = readId(args, registry);
    const T* current = entity ? registry.get<T>(*entity) : nullptr;
    if (!entity || current == nullptr) {
        return toolError(std::format("id must name a live entity with a {}", info.name));
    }
    auto merged = readStruct(info, yyjson_obj_get(args, "value"), *current);
    if (!merged) {
        return toolError(merged.error().message);
    }
    return idResult(apply(runtime::Command{make(*entity, *merged)}));
}

/// setComponent() for an entity that may lack the T: then `args.value` is merged over the defaults.
/// `check(entity, merged)` may refuse it.
template <typename T, typename Check, typename Make, typename Apply>
[[nodiscard]] ToolOutput setOrAddComponent(const runtime::Registry& registry,
                                           const yyjson_val* args, const reflect::TypeInfo& info,
                                           const Check& check, const Make& make,
                                           const Apply& apply) {
    const auto entity = readId(args, registry);
    if (!entity) {
        return toolError("id must name a live entity");
    }
    const T* current = registry.get<T>(*entity);
    const auto merged =
        readStruct(info, yyjson_obj_get(args, "value"), current != nullptr ? *current : T{});
    if (!merged) {
        return toolError(merged.error().message);
    }
    if (const Result<void> valid = check(*entity, *merged); !valid) {
        return toolError(valid.error().message);
    }
    return idResult(apply(runtime::Command{make(*entity, *merged)}));
}

/// Fails when the model of the target is resident and has no chain of that name.
[[nodiscard]] Result<void> checkChain(const runtime::Registry& registry,
                                      const runtime::AssetLibrary& assets,
                                      const runtime::IkTarget& target) {
    const auto* model = registry.get<runtime::Model>(target.model);
    const auto index = model != nullptr ? assets.find(model->asset) : std::nullopt;
    if (!index) {
        return {};
    }
    const std::string_view text(target.chain.data(), target.chain.size());
    const std::string_view name = text.substr(0, text.find('\0'));
    const runtime::Asset& asset = assets.at(*index);
    if (asset.animation == nullptr ||
        !std::ranges::contains(asset.animation->ik().chains, name, &animation::IkChain::name)) {
        return makeError(ErrorCode::NotFound,
                         std::format("the model {} has no IK chain \"{}\"; scene_describe lists "
                                     "them",
                                     asset.name, name));
    }
    return {};
}

/// Fails when `model` is resident and has no clip of the animator's name.
[[nodiscard]] Result<void> checkClip(const runtime::AssetLibrary& assets,
                                     const std::optional<Guid>& model,
                                     const runtime::Animator& animator) {
    const std::string_view text(animator.clip.data(), animator.clip.size());
    const std::string_view clip = text.substr(0, text.find('\0'));
    const auto index = model ? assets.find(*model) : std::nullopt;
    if (clip.empty() || !index) {
        return {};
    }
    const runtime::Asset& asset = assets.at(*index);
    if (asset.animation == nullptr || !asset.animation->findClip(clip)) {
        return makeError(
            ErrorCode::NotFound,
            std::format("asset {} has no clip \"{}\" (see scene_describe)", asset.name, clip));
    }
    return {};
}

/// Fails when the source names a sound that was not cooked.
[[nodiscard]] Result<void> checkSound(const runtime::AssetLibrary& assets,
                                      const runtime::AudioSource& source) {
    if (source.sound.isNull()) {
        return {};
    }
    const auto* entry = assets.manifest().find(source.sound);
    if (entry == nullptr || (entry->type != runtime::cooked::AssetType::Sound &&
                             entry->type != runtime::cooked::AssetType::SoundCue)) {
        return makeError(
            ErrorCode::NotFound,
            std::format("no sound or sound cue {} (see scene_describe)", toString(source.sound)));
    }
    return {};
}

struct SpawnComponentEntry {
    std::string_view name;
    const reflect::TypeInfo* info;
    Result<void> (*read)(const runtime::Registry&, runtime::SpawnEntity&, const reflect::TypeInfo&,
                         const yyjson_val*);
};

template <typename T, std::optional<T> runtime::SpawnEntity::* Field>
[[nodiscard]] Result<void>
readOptionalComponent(const runtime::Registry& /*registry*/, runtime::SpawnEntity& command,
                      const reflect::TypeInfo& info, const yyjson_val* value) {
    return readStruct(info, value, T{}).transform([&](const T& parsed) {
        command.*Field = parsed;
    });
}

constexpr std::array<SpawnComponentEntry, 24> kSpawnComponents{{
    {"Transform", &runtime::reflection::kTransformInfo,
     [](const runtime::Registry& /*registry*/, runtime::SpawnEntity& command,
        const reflect::TypeInfo& info, const yyjson_val* value) {
         return readStruct(info, value, runtime::Transform{})
             .transform([&](const runtime::Transform& parsed) { command.transform = parsed; });
     }},
    {"Light", &runtime::reflection::kLightInfo,
     &readOptionalComponent<runtime::Light, &runtime::SpawnEntity::light>},
    {"Spin", &runtime::reflection::kSpinInfo,
     &readOptionalComponent<runtime::Spin, &runtime::SpawnEntity::spin>},
    {"RigidBody", &runtime::reflection::kRigidBodyInfo,
     &readOptionalComponent<runtime::RigidBody, &runtime::SpawnEntity::rigidBody>},
    {"Character", &runtime::reflection::kCharacterInfo,
     &readOptionalComponent<runtime::Character, &runtime::SpawnEntity::character>},
    {"Script", &runtime::reflection::kScriptInfo,
     &readOptionalComponent<runtime::Script, &runtime::SpawnEntity::script>},
    {"ScriptState", &runtime::reflection::kScriptStateInfo,
     &readOptionalComponent<runtime::ScriptState, &runtime::SpawnEntity::scriptState>},
    {"ParticleEmitter", &runtime::reflection::kParticleEmitterInfo,
     &readOptionalComponent<runtime::ParticleEmitter, &runtime::SpawnEntity::particleEmitter>},
    {"Decal", &runtime::reflection::kDecalInfo,
     &readOptionalComponent<runtime::Decal, &runtime::SpawnEntity::decal>},
    {"Mirror", &runtime::reflection::kMirrorInfo,
     &readOptionalComponent<runtime::Mirror, &runtime::SpawnEntity::mirror>},
    {"FogVolume", &runtime::reflection::kFogVolumeInfo,
     &readOptionalComponent<runtime::FogVolume, &runtime::SpawnEntity::fogVolume>},
    {"Flurry", &runtime::reflection::kFlurryInfo,
     &readOptionalComponent<runtime::Flurry, &runtime::SpawnEntity::flurry>},
    {"Animator", &runtime::reflection::kAnimatorInfo,
     &readOptionalComponent<runtime::Animator, &runtime::SpawnEntity::animator>},
    {"AnimationGraph", &runtime::reflection::kAnimationGraphInfo,
     &readOptionalComponent<runtime::AnimationGraph, &runtime::SpawnEntity::animationGraph>},
    {"FootIk", &runtime::reflection::kFootIkInfo,
     &readOptionalComponent<runtime::FootIk, &runtime::SpawnEntity::footIk>},
    {"IkTarget", &runtime::reflection::kIkTargetInfo,
     [](const runtime::Registry& registry, runtime::SpawnEntity& command,
        const reflect::TypeInfo& /*info*/, const yyjson_val* value) {
         return readIkTarget(registry, value, {}).transform([&](const runtime::IkTarget& target) {
             command.ikTarget = target;
         });
     }},
    {"VirtualCamera", &runtime::reflection::kVirtualCameraInfo,
     &readOptionalComponent<runtime::VirtualCamera, &runtime::SpawnEntity::virtualCamera>},
    {"CameraRig", &runtime::reflection::kCameraRigInfo,
     [](const runtime::Registry& registry, runtime::SpawnEntity& command,
        const reflect::TypeInfo& /*info*/, const yyjson_val* value) {
         return readCameraRig(registry, value, {}).transform([&](const runtime::CameraRig& rig) {
             command.cameraRig = rig;
         });
     }},
    {"Sequence", &runtime::reflection::kSequenceInfo,
     &readOptionalComponent<runtime::Sequence, &runtime::SpawnEntity::sequence>},
    {"NavBlocker", &runtime::reflection::kNavBlockerInfo,
     &readOptionalComponent<runtime::NavBlocker, &runtime::SpawnEntity::navBlocker>},
    {"NavAgent", &runtime::reflection::kNavAgentInfo,
     &readOptionalComponent<runtime::NavAgent, &runtime::SpawnEntity::navAgent>},
    {"AudioSource", &runtime::reflection::kAudioSourceInfo,
     &readOptionalComponent<runtime::AudioSource, &runtime::SpawnEntity::audioSource>},
    {"Persistent", &runtime::reflection::kPersistentInfo,
     &readOptionalComponent<runtime::Persistent, &runtime::SpawnEntity::persistent>},
    {"Joint", &runtime::reflection::kJointInfo,
     [](const runtime::Registry& registry, runtime::SpawnEntity& command,
        const reflect::TypeInfo& /*info*/, const yyjson_val* value) {
         return readJoint(registry, value, {}).transform([&](const runtime::Joint& joint) {
             command.joint = joint;
         });
     }},
}};

/// Parses scene-file component `name` from `value` into `command`.
[[nodiscard]] Result<void> readComponent(const runtime::Registry& registry,
                                         runtime::SpawnEntity& command, std::string_view name,
                                         const yyjson_val* value) {
    // An index, not an iterator: std::array iterators are pointers in libstdc++ and classes in
    // MSVC.
    const auto index = static_cast<std::size_t>(
        std::ranges::find(kSpawnComponents, name, &SpawnComponentEntry::name) -
        kSpawnComponents.begin());
    if (index >= kSpawnComponents.size()) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("entity_spawn cannot set component {}", name));
    }
    const SpawnComponentEntry& entry = kSpawnComponents.at(index);
    return entry.read(registry, command, *entry.info, value);
}

/// The clip, IK chain and sound that a spawn names.
[[nodiscard]] Result<void> checkNames(const runtime::Registry& registry,
                                      const runtime::AssetLibrary& assets,
                                      const runtime::SpawnEntity& command) {
    const auto clip =
        command.animator ? checkClip(assets, command.model, *command.animator) : Result<void>{};
    return clip
        .and_then([&] {
            return command.ikTarget ? checkChain(registry, assets, *command.ikTarget)
                                    : Result<void>{};
        })
        .and_then([&] {
            return command.audioSource ? checkSound(assets, *command.audioSource) : Result<void>{};
        });
}

/// Applies the command that `make` builds from `current` with the fields of `value`.
template <typename T, typename Make, typename Apply>
[[nodiscard]] ToolOutput setResource(const T& current, const yyjson_val* args,
                                     const reflect::TypeInfo& info, const Make& make,
                                     const Apply& apply) {
    const auto next = readStruct(info, yyjson_obj_get(args, "value"), current);
    return next ? idResult(apply(make(*next))) : toolError(next.error().message);
}

template <typename Apply>
[[nodiscard]] ToolOutput setIkTarget(const runtime::Registry& registry,
                                     const runtime::AssetLibrary& assets, const yyjson_val* args,
                                     const Apply& apply) {
    const auto entity = readId(args, registry);
    if (!entity) {
        return toolError("id must name a live entity");
    }
    const auto* current = registry.get<runtime::IkTarget>(*entity);
    const auto target = readIkTarget(registry, yyjson_obj_get(args, "value"),
                                     current != nullptr ? *current : runtime::IkTarget{});
    if (!target) {
        return toolError(target.error().message);
    }
    if (const auto valid = checkChain(registry, assets, *target); !valid) {
        return toolError(valid.error().message);
    }
    return idResult(
        apply(runtime::Command{runtime::SetIkTarget{.entity = *entity, .target = *target}}));
}

template <typename Apply>
[[nodiscard]] ToolOutput setCameraRig(const runtime::Registry& registry, const yyjson_val* args,
                                      const Apply& apply) {
    const auto entity = readId(args, registry);
    if (!entity) {
        return toolError("id must name a live entity");
    }
    const auto* current = registry.get<runtime::CameraRig>(*entity);
    const auto rig = readCameraRig(registry, yyjson_obj_get(args, "value"),
                                   current != nullptr ? *current : runtime::CameraRig{});
    if (!rig) {
        return toolError(rig.error().message);
    }
    return idResult(apply(runtime::Command{runtime::SetCameraRig{.entity = *entity, .rig = *rig}}));
}

struct CommandSink {
    void* context = nullptr;
    Result<runtime::CommandResult> (*apply)(void*, const runtime::Command&) = nullptr;

    [[nodiscard]] Result<runtime::CommandResult> operator()(const runtime::Command& command) const {
        return apply(context, command);
    }
};

struct SetStructEntry {
    std::string_view name;
    const reflect::TypeInfo* info;
    ToolOutput (*run)(const SessionTargets&, const reflect::TypeInfo&, const yyjson_val*,
                      CommandSink);
};

template <typename T, typename Cmd, T Cmd::* Field>
[[nodiscard]] ToolOutput setExistingEntry(const SessionTargets& targets,
                                          const reflect::TypeInfo& info, const yyjson_val* args,
                                          CommandSink apply) {
    return setComponent<T>(
        targets.world->registry(), args, info,
        [](runtime::Entity entity, const T& value) {
            Cmd cmd{.entity = entity};
            cmd.*Field = value;
            return cmd;
        },
        apply);
}

template <typename T, typename Cmd, T Cmd::* Field>
[[nodiscard]] ToolOutput setOrAddEntry(const SessionTargets& targets, const reflect::TypeInfo& info,
                                       const yyjson_val* args, CommandSink apply) {
    return setOrAddComponent<T>(
        targets.world->registry(), args, info,
        [](runtime::Entity, const T&) { return Result<void>{}; },
        [](runtime::Entity entity, const T& value) {
            Cmd cmd{.entity = entity};
            cmd.*Field = value;
            return cmd;
        },
        apply);
}

template <typename T, typename Cmd, T Cmd::* Field>
[[nodiscard]] ToolOutput setResourceEntry(const SessionTargets& targets,
                                          const reflect::TypeInfo& info, const yyjson_val* args,
                                          CommandSink apply) {
    return setResource(
        targets.world->registry().template resource<T>(), args, info,
        [](const T& value) {
            Cmd cmd{};
            cmd.*Field = value;
            return cmd;
        },
        apply);
}

[[nodiscard]] ToolOutput setJointEntry(const SessionTargets& targets,
                                       const reflect::TypeInfo& /*info*/, const yyjson_val* args,
                                       CommandSink apply) {
    const runtime::Registry& registry = targets.world->registry();
    const auto entity = readId(args, registry);
    const auto* current = entity ? registry.get<runtime::Joint>(*entity) : nullptr;
    if (!entity || current == nullptr) {
        return toolError("id must name a live entity with a Joint");
    }
    const auto joint = readJoint(registry, yyjson_obj_get(args, "value"), *current);
    return joint ? idResult(apply(runtime::SetJoint{.entity = *entity, .joint = *joint}))
                 : toolError(joint.error().message);
}

[[nodiscard]] ToolOutput setAnimatorEntry(const SessionTargets& targets,
                                          const reflect::TypeInfo& info, const yyjson_val* args,
                                          CommandSink apply) {
    const runtime::Registry& registry = targets.world->registry();
    return setOrAddComponent<runtime::Animator>(
        registry, args, info,
        [&](runtime::Entity entity, const runtime::Animator& animator) {
            const auto* model = registry.get<runtime::Model>(entity);
            return checkClip(*targets.assets,
                             model != nullptr ? std::optional(model->asset) : std::nullopt,
                             animator);
        },
        [](runtime::Entity entity, const runtime::Animator& animator) {
            return runtime::SetAnimator{.entity = entity, .animator = animator};
        },
        apply);
}

[[nodiscard]] ToolOutput setAudioSourceEntry(const SessionTargets& targets,
                                             const reflect::TypeInfo& info, const yyjson_val* args,
                                             CommandSink apply) {
    return setOrAddComponent<runtime::AudioSource>(
        targets.world->registry(), args, info,
        [&](runtime::Entity, const runtime::AudioSource& source) {
            return checkSound(*targets.assets, source);
        },
        [](runtime::Entity entity, const runtime::AudioSource& source) {
            return runtime::SetAudioSource{.entity = entity, .source = source};
        },
        apply);
}

/// Structs with a `<key>_set` tool, in catalog listing order: single source of truth for
/// catalog.cpp schema generation and Session::setStruct() dispatch.
constexpr std::array<SetStructEntry, 18> kSetters{{
    {"Navigation", &runtime::reflection::kNavigationInfo,
     &setResourceEntry<runtime::Navigation, runtime::SetNavigation,
                       &runtime::SetNavigation::navigation>},
    {"NavBlocker", &runtime::reflection::kNavBlockerInfo,
     &setOrAddEntry<runtime::NavBlocker, runtime::SetNavBlocker, &runtime::SetNavBlocker::blocker>},
    {"NavAgent", &runtime::reflection::kNavAgentInfo,
     &setOrAddEntry<runtime::NavAgent, runtime::SetNavAgent, &runtime::SetNavAgent::agent>},
    {"AudioMix", &runtime::reflection::kAudioMixInfo,
     &setResourceEntry<runtime::AudioMix, runtime::SetAudioMix, &runtime::SetAudioMix::mix>},
    {"Sequence", &runtime::reflection::kSequenceInfo,
     &setOrAddEntry<runtime::Sequence, runtime::SetSequence, &runtime::SetSequence::sequence>},
    {"VirtualCamera", &runtime::reflection::kVirtualCameraInfo,
     &setOrAddEntry<runtime::VirtualCamera, runtime::SetVirtualCamera,
                    &runtime::SetVirtualCamera::camera>},
    {"CameraRig", &runtime::reflection::kCameraRigInfo,
     [](const SessionTargets& targets, const reflect::TypeInfo& /*info*/, const yyjson_val* args,
        CommandSink apply) { return setCameraRig(targets.world->registry(), args, apply); }},
    {"IkTarget", &runtime::reflection::kIkTargetInfo,
     [](const SessionTargets& targets, const reflect::TypeInfo& /*info*/, const yyjson_val* args,
        CommandSink apply) {
         return setIkTarget(targets.world->registry(), *targets.assets, args, apply);
     }},
    {"FootIk", &runtime::reflection::kFootIkInfo,
     &setOrAddEntry<runtime::FootIk, runtime::SetFootIk, &runtime::SetFootIk::feet>},
    {"AudioSource", &runtime::reflection::kAudioSourceInfo, &setAudioSourceEntry},
    {"Transform", &runtime::reflection::kTransformInfo,
     &setExistingEntry<runtime::Transform, runtime::SetTransform,
                       &runtime::SetTransform::transform>},
    {"Light", &runtime::reflection::kLightInfo,
     &setExistingEntry<runtime::Light, runtime::SetLight, &runtime::SetLight::light>},
    {"RigidBody", &runtime::reflection::kRigidBodyInfo,
     &setExistingEntry<runtime::RigidBody, runtime::SetRigidBody, &runtime::SetRigidBody::body>},
    {"Character", &runtime::reflection::kCharacterInfo,
     &setExistingEntry<runtime::Character, runtime::SetCharacter,
                       &runtime::SetCharacter::character>},
    {"CharacterInput", &runtime::reflection::kCharacterInputInfo,
     &setExistingEntry<runtime::CharacterInput, runtime::SetCharacterInput,
                       &runtime::SetCharacterInput::input>},
    {"Joint", &runtime::reflection::kJointInfo, &setJointEntry},
    {"Animator", &runtime::reflection::kAnimatorInfo, &setAnimatorEntry},
    {"Camera", &runtime::reflection::kCameraInfo,
     [](const SessionTargets& targets, const reflect::TypeInfo& info, const yyjson_val* args,
        CommandSink apply) {
         return setResource(
             targets.world->camera(), args, info,
             [](const runtime::Camera& camera) { return runtime::SetCamera{.camera = camera}; },
             apply);
     }},
}};

template <std::size_t... I>
constexpr std::array<std::string_view, sizeof...(I)>
setterNames(std::index_sequence<I...> /*indices*/) noexcept {
    return {kSetters[I].name...};
}

constexpr auto kSettableNames = setterNames(std::make_index_sequence<kSetters.size()>{});

} // namespace

std::span<const std::string_view> settableStructs() noexcept {
    return kSettableNames;
}

ToolOutput Session::describe() const {
    const runtime::World& world = *targets_.world;
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_doc* d = doc.get();
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_obj_add_uint(d, root, "tick", world.tickIndex());
    yyjson_mut_obj_add_bool(d, root, "transaction_open", world.transactionOpen());
    yyjson_mut_val* units = yyjson_mut_obj(d);
    yyjson_mut_obj_add_str(d, units, "length", "m");
    yyjson_mut_obj_add_str(d, units, "angle", "rad");
    yyjson_mut_obj_add_str(d, units, "rotation", "unit quaternion [x,y,z,w]");
    yyjson_mut_obj_add_str(d, units, "axes", "right-handed, +Y up, -Z forward");
    yyjson_mut_obj_add_str(d, units, "luminance", "cd/m2 (nits), linear Rec.2020");
    yyjson_mut_obj_add_val(d, root, "units", units);

    const runtime::Registry& registry = world.registry();
    yyjson_mut_val* resources = yyjson_mut_obj(d);
    for (std::uint32_t id = 0; id < runtime::kResources.size(); ++id) {
        const reflect::TypeInfo& info = *runtime::kResources[id].info;
        addMember(d, resources, info.name, structJson(d, info, registry.resource(id)));
    }
    yyjson_mut_obj_add_val(d, root, "resources", resources);
    yyjson_mut_val* assets = yyjson_mut_arr(d);
    for (const runtime::Asset& asset : targets_.assets->assets()) {
        yyjson_mut_val* obj = yyjson_mut_arr_add_obj(d, assets);
        yyjson_mut_obj_add_strncpy(d, obj, "name", asset.name.data(), asset.name.size());
        yyjson_mut_obj_add_val(d, obj, "bounds_min", json::vec3(d, asset.boundsMin));
        yyjson_mut_obj_add_val(d, obj, "bounds_max", json::vec3(d, asset.boundsMax));
        if (asset.animation != nullptr) {
            yyjson_mut_obj_add_val(d, obj, "clips", clipsJson(d, *asset.animation));
            yyjson_mut_val* chains = yyjson_mut_obj_add_arr(d, obj, "ik_chains");
            for (const animation::IkChain& chain : asset.animation->ik().chains) {
                yyjson_mut_arr_add_strncpy(d, chains, chain.name.data(), chain.name.size());
            }
        }
    }
    yyjson_mut_obj_add_val(d, root, "assets", assets);
    using runtime::cooked::AssetType;
    const runtime::Manifest& manifest = targets_.assets->manifest();
    yyjson_mut_obj_add_val(d, root, "sounds", cookedJson(d, manifest, AssetType::Sound));
    yyjson_mut_obj_add_val(d, root, "sound_cues", cookedJson(d, manifest, AssetType::SoundCue));
    yyjson_mut_obj_add_val(d, root, "music", cookedJson(d, manifest, AssetType::Music));
    yyjson_mut_obj_add_val(d, root, "prefabs", cookedJson(d, manifest, AssetType::Scene));
    yyjson_mut_obj_add_val(d, root, "graphs", cookedJson(d, manifest, AssetType::MotionGraph));
    yyjson_mut_obj_add_val(d, root, "sequences", cookedJson(d, manifest, AssetType::Sequence));
    yyjson_mut_obj_add_val(d, root, "scripts", cookedJson(d, manifest, AssetType::Script));
    yyjson_mut_val* entities = yyjson_mut_arr(d);
    yyjson_mut_val* lightSources = yyjson_mut_arr(d);
    const double exposure = exposureOf(world.camera().ev100);
    for (const runtime::Entity entity : registry.entities()) {
        yyjson_mut_arr_append(entities, entityJson(d, *targets_.world, entity, *targets_.assets));
        const auto* light = registry.get<runtime::Light>(entity);
        if (light == nullptr || registry.get<runtime::Transform>(entity) == nullptr) {
            continue;
        }
        if (const auto nits = lightLuminance(*light)) {
            yyjson_mut_val* source = yyjson_mut_arr_add_obj(d, lightSources);
            yyjson_mut_obj_add_uint(d, source, "entity", entity.packed());
            yyjson_mut_obj_add_real(d, source, "luminance_nits", *nits);
            yyjson_mut_obj_add_real(d, source, "luminance_relative", *nits * exposure);
        }
    }
    yyjson_mut_obj_add_val(d, root, "entities", entities);
    yyjson_mut_obj_add_val(d, root, "light_sources", lightSources);
    return toolResult(d, root);
}

ToolOutput Session::getEntity(const ToolCall& call) const {
    const runtime::Registry& registry = targets_.world->registry();
    const auto entity = readId(call.args, registry);
    if (!entity) {
        return toolError("id must name a live entity");
    }
    const json::MutDoc doc = json::makeDoc();
    return toolResult(doc.get(), entityJson(doc.get(), *targets_.world, *entity, *targets_.assets));
}

ToolOutput Session::spawn(const ToolCall& call) {
    runtime::SpawnEntity command;
    if (yyjson_obj_get(call.args, "asset") != nullptr) {
        const auto assetName = json::string(call.args, "asset");
        const auto asset = assetName ? targets_.assets->find(*assetName) : std::nullopt;
        if (!asset) {
            return toolError("asset must name a loaded asset (see scene_describe)");
        }
        command.model = targets_.assets->at(*asset).guid;
        command.name = std::string(*assetName);
    }
    if (yyjson_obj_get(call.args, "name") != nullptr) {
        const auto name = json::string(call.args, "name");
        if (!name) {
            return toolError("name must be a string");
        }
        command.name = std::string(*name);
    }
    yyjson_val const* components = yyjson_obj_get(call.args, "components");
    if (!yyjson_is_obj(components)) {
        return toolError("components must be an object of scene-file components");
    }
    yyjson_val* key = nullptr;
    yyjson_obj_iter iter = yyjson_obj_iter_with(components);
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
        const std::string_view name(yyjson_get_str(key), yyjson_get_len(key));
        if (auto read = readComponent(targets_.world->registry(), command, name,
                                      yyjson_obj_iter_get_val(key));
            !read) {
            return toolError(read.error().message);
        }
    }
    if (yyjson_val* frame = yyjson_obj_get(call.args, "joint_frame"); frame != nullptr) {
        if (!command.joint) {
            return toolError("joint_frame needs a Joint component");
        }
        if (auto placed = placeJoint(targets_.world->registry(), frame, *command.joint); !placed) {
            return toolError(placed.error().message);
        }
    }
    if (auto known = checkNames(targets_.world->registry(), *targets_.assets, command); !known) {
        return toolError(known.error().message);
    }
    return idResult(apply(runtime::Box<runtime::SpawnEntity>(std::move(command))));
}

ToolOutput Session::step(const ToolCall& call) const {
    const auto ticks = static_cast<int>(yyjson_get_uint(yyjson_obj_get(call.args, "ticks")));
    runtime::World& world = *targets_.world;
    if (world.transactionOpen()) {
        return toolError("ticks pause while a transaction is open; commit or roll it back");
    }
    Result<void> uiInput; // The first failure; later ticks still run.
    const auto keep = [&uiInput](Result<void> result) {
        if (!result && uiInput) {
            uiInput = std::move(result);
        }
    };
    int done = 0;
    while (done < ticks) {
        if (world.levelRequest()) {
            break;
        }
        if (targets_.ui != nullptr) {
            // Everything queued is due: this host has no clock running between calls.
            keep(targets_.ui->applyInput(world, *targets_.input,
                                         std::numeric_limits<std::uint64_t>::max()));
        }
        world.tick();
        ++done;
        if (world.physicsError()) { // A later tick would clear it. The next call retries.
            break;
        }
    }
    if (targets_.ui != nullptr) {
        keep(targets_.ui->syncBindings(world));
    }
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    yyjson_mut_obj_add_uint(doc.get(), root, "tick", world.tickIndex());
    yyjson_mut_obj_add_uint(doc.get(), root, "ticks_done", static_cast<std::uint64_t>(done));
    yyjson_mut_obj_add_uint(doc.get(), root, "script_errors", world.scriptErrors().size());
    if (const std::optional<runtime::LoadLevel> pending = world.levelRequest()) {
        yyjson_mut_val* level = yyjson_mut_obj(doc.get());
        const std::string guid = toString(pending->scene);
        yyjson_mut_obj_add_strncpy(doc.get(), level, "scene", guid.data(), guid.size());
        yyjson_mut_val* keepArr = yyjson_mut_arr(doc.get());
        for (const runtime::Entity entity : pending->keep) {
            yyjson_mut_arr_add_uint(doc.get(), keepArr, entity.packed());
        }
        yyjson_mut_obj_add_val(doc.get(), level, "keep", keepArr);
        yyjson_mut_obj_add_val(doc.get(), root, "pending_level", level);
    }
    if (!uiInput) {
        const std::string& message = uiInput.error().message;
        yyjson_mut_obj_add_strncpy(doc.get(), root, "ui_error", message.data(), message.size());
    }
    if (const auto& error = world.physicsError()) {
        yyjson_mut_obj_add_strncpy(doc.get(), root, "error", error->message.data(),
                                   error->message.size());
        return ToolOutput{.json = json::write(doc.get(), root), .isError = true};
    }
    return toolResult(doc.get(), root);
}

ToolOutput Session::remove(const ToolCall& call) {
    const auto entity = readId(call.args, targets_.world->registry());
    if (!entity) {
        return toolError("id must name a live entity");
    }
    return idResult(apply(runtime::RemoveEntity{.entity = *entity}));
}

ToolOutput Session::setStruct(std::string_view structName, const ToolCall& call) {
    const auto index = static_cast<std::size_t>(
        std::ranges::find(kSetters, structName, &SetStructEntry::name) - kSetters.begin());
    KAGAMI_ASSERT(index < kSetters.size(), "set tool without a command");
    const CommandSink applyCommand{
        .context = this,
        .apply =
            [](void* self, const runtime::Command& command) {
                return static_cast<Session*>(self)->apply(command);
            },
    };
    const SetStructEntry& entry = kSetters.at(index);
    return entry.run(targets_, *entry.info, call.args, applyCommand);
}

ToolOutput Session::lookAt(const ToolCall& call) {
    runtime::Camera camera = targets_.world->camera();
    if (yyjson_obj_get(call.args, "position") != nullptr) {
        const auto position = point(call.args, "position");
        if (!position) {
            return toolError("position must be [x, y, z] in meters");
        }
        camera.position = *position;
    }
    const auto target = point(call.args, "target");
    const Vec3d direction = target ? *target - camera.position : Vec3d{};
    if (!target || std::hypot(direction.x, direction.y, direction.z) < 1e-6) {
        return toolError("target must be a point [x, y, z] away from the camera");
    }
    camera.rotation = lookRotation(direction);
    return idResult(apply(runtime::SetCamera{.camera = camera}));
}

ToolOutput Session::saveScene(const ToolCall& call) const {
    const auto path = json::string(call.args, "path");
    if (targets_.saveHook.save != nullptr) {
        if (path) {
            return toolError("scene_save takes no path here: it saves the scene that is open");
        }
        const auto saved = targets_.saveHook.save(targets_.saveHook.context);
        if (!saved) {
            return toolError(saved.error().message);
        }
        const json::MutDoc doc = json::makeDoc();
        yyjson_mut_val* root = yyjson_mut_obj(doc.get());
        yyjson_mut_obj_add_strncpy(doc.get(), root, "path", saved->data(), saved->size());
        return toolResult(doc.get(), root);
    }
    if (!path) {
        return toolError("scene_save needs a path");
    }
    const auto file = resolveWritePath(*path, policy_.projectRoot);
    if (!file) {
        return toolError(file.error().message);
    }
    const std::string text = runtime::writeSceneJson(targets_.world->registry());
    // Write a fresh file next to the target and rename it over the target: the rename replaces
    // the directory entry itself, so a link or FIFO planted there after the check is never
    // followed or opened.
    std::filesystem::path partial = *file;
    partial += ".partial";
    std::error_code error;
    std::filesystem::remove(partial, error);
    {
#ifdef _WIN32
        // MinGW's libstdc++ cannot open wide paths with noreplace. Windows has no FIFOs, and
        // creating a symbolic link takes a privilege, so a plain create is enough there.
        constexpr auto kCreate = std::ios::trunc;
#else
        constexpr auto kCreate = std::ios::noreplace; // Never follow a link planted here.
#endif
        std::ofstream stream(partial, std::ios::binary | kCreate);
        stream << text;
        stream.close();
        if (!stream) {
            std::filesystem::remove(partial, error);
            return toolError("cannot write the scene file");
        }
    }
    std::filesystem::rename(partial, *file, error);
    if (error) {
        std::filesystem::remove(partial, error);
        return toolError("cannot write the scene file");
    }
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    const std::string written = file->generic_string();
    yyjson_mut_obj_add_strncpy(doc.get(), root, "path", written.data(), written.size());
    yyjson_mut_obj_add_uint(doc.get(), root, "bytes", text.size());
    return toolResult(doc.get(), root);
}

} // namespace kagami::agent_mcp
