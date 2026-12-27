// SPDX-License-Identifier: Apache-2.0
#include "flurry.hpp"

#include <kagami/core/random.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <numbers>

namespace kagami::runtime {
namespace {

constexpr double kTurn = 2.0 * std::numbers::pi;
/// Copies fall and turn at 1 -+ this of the rates of their Flurry, so that no two keep step.
constexpr double kSpread = 0.25;
/// Share of the box, from each side they cross, over which copies grow to their full size.
constexpr double kGrowth = 0.05;
/// A copy is never flat: its size starts here.
constexpr float kLeastGrowth = 0.01F;

/// What stays the same of a copy.
struct Traits {
    std::array<double, 3> start{}; ///< In the unit box.
    double pace = 1.0;             ///< Of its fall and its turns.
    std::array<double, 3> phase{}; ///< Of its sway, in turns.
    Quat pose;
    Vec3 axis;
    float scale = 1.0F;
};

[[nodiscard]] Vec3 anyDirection(Pcg32& random) {
    const float z = (2.0F * random.nextFloat01()) - 1.0F;
    const float angle = 2.0F * kPi * random.nextFloat01();
    const float r = std::sqrt(std::max(0.0F, 1.0F - (z * z)));
    return {r * std::cos(angle), z, r * std::sin(angle)};
}

[[nodiscard]] Traits traitsOf(const Flurry& flurry, std::uint32_t index) {
    Pcg32 random(flurry.seed, index); // A stream of its own: `count` changes no other copy.
    Traits t;
    for (double& start : t.start) {
        start = random.nextDouble01();
    }
    t.pace = 1.0 + (kSpread * ((2.0 * random.nextDouble01()) - 1.0));
    for (double& phase : t.phase) {
        phase = random.nextDouble01();
    }
    t.pose = quatFromAxisAngle(anyDirection(random), 2.0F * kPi * random.nextFloat01());
    t.axis = anyDirection(random);
    t.scale = std::lerp(flurry.scaleMin, flurry.scaleMax, random.nextFloat01());
    return t;
}

} // namespace

void placeFlurry(const Flurry& flurry, const Transform& box, double time, double previousTime,
                 std::vector<FlurryCopy>& out) {
    const Vec3 wind = rotate(conjugate(box.rotation), flurry.velocity);
    const std::array<double, 3> size{box.scale.x, box.scale.y, box.scale.z};
    const std::array<double, 3> velocity{wind.x / size[0], wind.y / size[1], wind.z / size[2]};
    for (std::uint32_t i = 0; i < flurry.count; ++i) {
        const Traits t = traitsOf(flurry, i);
        std::array<double, 3> cell{}; // Boxes crossed at `time`; those before count as in the same.
        double growth = 1.0;
        for (std::size_t a = 0; a < 3; ++a) {
            const double at = t.start.at(a) + (velocity.at(a) * t.pace * time);
            cell.at(a) = std::floor(at);
            if (velocity.at(a) != 0.0) {
                const double inside = at - cell.at(a);
                growth *= std::min(1.0, std::min(inside, 1.0 - inside) / kGrowth);
            }
        }
        const float scale = t.scale * std::max(static_cast<float>(growth), kLeastGrowth);
        const auto place = [&](double when) {
            std::array<float, 3> local{};
            for (std::size_t a = 0; a < 3; ++a) {
                const double at = t.start.at(a) + (velocity.at(a) * t.pace * when) - cell.at(a);
                local.at(a) = static_cast<float>((at - 0.5) * size.at(a));
            }
            const auto wave = [&](std::size_t axis, double rate) {
                const double turns = (when * rate * t.pace / flurry.swayPeriod) + t.phase.at(axis);
                return flurry.sway * static_cast<float>(std::sin(kTurn * turns));
            };
            const Vec3 offset = rotate(box.rotation, {local[0], local[1], local[2]}) +
                                Vec3{wave(0, 1.0), 0.25F * wave(1, 2.0), wave(2, 0.8)};
            // Whole turns drop out before the angle loses its precision as a float.
            const double turns = when * t.pace * flurry.spin / kTurn;
            const auto angle = static_cast<float>(kTurn * (turns - std::floor(turns)));
            return renderer::Placement{
                .position = {box.position.x + offset.x, box.position.y + offset.y,
                             box.position.z + offset.z},
                .rotation = normalize(quatFromAxisAngle(t.axis, angle) * t.pose),
                .scale = {scale, scale, scale}};
        };
        out.push_back({.current = place(time), .previous = place(previousTime)});
    }
}

Result<void> FrameBuilder::addFlurries(const World& world, double time, AssetLibrary& assets,
                                       renderer::Renderer& renderer) {
    const bool continues = continuous_ || revision_ == world.revision();
    const double previousTime = continues ? particleTime_.value_or(time) : time;
    const Registry& registry = world.registry();
    std::vector<FlurryCopy> copies;
    for (const Entity entity : registry.entities()) {
        const auto* flurry = registry.get<Flurry>(entity);
        if (flurry == nullptr || flurry->asset.isNull() ||
            registry.get<Transform>(entity) == nullptr) {
            continue;
        }
        const auto index = assets.load(renderer, flurry->asset);
        if (!index) {
            return makeError(index.error().code,
                             std::format("entity {}: {}", entity.packed(), index.error().message));
        }
        const Asset& asset = assets.at(*index);
        if (asset.animation != nullptr) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("entity {}: a Flurry needs a model without a skeleton",
                                         entity.packed()));
        }
        copies.clear();
        placeFlurry(*flurry, world.renderTransform(entity), time, previousTime, copies);
        for (const FlurryCopy& copy : copies) {
            for (const AssetPart& part : asset.parts) {
                instances_.push_back(renderer::InstanceDesc{.mesh = part.mesh,
                                                            .material = part.material,
                                                            .entity = entity.index(),
                                                            .current = copy.current,
                                                            .previous = copy.previous,
                                                            .pose = renderer::kNoPose});
            }
        }
    }
    return {};
}

} // namespace kagami::runtime
