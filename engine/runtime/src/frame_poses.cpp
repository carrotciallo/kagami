// SPDX-License-Identifier: Apache-2.0
// The poses of a frame (docs/animation.md §5): clips and animation graphs, then feet and limbs
// (docs/gameplay.md §6.3).
#include "animate.hpp"

#include <kagami/core/log.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace kagami::runtime {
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

/// A point of the world in the space of the model at `placement`.
[[nodiscard]] Vec3 toModel(const renderer::Placement& placement, const Vec3d& point) {
    const Vec3 v =
        rotate(conjugate(placement.rotation), toCameraRelative(point, placement.position));
    const Vec3& s = placement.scale;
    return {v.x / s.x, v.y / s.y, v.z / s.z};
}

[[nodiscard]] Vec3d toWorld(const renderer::Placement& placement, const Vec3& point) {
    const Vec3& s = placement.scale;
    const Vec3 v = rotate(placement.rotation, Vec3{point.x * s.x, point.y * s.y, point.z * s.z});
    return placement.position + Vec3d{v.x, v.y, v.z};
}

[[nodiscard]] Vec3 normalToModel(const renderer::Placement& placement, const Vec3& normal) {
    const Vec3 v = rotate(conjugate(placement.rotation), normal);
    const Vec3& s = placement.scale;
    return normalize(Vec3{v.x * s.x, v.y * s.y, v.z * s.z});
}

/// The ground within `reach` above or below `point` that carries a foot of `entity`.
[[nodiscard]] std::optional<physics::QueryHit> groundAt(const World& world, Entity entity,
                                                        Vec3d point, double reach) {
    constexpr float kSteepest = 0.5F; // 60 degrees.
    const Registry& registry = world.registry();
    const auto* character = registry.get<Character>(entity);
    const std::array ignore{entity.packed()};
    std::array<physics::QueryHit, 8> hits;
    point.y += reach;
    const auto count = world.physicsWorld().castRayAll(
        point, {0.0F, -1.0F, 0.0F}, 2.0 * reach,
        {.groups = character != nullptr ? character->collidesWith : physics::kAllGroups,
         .characters = false,
         .ignore = ignore},
        hits);
    for (const physics::QueryHit& hit :
         std::span(hits).first(std::min<std::size_t>(count.value_or(0), hits.size()))) {
        const auto* body = registry.get<RigidBody>(entityFromPacked(hit.user));
        // A loose body gives way, and a ray that starts inside one has found no surface.
        if (body == nullptr || body->motion == MotionType::Dynamic || hit.distance == 0.0) {
            continue;
        }
        return hit.normal.y >= kSteepest ? std::optional(hit) : std::nullopt;
    }
    return std::nullopt;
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

void FrameBuilder::moveFeet(const World& world, Entity entity, const renderer::Placement& placement,
                            const animation::AnimationSet& set) {
    const auto* feet = world.registry().get<FootIk>(entity);
    if (feet == nullptr || feet->weight == 0.0F) {
        return;
    }
    if (const auto state = world.characterState(entity);
        state && state->ground != physics::GroundState::OnGround &&
        state->ground != physics::GroundState::OnSteepGround) {
        return; // Feet hang in the air.
    }
    const animation::IkRig& rig = set.ik();
    const animation::JointTree tree = set.treeOf(pose_);
    footholds_.clear();
    for (std::uint32_t i = 0; i < rig.chains.size(); ++i) {
        if (!rig.chains[i].foot) {
            continue;
        }
        const Vec3 ankle = animation::originOf(tree.joints[rig.chains[i].joints[2]]);
        const auto ground = groundAt(world, entity, toWorld(placement, {ankle.x, 0.0F, ankle.z}),
                                     static_cast<double>(feet->reach));
        if (ground) {
            footholds_.push_back({.chain = i,
                                  .ground = toModel(placement, ground->position),
                                  .normal = normalToModel(placement, ground->normal)});
        }
    }
    animation::plantFeet(tree, rig, footholds_, feet->weight);
}

std::optional<std::string_view> FrameBuilder::moveLimbs(Entity entity,
                                                        const renderer::Placement& placement,
                                                        const animation::AnimationSet& set) {
    std::optional<std::string_view> unknown;
    for (const LimbTarget& limb : limbTargets_) {
        if (limb.target.model != entity) {
            continue;
        }
        const std::string_view name = limb.target.chain.data();
        const auto& chains = set.ik().chains;
        const auto chain = std::ranges::find(chains, name, &animation::IkChain::name);
        if (chain == chains.end()) {
            unknown = name;
            continue;
        }
        animation::reach(set.treeOf(pose_), *chain, toModel(placement, limb.position),
                         limb.target.weight);
    }
    return unknown;
}

std::uint32_t FrameBuilder::addPoses(const World& world, Entity entity,
                                     const renderer::Placement& placement, const Asset& asset) {
    const animation::AnimationSet& set = *asset.animation;
    Skeleton& skeleton = skeletons_[entity.packed()];
    skeleton.seen = true;
    if (const auto unknown = evaluatePose(world, entity, set);
        unknown && skeleton.unknownClip != *unknown) {
        // A script may name any clip, so this must not stop the frame.
        logWarn("model {} has no clip \"{}\"", asset.name, *unknown);
        skeleton.unknownClip = *unknown;
    }
    moveFeet(world, entity, placement, set);
    if (const auto unknown = moveLimbs(entity, placement, set);
        unknown && skeleton.unknownChain != *unknown) {
        logWarn("model {} has no IK chain \"{}\"", asset.name, *unknown);
        skeleton.unknownChain = *unknown;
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

} // namespace kagami::runtime
