// SPDX-License-Identifier: Apache-2.0
#include "particle_step.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/color.hpp>
#include <kagami/core/log.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <span>
#include <string_view>
#include <utility>

namespace kagami::runtime {
namespace {

constexpr Mat3d kRec2020ToRec709 = color::rgbToRgb(color::kRec2020, color::kRec709);
constexpr Mat3d kRec2020ToXyz = color::rgbToXyz(color::kRec2020);

/// Radiance a rect light's visible surface emits: intensity times the luminance-normalized color
/// (as the renderer normalizes light colors), expressed in the material's Rec.709 primaries.
[[nodiscard]] std::array<float, 3> proxyEmission(const Light& light) {
    const Vec3d c{light.color.x, light.color.y, light.color.z};
    const auto& y = kRec2020ToXyz.m[1];
    const double luminance = (y[0] * c.x) + (y[1] * c.y) + (y[2] * c.z);
    const double scale = static_cast<double>(light.intensity) / luminance;
    const Vec3d rec709 = kRec2020ToRec709 * c;
    return {static_cast<float>(rec709.x * scale), static_cast<float>(rec709.y * scale),
            static_cast<float>(rec709.z * scale)};
}

[[nodiscard]] renderer::Placement placementOf(const Transform& t) {
    return renderer::Placement{.position = t.position, .rotation = t.rotation, .scale = t.scale};
}

[[nodiscard]] renderer::LightType lightType(LightKind kind) {
    switch (kind) {
    case LightKind::Directional:
    case LightKind::Sun:
        return renderer::LightType::Directional;
    case LightKind::Spot:
        return renderer::LightType::Spot;
    case LightKind::Rect:
        return renderer::LightType::Rect;
    }
    KAGAMI_ASSERT(false, "invalid LightKind");
    return renderer::LightType::Directional;
}

[[nodiscard]] renderer::FogDesc fogOf(const Fog& fog) {
    return renderer::FogDesc{.density = fog.density,
                             .heightFalloff = fog.heightFalloff,
                             .albedo = {fog.albedo.x, fog.albedo.y, fog.albedo.z},
                             .g = fog.g};
}

[[nodiscard]] renderer::FogVolumeDesc fogVolumeOf(const FogVolume& volume,
                                                  const renderer::Placement& placement) {
    renderer::FogVolumeDesc desc{
        .placement = placement,
        .medium = {.density = volume.density,
                   .heightFalloff = volume.heightFalloff,
                   .albedo = {volume.albedo.x, volume.albedo.y, volume.albedo.z},
                   .g = volume.g}};
    switch (volume.shape) {
    case FogVolumeShape::Box:
        desc.shape = renderer::FogVolumeShape::Box;
        break;
    case FogVolumeShape::Ellipsoid:
        desc.shape = renderer::FogVolumeShape::Ellipsoid;
        break;
    }
    return desc;
}

[[nodiscard]] std::uint32_t teleportsOf(const Registry& registry, Entity entity) {
    const auto* previous = registry.get<PreviousTransform>(entity);
    return previous != nullptr ? previous->teleports : 0;
}

/// Longest particle step, seconds: a stalled frame does not release a burst.
constexpr double kMaxParticleStep = 0.25;

/// Seconds. What follows it freezes while ticks pause.
[[nodiscard]] double simulationTime(const World& world) {
    return (static_cast<double>(world.tickIndex()) + world.interpolationAlpha()) /
           World::kTicksPerSecond;
}

/// Moves what an entity names to `out`, or says of what it is missing.
template <typename T>
[[nodiscard]] Result<void> take(Result<T> loaded, std::string_view owner, T& out) {
    if (!loaded) {
        return makeError(loaded.error().code, std::format("{}: {}", owner, loaded.error().message));
    }
    out = std::move(*loaded);
    return {};
}

[[nodiscard]] Result<renderer::EnvironmentDesc>
environmentOf(const Environment& environment, AssetLibrary& assets, renderer::Renderer& renderer) {
    renderer::EnvironmentDesc desc{
        .radiance = {environment.radiance.x, environment.radiance.y, environment.radiance.z}};
    switch (environment.mode) {
    case EnvironmentMode::Uniform:
        desc.mode = renderer::EnvironmentMode::Uniform;
        break;
    case EnvironmentMode::Atmosphere:
        desc.mode = renderer::EnvironmentMode::Atmosphere;
        break;
    case EnvironmentMode::Map: {
        EnvironmentAsset map;
        if (auto found =
                take(assets.loadEnvironment(renderer, environment.map), "environment", map);
            !found) {
            return std::unexpected(found.error());
        }
        desc.mode = renderer::EnvironmentMode::Map;
        desc.map = map.image;
        desc.table = map.table;
        desc.scale = environment.strength * map.radianceScale;
        desc.rotation = environment.rotation;
        break;
    }
    }
    return desc;
}

/// Clears the `seen` marks of per-entity materials before a build.
void unmark(auto& materials) {
    for (auto& entry : materials) {
        entry.second.seen = false;
    }
}

/// Removes the per-entity materials that are not marked `seen`.
void sweep(auto& materials, renderer::Renderer& renderer) {
    std::erase_if(materials, [&renderer](const auto& entry) {
        if (entry.second.seen) {
            return false;
        }
        const Result<void> removed = renderer.removeMaterial(entry.second.id);
        KAGAMI_ASSERT(removed.has_value(), "the frame builder has its own materials");
        return true;
    });
}

} // namespace

renderer::CameraDesc cameraOf(const Camera& camera) {
    return renderer::CameraDesc{.position = camera.position,
                                .rotation = camera.rotation,
                                .verticalFov = camera.verticalFov,
                                .orthographicHeight = camera.orthographicHeight,
                                .ev100 = camera.ev100,
                                .focalLength = camera.focalLength,
                                .fNumber = camera.fNumber,
                                .focusDistance = camera.focusDistance,
                                .shutterAngle = camera.shutterAngle,
                                .bladeCount = camera.bladeCount,
                                .tiltShift = {camera.tiltShift.x, camera.tiltShift.y}};
}

Result<FrameBuilder> FrameBuilder::create(renderer::Renderer& renderer) {
    const MeshBuffers panel = makePanel();
    auto mesh = uploadMesh(renderer, panel, "rect_light_proxy");
    if (!mesh) {
        return std::unexpected(mesh.error());
    }
    return FrameBuilder(*mesh);
}

Result<renderer::MaterialId> FrameBuilder::proxyMaterial(std::uint64_t key, const Light& light,
                                                         renderer::Renderer& renderer) {
    const std::array<float, 3> emission = proxyEmission(light);
    const renderer::MaterialDesc desc{
        .baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
        .emissive = emission,
        .metallic = 0.0F,
        .specular = 0.0F,
    };
    if (const auto it = proxyMaterials_.find(key); it != proxyMaterials_.end()) {
        it->second.seen = true;
        if (it->second.emission != emission) {
            if (auto updated = renderer.updateMaterial(it->second.id, desc); !updated) {
                return std::unexpected(updated.error());
            }
            it->second.emission = emission;
        }
        return it->second.id;
    }
    auto material = renderer.addMaterial(desc);
    if (material) {
        proxyMaterials_.emplace(key,
                                ProxyMaterial{.id = *material, .emission = emission, .seen = true});
    }
    return material;
}

Result<void> FrameBuilder::addDecal(Entity entity, const Decal& decal,
                                    const renderer::Placement& placement, AssetLibrary& assets,
                                    renderer::Renderer& renderer) {
    DecalLook look{.color = {decal.color.x, decal.color.y, decal.color.z, decal.opacity},
                   .roughness = decal.roughness,
                   .metallic = decal.metallic};
    for (const auto& [guid, image] :
         {std::pair{decal.texture, &look.texture}, std::pair{decal.normalTexture, &look.normal}}) {
        if (guid.isNull()) {
            continue;
        }
        if (auto found = take(assets.loadImage(renderer, guid), "decal", *image); !found) {
            return found;
        }
    }
    const renderer::MaterialDesc desc{.baseColorFactor = look.color,
                                      .metallic = look.metallic,
                                      .roughness = look.roughness,
                                      .baseColor = look.texture,
                                      .normal = look.normal};
    renderer::MaterialId id;
    if (const auto it = decalMaterials_.find(entity.packed()); it != decalMaterials_.end()) {
        if (it->second.look != look) {
            if (auto updated = renderer.updateMaterial(it->second.id, desc); !updated) {
                return std::unexpected(updated.error());
            }
            it->second.look = look;
        }
        it->second.seen = true;
        id = it->second.id;
    } else {
        const auto material = renderer.addMaterial(desc);
        if (!material) {
            return std::unexpected(material.error());
        }
        decalMaterials_.emplace(entity.packed(),
                                DecalMaterial{.id = *material, .look = look, .seen = true});
        id = *material;
    }
    decals_.push_back(
        renderer::DecalDesc{.placement = placement, .material = id, .angleFade = decal.angleFade});
    return {};
}

renderer::Placement FrameBuilder::previousOf(const Rendered& current) const {
    const auto it = std::ranges::lower_bound(rendered_, current.entity, {}, &Rendered::entity);
    const bool moved = it != rendered_.end() && it->entity == current.entity &&
                       (continuous_ || it->teleports == current.teleports);
    return moved ? it->placement : current.placement;
}

Result<void> FrameBuilder::addModel(const World& world, Entity entity, const Model& model,
                                    const renderer::Placement& current,
                                    const renderer::Placement& previous, AssetLibrary& assets,
                                    renderer::Renderer& renderer) {
    const Registry& registry = world.registry();
    const auto* body = registry.get<RigidBody>(entity);
    // Scripts, sequences and parents may still move it: the renderer then drops its batch.
    const bool stationary =
        registry.get<Script>(entity) == nullptr && registry.get<Spin>(entity) == nullptr &&
        registry.get<Character>(entity) == nullptr && registry.get<Animator>(entity) == nullptr &&
        registry.get<AnimationGraph>(entity) == nullptr &&
        registry.get<NavAgent>(entity) == nullptr &&
        (body == nullptr || body->motion == MotionType::Static);
    std::uint32_t index = 0;
    if (auto found = take(assets.load(renderer, model.asset), "entity", index); !found) {
        return found;
    }
    std::optional<renderer::MaterialId> overrideMaterial;
    std::uint32_t overridePart = 0xFFFFFFFFU;
    if (const auto* mat = world.registry().get<MaterialOverride>(entity);
        mat != nullptr && !mat->material.isNull()) {
        renderer::MaterialId id;
        if (auto found = take(assets.loadMaterial(renderer, mat->material), "material", id);
            !found) {
            return found;
        }
        overrideMaterial = id;
        overridePart = mat->part;
    }
    const Asset& asset = assets.at(index);
    const std::uint32_t firstPose =
        asset.animation != nullptr ? addPoses(world, entity, current, asset) : 0;
    for (std::uint32_t partIndex = 0; partIndex < asset.parts.size(); ++partIndex) {
        const AssetPart& part = asset.parts[partIndex];
        const bool applyOverride = overrideMaterial.has_value() &&
                                   (overridePart == 0xFFFFFFFFU || overridePart == partIndex);
        instances_.push_back(
            renderer::InstanceDesc{.mesh = part.mesh,
                                   .material = applyOverride ? *overrideMaterial : part.material,
                                   .entity = entity.index(),
                                   .current = current,
                                   .previous = previous,
                                   .cameraHidden = model.camera == CameraVisibility::Hidden,
                                   .stationary = stationary,
                                   .pose = part.skin ? firstPose + *part.skin : renderer::kNoPose});
    }
    return {};
}

Result<void> FrameBuilder::addMirror(Entity entity, const Mirror& mirror, std::size_t firstPart,
                                     const renderer::Renderer& renderer) {
    const auto part = std::find_if(instances_.begin() + static_cast<std::ptrdiff_t>(firstPart),
                                   instances_.end(), [&](const renderer::InstanceDesc& instance) {
                                       return renderer.isMirror(instance.material);
                                   });
    if (part == instances_.end()) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("entity {}: a Mirror needs a Model with a smooth metal part",
                                     entity.packed()));
    }
    mirrors_.push_back({.instance = static_cast<std::uint32_t>(part - instances_.begin()),
                        .center = mirror.center,
                        .halfU = mirror.halfU,
                        .halfV = mirror.halfV});
    return {};
}

Result<void> FrameBuilder::addParts(const World& world, Entity entity,
                                    const renderer::Placement& current,
                                    const renderer::Placement& previous, AssetLibrary& assets,
                                    renderer::Renderer& renderer) {
    const std::size_t firstPart = instances_.size();
    if (const auto* model = world.registry().get<Model>(entity); model != nullptr) {
        if (auto added = addModel(world, entity, *model, current, previous, assets, renderer);
            !added) {
            return added;
        }
    }
    const auto* mirror = world.registry().get<Mirror>(entity);
    return mirror == nullptr ? Result<void>{} : addMirror(entity, *mirror, firstPart, renderer);
}

Result<void> FrameBuilder::addLight(Entity entity, const Light& light,
                                    const renderer::Placement& current,
                                    const renderer::Placement& previous, AssetLibrary& assets,
                                    renderer::Renderer& renderer) {
    LightProfileAsset profile;
    if (!light.ies.isNull()) {
        if (auto found = take(assets.loadLightProfile(renderer, light.ies), "light", profile);
            !found) {
            return found;
        }
    }
    renderer::ImageId gobo;
    if (!light.gobo.isNull()) {
        if (auto found = take(assets.loadImage(renderer, light.gobo), "light", gobo); !found) {
            return found;
        }
    }
    // The renderer takes one key light (Light::response).
    const bool toonKey = light.response == LightResponse::ToonKey &&
                         std::ranges::none_of(lights_, &renderer::LightDesc::toonKey);
    lights_.push_back(renderer::LightDesc{.type = lightType(light.kind),
                                          .placement = current,
                                          .intensity = light.intensity,
                                          .color = {light.color.x, light.color.y, light.color.z},
                                          .innerConeAngle = light.innerCone,
                                          .outerConeAngle = light.outerCone,
                                          .size = {light.size.x, light.size.y},
                                          .radius = light.radius,
                                          .profile = profile.image,
                                          .profileSolidAngle = profile.solidAngle,
                                          .gobo = gobo,
                                          .angularRadius = light.angularRadius,
                                          .sun = light.kind == LightKind::Sun,
                                          .toonKey = toonKey});
    // A hidden rect keeps its analytic light; only the camera-visible quad goes.
    if (light.kind != LightKind::Rect || light.camera == CameraVisibility::Hidden) {
        return {};
    }
    auto material = proxyMaterial(entity.packed(), light, renderer);
    if (!material) {
        return std::unexpected(material.error());
    }
    const auto scaled = [&light](renderer::Placement p) {
        p.scale = Vec3{light.size.x, light.size.y, 1.0F};
        return p;
    };
    instances_.push_back(renderer::InstanceDesc{.mesh = panel_,
                                                .material = *material,
                                                .entity = entity.index(),
                                                .current = scaled(current),
                                                .previous = scaled(previous),
                                                .lightProxy = true});
    return {};
}

Result<void> FrameBuilder::resolveEmitters(const World& world, AssetLibrary& assets,
                                           renderer::Renderer& renderer) {
    emitterBindings_.clear();
    const Registry& registry = world.registry();
    for (const Entity entity : registry.entities()) {
        const auto* emitter = registry.get<ParticleEmitter>(entity);
        if (emitter == nullptr || registry.get<Transform>(entity) == nullptr) {
            continue;
        }
        renderer::ImageId texture;
        if (!emitter->texture.isNull()) {
            if (auto found =
                    take(assets.loadImage(renderer, emitter->texture), "particle emitter", texture);
                !found) {
                return found;
            }
        }
        emitterBindings_.emplace_back(entity, texture);
    }
    return {};
}

double FrameBuilder::addParticles(const World& world, bool restart) {
    const double time = simulationTime(world);
    if (restart) {
        emitters_.clear();
    }
    const double step = restart || !particleTime_ ? 0.0 : time - *particleTime_;
    particleTime_ = time;
    const auto dt = static_cast<float>(std::clamp(step, 0.0, kMaxParticleStep));
    particles_.clear();
    for (auto& [key, state] : emitters_) {
        state.seen = false;
    }
    for (const auto& [entity, texture] : emitterBindings_) {
        const auto* emitter = world.registry().get<ParticleEmitter>(entity);
        const auto [it, inserted] = emitters_.try_emplace(
            entity.packed(), EmitterState{.random = Pcg32(entity.packed(), 0x9E3779B97F4A7C15ULL)});
        EmitterState& state = it->second;
        state.seen = true;
        stepEmitter(*emitter, world.renderTransform(entity), dt, state);
        for (const Particle& p : state.particles) {
            const float t = p.age / emitter->lifetime;
            const Vec3& c0 = emitter->colorStart;
            const Vec3& c1 = emitter->colorEnd;
            const Vec3& e = emitter->emission;
            particles_.push_back(renderer::ParticleDesc{
                .position = p.position,
                .size = std::lerp(emitter->sizeStart, emitter->sizeEnd, t),
                .rotation = p.rotation,
                .color = {std::lerp(c0.x, c1.x, t), std::lerp(c0.y, c1.y, t),
                          std::lerp(c0.z, c1.z, t),
                          std::lerp(emitter->opacityStart, emitter->opacityEnd, t)},
                .emission = {e.x, e.y, e.z},
                .texture = texture});
        }
    }
    std::erase_if(emitters_, [](const auto& entry) { return !entry.second.seen; });
    return step;
}

void FrameBuilder::releaseMaterials(renderer::Renderer& renderer) {
    unmark(proxyMaterials_);
    unmark(decalMaterials_);
    sweep(proxyMaterials_, renderer);
    sweep(decalMaterials_, renderer);
}

Result<renderer::FrameDesc> FrameBuilder::build(const World& world, AssetLibrary& assets,
                                                renderer::Renderer& renderer) {
    instances_.clear();
    lights_.clear();
    next_.clear();
    decals_.clear();
    mirrors_.clear();
    fogVolumes_.clear();
    poses_.clear();
    // A failed build may have marked proxies; only this build's marks decide what goes.
    unmark(skeletons_);
    for (auto& [key, skeleton] : skeletons_) {
        if (std::exchange(skeleton.returned, false)) {
            std::swap(skeleton.previous, skeleton.current);
        }
    }
    unmark(proxyMaterials_);
    unmark(decalMaterials_);
    const Registry& registry = world.registry();
    limbTargets_.clear();
    registry.each<const IkTarget, const Transform>(
        [&](Entity entity, const IkTarget& target, const Transform&) {
            limbTargets_.push_back({.entity = entity.index(),
                                    .target = target,
                                    .position = world.renderTransform(entity).position});
        });
    std::ranges::sort(limbTargets_, {}, &LimbTarget::entity);
    registry.each<const FogVolume, const Transform>(
        [&](Entity entity, const FogVolume& volume, const Transform&) {
            fogVolumes_.push_back(fogVolumeOf(volume, placementOf(world.renderTransform(entity))));
        });
    for (const Entity entity : registry.entities()) {
        if (registry.get<Transform>(entity) == nullptr) {
            continue;
        }
        const renderer::Placement current = placementOf(world.renderTransform(entity));
        next_.push_back({.entity = entity.packed(),
                         .placement = current,
                         .teleports = teleportsOf(registry, entity)});
        const renderer::Placement previous = previousOf(next_.back());
        if (const auto* decal = registry.get<Decal>(entity); decal != nullptr) {
            if (auto added = addDecal(entity, *decal, current, assets, renderer); !added) {
                return std::unexpected(added.error());
            }
        }
        if (auto added = addParts(world, entity, current, previous, assets, renderer); !added) {
            return std::unexpected(added.error());
        }
        const auto* light = registry.get<Light>(entity);
        if (light == nullptr) {
            continue;
        }
        if (auto added = addLight(entity, *light, current, previous, assets, renderer); !added) {
            return std::unexpected(added.error());
        }
    }
    if (auto added = addFlurries(world, simulationTime(world), assets, renderer); !added) {
        return std::unexpected(added.error());
    }
    if (auto resolved = resolveEmitters(world, assets, renderer); !resolved) {
        return std::unexpected(resolved.error());
    }
    const auto environment = environmentOf(world.environment(), assets, renderer);
    if (!environment) {
        return std::unexpected(environment.error());
    }
    // Nothing below fails: history changes only for a frame that is returned.
    sweep(proxyMaterials_, renderer);
    sweep(decalMaterials_, renderer);
    std::erase_if(skeletons_, [](const auto& entry) { return !entry.second.seen; });
    for (auto& [key, skeleton] : skeletons_) {
        skeleton.returned = true;
    }
    std::ranges::sort(next_, {}, &Rendered::entity);
    std::swap(rendered_, next_);

    const renderer::CameraDesc camera = cameraOf(world.renderCamera());
    const bool continuous = std::exchange(continuous_, false) && revision_.has_value();
    const bool reset = !continuous && revision_ != world.revision();
    const std::uint32_t cuts = world.registry().resource<CameraView>().cuts;
    const bool cut = std::exchange(viewCuts_, cuts) != cuts;
    revision_ = world.revision();
    // Particles are not world state: a revision change (edit, commit, rollback) restarts them.
    const double timeStep = addParticles(world, reset);
    renderer::FrameDesc frame{
        .camera = camera,
        .previousCamera = cut ? camera : previousCamera_.value_or(camera),
        .instances = instances_,
        .poses = poses_,
        .lights = lights_,
        .particles = particles_,
        .decals = decals_,
        .mirrors = mirrors_,
        .environment = *environment,
        .fog = fogOf(world.registry().resource<Fog>()),
        .fogVolumes = fogVolumes_,
        .resetHistory = reset || cut,
        .frameIndex = frameIndex_++,
        .time = simulationTime(world),
        .timeStep = timeStep,
    };
    previousCamera_ = camera;
    return frame;
}

} // namespace kagami::runtime
