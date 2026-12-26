// SPDX-License-Identifier: Apache-2.0
#include "validation.hpp"

#include "camera.hpp"
#include "navigate.hpp"
#include "physics_sync.hpp"
#include "script_host.hpp"
#include "sequence.hpp"

#include <kagami/audio/mixer.hpp>
#include <kagami/core/math.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::runtime {
namespace {

[[nodiscard]] bool positive(float value) noexcept {
    return std::isfinite(value) && value > 0.0F;
}

/// False for NaN.
[[nodiscard]] bool within(float value, float low, float high) noexcept {
    return value >= low && value <= high;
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

[[nodiscard]] bool validMedium(float density, float heightFalloff, const Vec3& albedo,
                               float g) noexcept {
    const auto unit = [](float v) { return within(v, 0.0F, 1.0F); };
    return std::isfinite(density) && density >= 0.0F && std::isfinite(heightFalloff) &&
           heightFalloff >= 0.0F && unit(albedo.x) && unit(albedo.y) && unit(albedo.z) &&
           std::isfinite(g) && std::abs(g) < 1.0F;
}

} // namespace

Result<Transform> validated(const Transform& transform) {
    const Vec3d& p = transform.position;
    const Quat& q = transform.rotation;
    const Vec3& s = transform.scale;
    if (!inWorld(p)) {
        return makeError(ErrorCode::InvalidArgument, "transform position must be within 1e9 m");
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

Result<void> validateLight(const Light& light) {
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
    if (!std::isfinite(light.radius) || light.radius < 0.0F) {
        return makeError(ErrorCode::InvalidArgument, "light radius must be finite and >= 0");
    }
    if (!std::isfinite(light.angularRadius) || light.angularRadius < 0.0F ||
        light.angularRadius >= 0.5F * kPi) {
        return makeError(ErrorCode::InvalidArgument,
                         "light angularRadius must be in [0, pi/2) radians");
    }
    if ((!light.ies.isNull() || !light.gobo.isNull()) && light.kind != LightKind::Spot) {
        return makeError(ErrorCode::InvalidArgument, "IES profiles and gobos need a Spot light");
    }
    if (!light.gobo.isNull() && !(light.outerCone < 0.5F * kPi)) {
        return makeError(ErrorCode::InvalidArgument, "a gobo needs an outerCone below pi/2");
    }
    if (light.response == LightResponse::ToonKey && light.kind == LightKind::Rect) {
        return makeError(ErrorCode::InvalidArgument, "a rect light cannot be the ToonKey");
    }
    return validateColor(light.color);
}

Result<void> validateSun(const Registry& registry, Entity self, const Light& light) {
    if (light.kind != LightKind::Sun) {
        return {};
    }
    for (const Entity e : registry.entities()) {
        const auto* other = registry.get<Light>(e);
        if (e != self && other != nullptr && other->kind == LightKind::Sun) {
            return makeError(ErrorCode::InvalidArgument, "a world holds at most one Sun light");
        }
    }
    return {};
}

namespace {

/// `validate(component)` when the entity has a T; the error names the component.
template <typename T, typename F>
[[nodiscard]] Result<void> checkComponent(const Registry& registry, Entity entity,
                                          std::string_view name, F&& validate) {
    const T* component = registry.get<T>(entity);
    if (component == nullptr) {
        return {};
    }
    Result<void> valid = std::forward<F>(validate)(*component);
    if (!valid) {
        return makeError(valid.error().code, std::format("{}: {}", name, valid.error().message));
    }
    return {};
}

} // namespace

Result<void> validateEntity(const Registry& registry, Entity entity) {
    const auto* body = registry.get<RigidBody>(entity);
    const auto* character = registry.get<Character>(entity);
    if (body != nullptr && character != nullptr) {
        return makeError(ErrorCode::InvalidArgument, std::string(kBodyOrCharacter));
    }
    const std::array checks{
        checkComponent<Transform>(registry, entity, "Transform",
                                  [](const Transform& transform) -> Result<void> {
                                      if (auto valid = validated(transform); !valid) {
                                          return std::unexpected(valid.error());
                                      }
                                      return {};
                                  }),
        checkComponent<RigidBody>(registry, entity, "RigidBody", validateRigidBody),
        checkComponent<Character>(registry, entity, "Character", validateCharacter),
        checkComponent<CharacterInput>(registry, entity, "CharacterInput", validateCharacterInput),
        checkComponent<Light>(registry, entity, "Light", validateLight),
        checkComponent<Spin>(registry, entity, "Spin",
                             [&](const Spin& spin) -> Result<void> {
                                 if (auto valid = validateSpin(spin); !valid) {
                                     return valid;
                                 }
                                 return validateSpinBody(body, character);
                             }),
        checkComponent<Animator>(
            registry, entity, "Animator",
            [](const Animator& animator) -> Result<void> {
                return validated(animator, &animator).transform([](const Animator&) {});
            }),
        checkComponent<IkTarget>(
            registry, entity, "IkTarget",
            [&](const IkTarget& target) { return validateIkTarget(registry, target); }),
        checkComponent<FootIk>(registry, entity, "FootIk", validateFootIk),
        checkComponent<VirtualCamera>(registry, entity, "VirtualCamera", validateVirtualCamera),
        checkComponent<CameraRig>(
            registry, entity, "CameraRig",
            [&](const CameraRig& rig) { return validateCameraRig(registry, entity, rig); }),
        checkComponent<Sequence>(registry, entity, "Sequence", validateSequence),
        checkComponent<NavBlocker>(registry, entity, "NavBlocker", validateNavBlocker),
        checkComponent<NavAgent>(registry, entity, "NavAgent", validateNavAgent),
        checkComponent<AudioSource>(registry, entity, "AudioSource", validateAudioSource),
        checkComponent<ParticleEmitter>(registry, entity, "ParticleEmitter",
                                        validateParticleEmitter),
        checkComponent<Flurry>(registry, entity, "Flurry", validateFlurry),
        checkComponent<Decal>(registry, entity, "Decal", validateDecal),
        checkComponent<Mirror>(registry, entity, "Mirror", validateMirror),
        checkComponent<FogVolume>(registry, entity, "FogVolume", validateFogVolume),
        checkComponent<Joint>(
            registry, entity, "Joint",
            [&](const Joint& joint) -> Result<void> {
                const auto known = [&](Entity e) { return !e.isValid() || registry.alive(e); };
                if (!known(joint.a) || !known(joint.b)) {
                    return makeError(ErrorCode::InvalidArgument, "names an unknown entity");
                }
                return validateJoint(joint);
            }),
        checkComponent<Script>(registry, entity, "Script",
                               [](const Script& script) -> Result<void> {
                                   if (validScriptName(textOf(script.name))) {
                                       return {};
                                   }
                                   return makeError(ErrorCode::InvalidArgument,
                                                    "names are 1-63 bytes of [A-Za-z0-9_.-]");
                               }),
        checkComponent<ScriptState>(registry, entity, "ScriptState", validateScriptState),
    };
    for (const Result<void>& check : checks) {
        if (!check) {
            return check;
        }
    }
    return {};
}

Result<void> validateLoaded(const Registry& registry) {
    if (auto fog = validateFog(registry.resource<Fog>()); !fog) {
        return fog;
    }
    if (auto environment = validateEnvironment(registry.resource<Environment>()); !environment) {
        return environment;
    }
    if (auto camera = validateCamera(registry.resource<Camera>()); !camera) {
        return camera;
    }
    if (auto mix = validateAudioMix(registry.resource<AudioMix>()); !mix) {
        return mix;
    }
    if (auto navigation = validateNavigation(registry.resource<Navigation>()); !navigation) {
        return navigation;
    }
    bool sun = false;
    for (const Entity e : registry.entities()) {
        if (auto valid = validateEntity(registry, e); !valid) {
            return makeError(valid.error().code,
                             std::format("entity {}: {}", e.packed(), valid.error().message));
        }
        const auto* light = registry.get<Light>(e);
        if (light != nullptr && light->kind == LightKind::Sun && std::exchange(sun, true)) {
            return makeError(ErrorCode::InvalidArgument, "a world holds at most one Sun light");
        }
    }
    if (auto few = validateCounts(countOf<Decal>(registry), countOf<Mirror>(registry),
                                  countOf<FogVolume>(registry));
        !few) {
        return few;
    }
    std::vector<std::uint32_t> keys;
    registry.each<const Persistent>(
        [&keys](Entity, const Persistent& persistent) { keys.push_back(persistent.key); });
    return validateKeys(std::move(keys));
}

Result<void> validateKeys(std::vector<std::uint32_t> keys) {
    std::ranges::sort(keys);
    if (!keys.empty() && keys.front() == 0) {
        return makeError(ErrorCode::InvalidArgument, "the key of a Persistent component is not 0");
    }
    if (const auto twice = std::ranges::adjacent_find(keys); twice != keys.end()) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("two entities have the Persistent key {}", *twice));
    }
    return {};
}

Result<void> validateCounts(std::size_t decals, std::size_t mirrors, std::size_t fogVolumes) {
    if (decals > kMaxDecals) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("a world holds at most {} decals", kMaxDecals));
    }
    if (mirrors > kMaxMirrors) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("a world holds at most {} mirrors", kMaxMirrors));
    }
    if (fogVolumes > kMaxFogVolumes) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("a world holds at most {} fog volumes", kMaxFogVolumes));
    }
    return {};
}

Result<void> validateSpinBody(const RigidBody* body, const Character* character) {
    if ((body != nullptr && body->motion != MotionType::Kinematic) || character != nullptr) {
        return makeError(ErrorCode::InvalidArgument,
                         "Spin needs an entity without physics or a kinematic rigid body");
    }
    return {};
}

Result<void> validateParticleEmitter(const ParticleEmitter& emitter) {
    const auto unit = [](float v) { return std::isfinite(v) && v >= 0.0F && v <= 1.0F; };
    const auto unitColor = [&unit](const Vec3& c) { return unit(c.x) && unit(c.y) && unit(c.z); };
    const Vec3& a = emitter.acceleration;
    const Vec3& e = emitter.emission;
    const bool valid =
        std::isfinite(emitter.rate) && emitter.rate >= 0.0F && positive(emitter.lifetime) &&
        emitter.rate * emitter.lifetime <= kMaxParticlesPerEmitter &&
        std::isfinite(emitter.speed) && emitter.speed >= 0.0F && std::isfinite(emitter.coneAngle) &&
        emitter.coneAngle >= 0.0F && emitter.coneAngle <= kPi && std::isfinite(a.x) &&
        std::isfinite(a.y) && std::isfinite(a.z) && positive(emitter.sizeStart) &&
        positive(emitter.sizeEnd) && unitColor(emitter.colorStart) && unitColor(emitter.colorEnd) &&
        unit(emitter.opacityStart) && unit(emitter.opacityEnd) && std::isfinite(e.x) &&
        std::isfinite(e.y) && std::isfinite(e.z) && e.x >= 0.0F && e.y >= 0.0F && e.z >= 0.0F;
    if (!valid) {
        return makeError(ErrorCode::InvalidArgument,
                         "particle emitter needs rate >= 0, lifetime > 0, rate * lifetime <= "
                         "4096, speed >= 0, coneAngle in [0, pi], finite acceleration, positive "
                         "sizes, colors and opacities in [0, 1] and non-negative emission");
    }
    return {};
}

Result<void> validateFlurry(const Flurry& flurry) {
    const Vec3& v = flurry.velocity;
    const bool valid = flurry.count <= kMaxFlurryCount && std::isfinite(v.x) &&
                       std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(flurry.sway) &&
                       flurry.sway >= 0.0F && positive(flurry.swayPeriod) &&
                       std::isfinite(flurry.spin) && positive(flurry.scaleMin) &&
                       positive(flurry.scaleMax) && flurry.scaleMin <= flurry.scaleMax;
    if (!valid) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("a flurry needs a count of at most {}, a finite velocity and "
                                     "spin, sway >= 0, a positive swayPeriod and 0 < scaleMin <= "
                                     "scaleMax",
                                     kMaxFlurryCount));
    }
    return {};
}

Result<Animator> validated(const Animator& animator, const Animator* current) {
    constexpr float kMaxSpeed = 100.0F;
    constexpr double kMaxTime = 1e9;
    if (animator.clip.back() != '\0') {
        return makeError(ErrorCode::InvalidArgument, "clip names hold at most 63 bytes");
    }
    if (!(std::abs(animator.time) <= kMaxTime) || !(std::abs(animator.speed) <= kMaxSpeed)) {
        return makeError(ErrorCode::InvalidArgument,
                         "animator needs a time within 1e9 s and a speed within +-100");
    }
    if (animator.rootMotion > 1) {
        return makeError(ErrorCode::InvalidArgument, "rootMotion is 0 or 1");
    }
    Animator next = animator;
    const bool seek =
        current == nullptr || current->time != next.time || current->clip != next.clip;
    next.previousTime = seek ? next.time : current->previousTime;
    return next;
}

Result<void> validateIkTarget(const Registry& registry, const IkTarget& target) {
    if (target.model.isValid() && !registry.alive(target.model)) {
        return makeError(ErrorCode::InvalidArgument, "names an unknown entity");
    }
    if (target.chain.back() != '\0') {
        return makeError(ErrorCode::InvalidArgument, "chain names hold at most 63 bytes");
    }
    if (!within(target.weight, 0.0F, 1.0F)) {
        return makeError(ErrorCode::InvalidArgument, "the weight of an IkTarget is in [0, 1]");
    }
    return {};
}

Result<void> validateFootIk(const FootIk& feet) {
    if (!within(feet.weight, 0.0F, 1.0F) || !within(feet.reach, 0.01F, 10.0F)) {
        return makeError(ErrorCode::InvalidArgument,
                         "FootIk needs a weight in [0, 1] and a reach in [0.01, 10] m");
    }
    return {};
}

Result<void> validateAudioSource(const AudioSource& source) {
    constexpr double kMaxTime = 1e9;
    const auto within = [](auto value, decltype(value) low, decltype(value) high) {
        return value >= low && value <= high; // False for NaN.
    };
    if (!within(source.time, 0.0, kMaxTime)) {
        return makeError(ErrorCode::InvalidArgument, "time must be within 0 and 1e9 s");
    }
    if (!within(source.gain, 0.0F, kMaxSoundGain) ||
        !within(source.pitch, audio::kMinPitch, audio::kMaxPitch) ||
        !within(source.minDistance, kMinSoundDistance, kMaxSoundDistance)) {
        return makeError(ErrorCode::InvalidArgument,
                         "gain must be in [0, 16], pitch in [0.25, 4], minDistance in "
                         "[0.01, 10000]");
    }
    if (source.playing > 1 || source.spatial > 1) {
        return makeError(ErrorCode::InvalidArgument, "playing and spatial are 0 or 1");
    }
    return {};
}

Result<void> validateAudioMix(const AudioMix& mix) {
    static constexpr float kMaxBusGain = 4.0F;
    const bool valid =
        std::ranges::all_of(std::array{mix.music, mix.ambience, mix.effects, mix.voice, mix.ui},
                            [](float gain) { return gain >= 0.0F && gain <= kMaxBusGain; }) &&
        mix.duck >= 0.0F && mix.duck <= 1.0F;
    if (!valid) {
        return makeError(ErrorCode::InvalidArgument,
                         "an AudioMix has gains in [0, 4] and duck in [0, 1]");
    }
    return {};
}

bool validMusicState(std::string_view name) noexcept {
    return name.size() < sizeof(Music::state) && !name.contains('\0');
}

Result<void> validateDecal(const Decal& decal) {
    const auto unit = [](float v) { return std::isfinite(v) && v >= 0.0F && v <= 1.0F; };
    const Vec3& c = decal.color;
    const bool valid = unit(c.x) && unit(c.y) && unit(c.z) && unit(decal.opacity) &&
                       unit(decal.roughness) && unit(decal.metallic) &&
                       std::isfinite(decal.angleFade) && decal.angleFade >= 0.0F &&
                       decal.angleFade <= 0.5F * kPi;
    if (!valid) {
        return makeError(ErrorCode::InvalidArgument,
                         "decal needs color, opacity, roughness and metallic in [0, 1] and "
                         "angleFade in [0, pi / 2]");
    }
    return {};
}

Result<void> validateMirror(const Mirror& mirror) {
    const auto finite = [](const Vec3& v) {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    };
    const float u = length(mirror.halfU);
    const float v = length(mirror.halfV);
    // Written so NaN fails.
    const bool valid = finite(mirror.center) && u > 0.0F && v > 0.0F && std::isfinite(u * v) &&
                       std::abs(dot(mirror.halfU, mirror.halfV)) <= 1e-3F * u * v;
    if (!valid) {
        return makeError(ErrorCode::InvalidArgument,
                         "mirror needs a finite center and halfU and halfV at right angles");
    }
    return {};
}

Result<void> validateFog(const Fog& fog) {
    if (!validMedium(fog.density, fog.heightFalloff, fog.albedo, fog.g)) {
        return makeError(
            ErrorCode::InvalidArgument,
            "fog needs density >= 0, heightFalloff >= 0, albedo in [0, 1] and |g| < 1");
    }
    return {};
}

Result<void> validateFogVolume(const FogVolume& volume) {
    if (!validMedium(volume.density, volume.heightFalloff, volume.albedo, volume.g)) {
        return makeError(
            ErrorCode::InvalidArgument,
            "a fog volume needs density >= 0, heightFalloff >= 0, albedo in [0, 1] and |g| < 1");
    }
    return {};
}

Result<void> validateEnvironment(const Environment& environment) {
    if (environment.mode != EnvironmentMode::Map) {
        return {};
    }
    const bool valid = !environment.map.isNull() && std::isfinite(environment.strength) &&
                       environment.strength > 0.0F && std::isfinite(environment.rotation);
    if (!valid) {
        return makeError(ErrorCode::InvalidArgument,
                         "an environment map needs a map, strength > 0 and a finite rotation");
    }
    return {};
}

Result<void> validateCamera(const Camera& camera) {
    constexpr float kMaxEv100 = 30.0F;
    constexpr std::uint32_t kMaxBlades = 16;
    const auto finite = [](float v) { return std::isfinite(v); };
    const auto tilt = [](float v) { return std::isfinite(v) && std::abs(v) < 0.5F * kPi; };
    const bool view = finite(camera.verticalFov) && camera.verticalFov > 0.0F &&
                      camera.verticalFov < kPi && finite(camera.ev100) &&
                      std::abs(camera.ev100) <= kMaxEv100 && finite(camera.orthographicHeight) &&
                      (camera.orthographicHeight == 0.0F || (camera.orthographicHeight >= 0.01F &&
                                                             camera.orthographicHeight <= 1000.0F));
    const bool lens =
        finite(camera.focalLength) && camera.focalLength > 0.0F && finite(camera.fNumber) &&
        (camera.fNumber == 0.0F || camera.fNumber >= 0.5F) && finite(camera.focusDistance) &&
        camera.focusDistance > 0.0F &&
        camera.focusDistance ==
            focusInReach(camera.focusDistance, camera.focalLength, camera.fNumber) &&
        finite(camera.shutterAngle) && camera.shutterAngle >= 0.0F &&
        camera.shutterAngle <= 2.0F * kPi &&
        (camera.bladeCount == 0 || (camera.bladeCount >= 3 && camera.bladeCount <= kMaxBlades)) &&
        tilt(camera.tiltShift.x) && tilt(camera.tiltShift.y);
    if (auto pose = validated(Transform{.position = camera.position, .rotation = camera.rotation});
        !pose) {
        return makeError(pose.error().code, std::format("camera {}", pose.error().message));
    }
    if (!view || !lens) {
        return makeError(
            ErrorCode::InvalidArgument,
            "camera needs 0 < fov < pi, EV100 in [-30, 30], focalLength > 0, fNumber 0 "
            "or >= 0.5, focusDistance > 0 and with an fNumber at least 1.01 focalLength, "
            "shutterAngle in [0, 2pi], bladeCount 0 or "
            "3..16, |tiltShift| < pi/2 and orthographicHeight 0 or in [0.01, 1000]");
    }
    return {};
}

Result<void> validateSpin(const Spin& spin) {
    const float axisLength = length(spin.axis);
    if (!std::isfinite(axisLength) || std::abs(axisLength - 1.0F) > 1e-3F ||
        !std::isfinite(spin.radiansPerSecond)) {
        return makeError(ErrorCode::InvalidArgument, "spin needs a unit axis and a finite rate");
    }
    return {};
}

Result<void> validateScriptState(const ScriptState& state) {
    if (!std::ranges::all_of(state.values, [](double v) { return std::isfinite(v); })) {
        return makeError(ErrorCode::InvalidArgument, "script state values must be finite");
    }
    return {};
}

} // namespace kagami::runtime
