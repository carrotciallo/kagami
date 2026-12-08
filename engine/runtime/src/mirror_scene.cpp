// SPDX-License-Identifier: Apache-2.0
#include <kagami/runtime/mirror_scene.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace kagami::runtime {
namespace {

constexpr RoomDesc kRoom{};
constexpr float kPlinthHeight = 0.8F;
constexpr Vec3 kForward{0.0F, 0.0F, -1.0F}; // Lights emit along local -Z.
constexpr Vec3 kDown{0.0F, -1.0F, 0.0F};

struct ModelSlot {
    std::string_view file;
    float height; ///< Target height in meters (sample models use arbitrary units).
    Vec3 base;    ///< Floor-relative position of the model's base center.
    bool onPlinth;
    float spinRate; ///< rad/s about +Y; 0 for static.
};

constexpr std::array<ModelSlot, 4> kModels{{
    {"WaterBottle", 0.35F, {-1.8F, 0.0F, -1.5F}, true, 0.0F},
    {"Avocado", 0.2F, {1.8F, 0.0F, -1.5F}, true, 0.0F},
    {"BoomBox", 0.4F, {1.6F, 0.0F, 1.0F}, true, 0.6F},
    {"Lantern", 1.4F, {-2.2F, 0.0F, 1.5F}, false, 0.0F},
}};

[[nodiscard]] Vec3d at(const Vec3d& origin, const Vec3& offset) {
    return origin + Vec3d{offset.x, offset.y, offset.z};
}

} // namespace

Quat rotationBetween(const Vec3& from, const Vec3& to) {
    const float d = dot(from, to);
    if (d < -0.9999F) { // Opposite: half turn about any perpendicular axis.
        const Vec3 axis = std::abs(from.x) < 0.9F ? cross(from, Vec3{1.0F, 0.0F, 0.0F})
                                                  : cross(from, Vec3{0.0F, 1.0F, 0.0F});
        return quatFromAxisAngle(normalize(axis), kPi);
    }
    const Vec3 c = cross(from, to);
    return normalize(Quat{c.x, c.y, c.z, 1.0F + d});
}

Result<Registry> loadMirrorScene(renderer::Renderer& renderer, AssetLibrary& assets,
                                 const MirrorSceneDesc& desc) {
    Registry scene;
    const auto spawn = [&scene](std::string_view name, const Transform& transform) {
        const Entity entity = scene.create(componentMask<Name, Transform>());
        std::ranges::copy(name.substr(0, sizeof(Name::value) - 1),
                          scene.get<Name>(entity)->value.begin());
        *scene.get<Transform>(entity) = transform;
        return entity;
    };
    const auto model = [&assets](std::uint32_t index) {
        return Model{.asset = assetGuid(assets.at(index).name)};
    };

    auto room = assets.addMesh(renderer, "room", makeRoom(kRoom),
                               renderer::MaterialDesc{.baseColorFactor = {0.8F, 0.78F, 0.74F, 1.0F},
                                                      .metallic = 0.0F,
                                                      .roughness = 0.9F});
    if (!room) {
        return std::unexpected(room.error());
    }
    scene.set(spawn("room", {.position = desc.origin}), model(*room));

    MeshBuffers plinthMesh;
    appendBox(plinthMesh, {-0.25F, 0.0F, -0.25F}, {0.25F, kPlinthHeight, 0.25F});
    auto plinth = assets.addMesh(
        renderer, "plinth", plinthMesh,
        renderer::MaterialDesc{
            .baseColorFactor = {0.3F, 0.3F, 0.32F, 1.0F}, .metallic = 0.0F, .roughness = 0.6F});
    if (!plinth) {
        return std::unexpected(plinth.error());
    }

    for (const ModelSlot& slot : kModels) {
        auto loaded = assets.loadGltf(renderer, std::string(desc.modelDirectory) + "/" +
                                                    std::string(slot.file) + ".glb");
        if (!loaded) {
            return std::unexpected(loaded.error());
        }
        const Asset& asset = assets.at(*loaded);
        const float scale = slot.height / (asset.boundsMax.y - asset.boundsMin.y);
        const float baseY = slot.onPlinth ? kPlinthHeight : 0.0F;
        if (slot.onPlinth) {
            scene.set(
                spawn(std::string(slot.file) + "_plinth", {.position = at(desc.origin, slot.base)}),
                model(*plinth));
        }
        // Center the bounds over the base point.
        const Vec3 center{(asset.boundsMin.x + asset.boundsMax.x) * 0.5F, asset.boundsMin.y,
                          (asset.boundsMin.z + asset.boundsMax.z) * 0.5F};
        const Vec3 offset = slot.base + Vec3{0.0F, baseY, 0.0F} - (center * scale);
        const Entity entity =
            spawn(slot.file, {.position = at(desc.origin, offset), .scale = {scale, scale, scale}});
        scene.set(entity, model(*loaded));
        if (slot.spinRate != 0.0F) {
            scene.set(entity, Spin{.radiansPerSecond = slot.spinRate});
        }
    }

    // Sun through the -Z window, a ceiling spot and a ceiling panel, one of each kind.
    const Vec3 sunDirection = normalize(Vec3{0.25F, -0.5F, 1.0F});
    scene.set(spawn("sun", {.position = at(desc.origin, {0.0F, 5.0F, -10.0F}),
                            .rotation = rotationBetween(kForward, sunDirection)}),
              Light{.kind = LightKind::Directional,
                    .intensity = 20000.0F,
                    .color = {1.0F, 0.95F, 0.88F}});
    scene.set(
        spawn("spot", {.position = at(desc.origin, {1.6F, 2.9F, 1.0F}),
                       .rotation = rotationBetween(kForward, kDown)}),
        Light{.kind = LightKind::Spot, .intensity = 400.0F, .innerCone = 0.35F, .outerCone = 0.6F});
    scene.set(spawn("panel", {.position = at(desc.origin, {-1.2F, kRoom.interior.y - 0.01F, 0.5F}),
                              .rotation = rotationBetween(kForward, kDown)}),
              Light{.kind = LightKind::Rect, .intensity = 1500.0F, .size = {1.0F, 0.4F}});

    // Overcast sky, seen through the window.
    scene.resource<Environment>() = Environment{.radiance = {1500.0F, 1700.0F, 2100.0F}};
    scene.resource<Camera>() = Camera{.position = at(desc.origin, {0.0F, 1.6F, 3.6F}),
                                      .rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.12F),
                                      .verticalFov = 1.0F,
                                      .ev100 = 7.0F};
    return scene;
}

} // namespace kagami::runtime
