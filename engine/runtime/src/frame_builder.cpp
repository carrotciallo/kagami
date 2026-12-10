// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/assert.hpp>
#include <kagami/core/color.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <algorithm>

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

[[nodiscard]] renderer::CameraDesc cameraOf(const Camera& camera) {
    return renderer::CameraDesc{.position = camera.position,
                                .rotation = camera.rotation,
                                .verticalFov = camera.verticalFov,
                                .ev100 = camera.ev100};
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
        proxyMaterials_.emplace(key, ProxyMaterial{.id = *material, .emission = emission});
    }
    return material;
}

renderer::Placement FrameBuilder::previousOf(std::uint64_t key,
                                             const renderer::Placement& current) const {
    const auto it = std::ranges::lower_bound(rendered_, key, {},
                                             &std::pair<std::uint64_t, renderer::Placement>::first);
    return it != rendered_.end() && it->first == key ? it->second : current;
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
                                          .sun = light.kind == LightKind::Sun});
    if (light.kind != LightKind::Rect) {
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

Result<renderer::FrameDesc> FrameBuilder::build(const World& world, const AssetLibrary& assets,
                                                renderer::Renderer& renderer) {
    instances_.clear();
    lights_.clear();
    next_.clear();
    const Registry& registry = world.registry();
    for (const Entity entity : registry.entities()) {
        if (registry.get<Transform>(entity) == nullptr) {
            continue;
        }
        const renderer::Placement current = placementOf(world.renderTransform(entity));
        const renderer::Placement previous = previousOf(entity.packed(), current);
        next_.emplace_back(entity.packed(), current);
        if (const auto* model = registry.get<Model>(entity); model != nullptr) {
            const std::optional<std::uint32_t> asset = assets.find(model->asset);
            if (!asset) {
                return makeError(ErrorCode::NotFound,
                                 "entity references an unknown asset " + toString(model->asset));
            }
            for (const AssetPart& part : assets.at(*asset).parts) {
                instances_.push_back(renderer::InstanceDesc{.mesh = part.mesh,
                                                            .material = part.material,
                                                            .entity = entity.index(),
                                                            .current = current,
                                                            .previous = previous});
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
    std::ranges::sort(next_, {}, &std::pair<std::uint64_t, renderer::Placement>::first);
    std::swap(rendered_, next_);

    const renderer::CameraDesc camera = cameraOf(world.camera());
    const bool reset = revision_ != world.revision();
    revision_ = world.revision();
    renderer::FrameDesc frame{
        .camera = camera,
        .previousCamera = previousCamera_.value_or(camera),
        .instances = instances_,
        .lights = lights_,
        .environment = environmentOf(world.environment()),
        .resetHistory = reset,
        .frameIndex = frameIndex_++,
    };
    previousCamera_ = camera;
    return frame;
}

} // namespace kagami::runtime
