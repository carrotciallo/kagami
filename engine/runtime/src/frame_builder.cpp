// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/color.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <algorithm>
#include <bit>

namespace kagami::runtime {
namespace {

constexpr Mat3d kRec2020ToRec709 = color::rgbToRgb(color::kRec2020, color::kRec709);
constexpr Mat3d kRec2020ToXyz = color::rgbToXyz(color::kRec2020);

/// Radiance a rect light's visible surface emits: intensity times the luminance-normalized color
/// (as the renderer normalizes light colors), expressed in the material's Rec.709 primaries.
[[nodiscard]] std::array<float, 3> proxyEmission(const Light& light) {
    const Vec3d c{light.color[0], light.color[1], light.color[2]};
    const auto& y = kRec2020ToXyz.m[1];
    const double luminance = (y[0] * c.x) + (y[1] * c.y) + (y[2] * c.z);
    const double scale = static_cast<double>(light.intensity) / luminance;
    const Vec3d rec709 = kRec2020ToRec709 * c;
    return {static_cast<float>(rec709.x * scale), static_cast<float>(rec709.y * scale),
            static_cast<float>(rec709.z * scale)};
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
    auto mesh = renderer.addMesh(renderer::MeshData{
        .vertices = panel.vertices, .indices = panel.indices, .name = "rect_light_proxy"});
    if (!mesh) {
        return std::unexpected(mesh.error());
    }
    return FrameBuilder(*mesh);
}

Result<renderer::MaterialId> FrameBuilder::proxyMaterial(const Light& light,
                                                         renderer::Renderer& renderer) {
    const std::array<float, 3> emission = proxyEmission(light);
    const std::array<std::uint32_t, 3> key{std::bit_cast<std::uint32_t>(emission[0]),
                                           std::bit_cast<std::uint32_t>(emission[1]),
                                           std::bit_cast<std::uint32_t>(emission[2])};
    if (const auto it = proxyMaterials_.find(key); it != proxyMaterials_.end()) {
        return it->second;
    }
    auto material = renderer.addMaterial(renderer::MaterialDesc{
        .baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
        .emissive = emission,
        .metallic = 0.0F,
        .specular = 0.0F,
    });
    if (material) {
        proxyMaterials_.emplace(key, *material);
    }
    return material;
}

renderer::Placement FrameBuilder::previousOf(EntityId id,
                                             const renderer::Placement& current) const {
    const auto it = std::ranges::lower_bound(rendered_, id, {},
                                             &std::pair<EntityId, renderer::Placement>::first);
    return it != rendered_.end() && it->first == id ? it->second : current;
}

Result<void> FrameBuilder::addLight(EntityId id, const Light& light,
                                    const renderer::Placement& current,
                                    const renderer::Placement& previous,
                                    renderer::Renderer& renderer) {
    lights_.push_back(renderer::LightDesc{.type = light.type,
                                          .placement = current,
                                          .intensity = light.intensity,
                                          .color = light.color,
                                          .innerConeAngle = light.innerCone,
                                          .outerConeAngle = light.outerCone,
                                          .size = light.size});
    if (light.type != renderer::LightType::Rect) {
        return {};
    }
    auto material = proxyMaterial(light, renderer);
    if (!material) {
        return std::unexpected(material.error());
    }
    const auto scaled = [&light](renderer::Placement p) {
        p.scale = Vec3{light.size[0], light.size[1], 1.0F};
        return p;
    };
    instances_.push_back(renderer::InstanceDesc{.mesh = panel_,
                                                .material = *material,
                                                .entity = id,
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
    for (const Entity& entity : world.state().entities) {
        const Transform current = world.renderTransform(entity);
        const Transform previous = previousOf(entity.id, current);
        next_.emplace_back(entity.id, current);
        if (entity.asset) {
            for (const AssetPart& part : assets.at(*entity.asset).parts) {
                instances_.push_back(renderer::InstanceDesc{.mesh = part.mesh,
                                                            .material = part.material,
                                                            .entity = entity.id,
                                                            .current = current,
                                                            .previous = previous});
            }
        }
        const std::optional<Light> light = entity.light;
        if (!light) {
            continue;
        }
        if (auto added = addLight(entity.id, *light, current, previous, renderer); !added) {
            return std::unexpected(added.error());
        }
    }
    std::swap(rendered_, next_);

    const renderer::CameraDesc camera = cameraOf(world.state().camera);
    const bool reset = revision_ != world.revision();
    revision_ = world.revision();
    renderer::FrameDesc frame{
        .camera = camera,
        .previousCamera = previousCamera_.value_or(camera),
        .instances = instances_,
        .lights = lights_,
        .environment = world.state().environment,
        .resetHistory = reset,
        .frameIndex = frameIndex_++,
    };
    previousCamera_ = camera;
    return frame;
}

} // namespace kagami::runtime
