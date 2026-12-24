// SPDX-License-Identifier: Apache-2.0
#include "animate.hpp"
#include "particle_step.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/color.hpp>
#include <kagami/core/log.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <algorithm>
#include <cmath>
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

[[nodiscard]] renderer::EnvironmentDesc environmentOf(const Environment& environment) {
    renderer::EnvironmentDesc desc{
        .radiance = {environment.radiance.x, environment.radiance.y, environment.radiance.z}};
    switch (environment.mode) {
    case EnvironmentMode::Uniform:
        desc.mode = renderer::EnvironmentMode::Uniform;
        break;
    case EnvironmentMode::Atmosphere:
        desc.mode = renderer::EnvironmentMode::Atmosphere;
        break;
    }
    return desc;
}

[[nodiscard]] renderer::FogDesc fogOf(const Fog& fog) {
    return renderer::FogDesc{.density = fog.density,
                             .heightFalloff = fog.heightFalloff,
                             .albedo = {fog.albedo.x, fog.albedo.y, fog.albedo.z},
                             .g = fog.g};
}

[[nodiscard]] renderer::CameraDesc cameraOf(const Camera& camera) {
    return renderer::CameraDesc{.position = camera.position,
                                .rotation = camera.rotation,
                                .verticalFov = camera.verticalFov,
                                .ev100 = camera.ev100,
                                .focalLength = camera.focalLength,
                                .fNumber = camera.fNumber,
                                .focusDistance = camera.focusDistance,
                                .shutterAngle = camera.shutterAngle,
                                .bladeCount = camera.bladeCount,
                                .tiltShift = {camera.tiltShift.x, camera.tiltShift.y}};
}

[[nodiscard]] std::uint32_t teleportsOf(const Registry& registry, Entity entity) {
    const auto* previous = registry.get<PreviousTransform>(entity);
    return previous != nullptr ? previous->teleports : 0;
}

/// Longest particle step, seconds: a stalled frame does not release a burst.
constexpr double kMaxParticleStep = 0.25;

/// Clears the `seen` marks of per-entity materials before a build.
void unmark(auto& materials) {
    for (auto& entry : materials) {
        entry.second.seen = false;
    }
}

/// Drops the per-entity materials a successful build did not use, keeping their ids for reuse.
void recycle(auto& materials, std::vector<renderer::MaterialId>& free) {
    std::erase_if(materials, [&free](auto& entry) {
        if (!entry.second.seen) {
            free.push_back(entry.second.id);
        }
        return !entry.second.seen;
    });
}

} // namespace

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
    Result<renderer::MaterialId> material;
    if (freeProxies_.empty()) {
        material = renderer.addMaterial(desc);
    } else if (auto updated = renderer.updateMaterial(freeProxies_.back(), desc); !updated) {
        material = std::unexpected(updated.error());
    } else {
        material = freeProxies_.back();
        freeProxies_.pop_back();
    }
    if (material) {
        proxyMaterials_.emplace(key,
                                ProxyMaterial{.id = *material, .emission = emission, .seen = true});
    }
    return material;
}

Result<void> FrameBuilder::addDecal(Entity entity, const Decal& decal,
                                    const renderer::Placement& placement,
                                    const AssetLibrary& assets, renderer::Renderer& renderer) {
    DecalLook look{.color = {decal.color.x, decal.color.y, decal.color.z, decal.opacity},
                   .roughness = decal.roughness,
                   .metallic = decal.metallic};
    for (const auto& [guid, image] :
         {std::pair{decal.texture, &look.texture}, std::pair{decal.normalTexture, &look.normal}}) {
        if (guid.isNull()) {
            continue;
        }
        const std::optional<renderer::ImageId> resident = assets.findImage(guid);
        if (!resident) {
            return makeError(ErrorCode::NotFound,
                             "decal references an unknown texture " + toString(guid));
        }
        *image = *resident;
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
        Result<renderer::MaterialId> material;
        if (freeProxies_.empty()) {
            material = renderer.addMaterial(desc);
        } else if (auto updated = renderer.updateMaterial(freeProxies_.back(), desc); !updated) {
            material = std::unexpected(updated.error());
        } else {
            material = freeProxies_.back();
            freeProxies_.pop_back();
        }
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
    const bool moved =
        it != rendered_.end() && it->entity == current.entity && it->teleports == current.teleports;
    return moved ? it->placement : current.placement;
}

namespace {

/// Points the head axes of `poses`, those of one model, along the head joint's `matrix`.
void turnHead(std::span<renderer::PoseDesc> poses, const gpu::Float3x4& matrix) {
    const auto& [x, y, z] = matrix.rows;
    const Vec3 up{x.y, y.y, z.y};
    const Vec3 forward{x.z, y.z, z.z};
    // A clip may scale a joint to zero, which leaves no direction: keep those of the bind pose.
    if (length(up) == 0.0F || length(forward) == 0.0F) {
        return;
    }
    for (renderer::PoseDesc& pose : poses) {
        pose.headUp = normalize(up);
        pose.headForward = normalize(forward);
    }
}

} // namespace

std::optional<std::string_view> FrameBuilder::evaluatePose(const World& world, Entity entity,
                                                           const animation::AnimationSet& set) {
    const double alpha = world.interpolationAlpha();
    if (const auto* graph = world.registry().get<AnimationGraph>(entity);
        graph != nullptr && graph->layers > 0) {
        samples_.clear();
        const auto unknown = graphSamples(*world.library()->findMotionGraph(graph->graph), *graph,
                                          set, alpha, samples_);
        set.blend(samples_, pose_);
        return unknown;
    }
    const auto* animator = world.registry().get<Animator>(entity);
    const std::string_view name = animator != nullptr ? animator->clip.data() : "";
    const auto clip = set.findClip(name);
    if (!clip) {
        set.rest(pose_);
        return name.empty() ? std::nullopt : std::optional(name);
    }
    set.evaluate(*clip, std::lerp(animator->previousTime, animator->time, alpha),
                 animator->playback == Playback::Loop, pose_);
    return std::nullopt;
}

std::uint32_t FrameBuilder::addPoses(const World& world, Entity entity, const Asset& asset) {
    const animation::AnimationSet& set = *asset.animation;
    Skeleton& skeleton = skeletons_[entity.packed()];
    skeleton.seen = true;
    if (const auto unknown = evaluatePose(world, entity, set);
        unknown && skeleton.unknownClip != *unknown) {
        // A script may name any clip, so this must not stop the frame.
        logWarn("model {} has no clip \"{}\"", asset.name, *unknown);
        skeleton.unknownClip = *unknown;
    }
    std::size_t matrices = 0;
    for (const animation::Skin& skin : set.skins()) {
        matrices += skin.joints.size();
    }
    skeleton.current.resize(matrices);
    // Without a frame before this one, the pose does not move.
    const std::span<const gpu::Float3x4> previous =
        skeleton.previous.size() == matrices ? skeleton.previous : skeleton.current;
    const auto first = static_cast<std::uint32_t>(poses_.size());
    std::size_t offset = 0;
    for (std::uint32_t i = 0; i < set.skins().size(); ++i) {
        const std::size_t joints = set.skins()[i].joints.size();
        const std::span<gpu::Float3x4> current =
            std::span(skeleton.current).subspan(offset, joints);
        set.skinMatrices(i, pose_, current);
        poses_.push_back({.current = current, .previous = previous.subspan(offset, joints)});
        offset += joints;
    }
    if (asset.headSkin) {
        const std::span<renderer::PoseDesc> poses = std::span(poses_).subspan(first);
        turnHead(poses, poses[*asset.headSkin].current.front());
    }
    return first;
}

Result<void> FrameBuilder::addModel(const World& world, Entity entity, const Model& model,
                                    const renderer::Placement& current,
                                    const renderer::Placement& previous,
                                    const AssetLibrary& assets) {
    const std::optional<std::uint32_t> index = assets.find(model.asset);
    if (!index) {
        return makeError(ErrorCode::NotFound,
                         "entity references an unknown asset " + toString(model.asset));
    }
    const Asset& asset = assets.at(*index);
    const std::uint32_t firstPose = asset.animation != nullptr ? addPoses(world, entity, asset) : 0;
    for (const AssetPart& part : asset.parts) {
        instances_.push_back(
            renderer::InstanceDesc{.mesh = part.mesh,
                                   .material = part.material,
                                   .entity = entity.index(),
                                   .current = current,
                                   .previous = previous,
                                   .pose = part.skin ? firstPose + *part.skin : renderer::kNoPose});
    }
    return {};
}

Result<void> FrameBuilder::addLight(Entity entity, const Light& light,
                                    const renderer::Placement& current,
                                    const renderer::Placement& previous, const AssetLibrary& assets,
                                    renderer::Renderer& renderer) {
    LightProfileAsset profile;
    if (!light.ies.isNull()) {
        const LightProfileAsset* resident = assets.findLightProfile(light.ies);
        if (resident == nullptr) {
            return makeError(ErrorCode::NotFound,
                             "light references an unknown IES profile " + toString(light.ies));
        }
        profile = *resident;
    }
    renderer::ImageId gobo;
    if (!light.gobo.isNull()) {
        const std::optional<renderer::ImageId> resident = assets.findImage(light.gobo);
        if (!resident) {
            return makeError(ErrorCode::NotFound,
                             "light references an unknown gobo " + toString(light.gobo));
        }
        gobo = *resident;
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

Result<void> FrameBuilder::resolveEmitters(const World& world, const AssetLibrary& assets) {
    emitterBindings_.clear();
    const Registry& registry = world.registry();
    for (const Entity entity : registry.entities()) {
        const auto* emitter = registry.get<ParticleEmitter>(entity);
        if (emitter == nullptr || registry.get<Transform>(entity) == nullptr) {
            continue;
        }
        renderer::ImageId texture;
        if (!emitter->texture.isNull()) {
            const std::optional<renderer::ImageId> resident = assets.findImage(emitter->texture);
            if (!resident) {
                return makeError(ErrorCode::NotFound, "particle emitter references an unknown "
                                                      "texture " +
                                                          toString(emitter->texture));
            }
            texture = *resident;
        }
        emitterBindings_.emplace_back(entity, texture);
    }
    return {};
}

void FrameBuilder::addParticles(const World& world, float dt) {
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
}

Result<renderer::FrameDesc> FrameBuilder::build(const World& world, const AssetLibrary& assets,
                                                renderer::Renderer& renderer) {
    instances_.clear();
    lights_.clear();
    next_.clear();
    decals_.clear();
    poses_.clear();
    // A failed build may have marked proxies; only this build's marks decide what is recycled.
    unmark(skeletons_);
    for (auto& [key, skeleton] : skeletons_) {
        if (std::exchange(skeleton.returned, false)) {
            std::swap(skeleton.previous, skeleton.current);
        }
    }
    unmark(proxyMaterials_);
    unmark(decalMaterials_);
    const Registry& registry = world.registry();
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
        if (const auto* model = registry.get<Model>(entity); model != nullptr) {
            if (auto added = addModel(world, entity, *model, current, previous, assets); !added) {
                return std::unexpected(added.error());
            }
        }
        const auto* light = registry.get<Light>(entity);
        if (light == nullptr) {
            continue;
        }
        if (auto added = addLight(entity, *light, current, previous, assets, renderer); !added) {
            return std::unexpected(added.error());
        }
    }
    if (auto resolved = resolveEmitters(world, assets); !resolved) {
        return std::unexpected(resolved.error());
    }
    // Nothing below fails: history changes only for a frame that is returned.
    recycle(proxyMaterials_, freeProxies_);
    recycle(decalMaterials_, freeProxies_);
    std::erase_if(skeletons_, [](const auto& entry) { return !entry.second.seen; });
    for (auto& [key, skeleton] : skeletons_) {
        skeleton.returned = true;
    }
    std::ranges::sort(next_, {}, &Rendered::entity);
    std::swap(rendered_, next_);

    const renderer::CameraDesc camera = cameraOf(world.camera());
    const bool reset = revision_ != world.revision();
    revision_ = world.revision();
    // Particles follow simulation time, so they freeze while ticks pause. They are not world
    // state: a revision change (edit, commit, rollback) restarts them.
    const double time = (static_cast<double>(world.tickIndex()) + world.interpolationAlpha()) /
                        World::kTicksPerSecond;
    if (reset) {
        emitters_.clear();
    }
    const double step = reset || !particleTime_ ? 0.0 : time - *particleTime_;
    particleTime_ = time;
    addParticles(world, static_cast<float>(std::clamp(step, 0.0, kMaxParticleStep)));
    renderer::FrameDesc frame{
        .camera = camera,
        .previousCamera = previousCamera_.value_or(camera),
        .instances = instances_,
        .poses = poses_,
        .lights = lights_,
        .particles = particles_,
        .decals = decals_,
        .environment = environmentOf(world.environment()),
        .fog = fogOf(world.registry().resource<Fog>()),
        .resetHistory = reset,
        .frameIndex = frameIndex_++,
    };
    previousCamera_ = camera;
    return frame;
}

} // namespace kagami::runtime
