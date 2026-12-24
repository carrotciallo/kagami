// SPDX-License-Identifier: Apache-2.0
#include "root_motion.hpp"

#include <kagami/core/math.hpp>

#include <ozz/animation/offline/raw_animation_utils.h>
#include <ozz/base/maths/transform.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <utility>

namespace kagami::cooker {
namespace {

using ozz::animation::offline::RawAnimation;

constexpr float kRootKeysPerSecond = 60.0F;

[[nodiscard]] Vec3 vec(const ozz::math::Float3& v) {
    return {v.x, v.y, v.z};
}

[[nodiscard]] Quat quat(const ozz::math::Quaternion& q) {
    return {q.x, q.y, q.z, q.w};
}

[[nodiscard]] bool constant(const RawAnimation::JointTrack& track) {
    const auto still = [](const auto& keys, auto&& convert) {
        return std::ranges::all_of(
            keys, [&](const auto& key) { return convert(key.value) == convert(keys[0].value); });
    };
    return still(track.translations, vec) && still(track.scales, vec) &&
           still(track.rotations, quat);
}

/// A turn, a scale along all axes, then a move.
struct Frame {
    Vec3 translation;
    Quat rotation;
    float scale = 1.0F;
};

/// The space of a joint whose ancestors are `tracks`.
[[nodiscard]] Result<Frame> frameOf(std::span<RawAnimation::JointTrack* const> tracks) {
    Frame frame;
    for (const RawAnimation::JointTrack* track : tracks) {
        const ozz::math::Float3 scale = track->scales[0].value;
        if (!constant(*track) || !(scale.x > 0.0F) ||
            std::abs((scale.y / scale.x) - 1.0F) > 1e-3F ||
            std::abs((scale.z / scale.x) - 1.0F) > 1e-3F) {
            return makeError(ErrorCode::Unsupported,
                             "the joints above the one with the root motion must stand still and "
                             "scale all axes alike");
        }
        frame.translation =
            frame.translation +
            (rotate(frame.rotation, vec(track->translations[0].value)) * frame.scale);
        frame.rotation = normalize(frame.rotation * quat(track->rotations[0].value));
        frame.scale *= scale.x;
    }
    return frame;
}

} // namespace

Result<std::vector<animation::GroundMotion>>
extractRootMotion(std::span<RawAnimation::JointTrack* const> tracks, float duration) {
    const auto frame = frameOf(tracks.first(tracks.size() - 1));
    if (!frame) {
        return std::unexpected(frame.error());
    }
    const Quat toFrame = conjugate(frame->rotation);
    RawAnimation::JointTrack& track = *tracks.back();
    const auto steps = static_cast<std::size_t>(
        std::max(1.0F, std::ceil((duration * kRootKeysPerSecond) - 1e-3F)));
    RawAnimation::JointTrack still{.scales = track.scales};
    std::vector<animation::GroundMotion> out;
    Vec3 origin;
    Quat start;
    for (std::size_t i = 0; i <= steps; ++i) {
        const float time =
            i == steps ? duration : duration * static_cast<float>(i) / static_cast<float>(steps);
        ozz::math::Transform local{};
        if (!ozz::animation::offline::SampleTrack(track, time, &local)) {
            return makeError(ErrorCode::InvalidArgument, "ozz cannot sample the root joint");
        }
        const Vec3 position =
            frame->translation + (rotate(frame->rotation, vec(local.translation)) * frame->scale);
        const Quat rotation = normalize(frame->rotation * quat(local.rotation));
        if (i == 0) {
            origin = position;
            start = rotation;
        }
        const Quat turned = rotation * conjugate(start);
        double yaw = 2.0 * std::atan2(static_cast<double>(turned.y), static_cast<double>(turned.w));
        if (!out.empty()) { // The turn nearest to the last one.
            constexpr double kTurn = 2.0 * std::numbers::pi;
            yaw += kTurn * std::round((out.back().yaw - yaw) / kTurn);
        }
        // The motion takes the start of the joint to where it is now.
        const animation::GroundMotion moved =
            animation::then({.yaw = yaw}, {.x = -static_cast<double>(origin.x),
                                           .z = -static_cast<double>(origin.z)});
        const animation::GroundMotion motion{.x = static_cast<double>(position.x) + moved.x,
                                             .z = static_cast<double>(position.z) + moved.z,
                                             .yaw = yaw};
        const Quat back = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, static_cast<float>(-yaw));
        const Vec3 kept = Vec3{origin.x, position.y, origin.z} - frame->translation;
        const Vec3 translation = rotate(toFrame, kept) * (1.0F / frame->scale);
        const Quat q = normalize(toFrame * (back * rotation));
        still.translations.push_back(
            {.time = time, .value = {translation.x, translation.y, translation.z}});
        still.rotations.push_back({.time = time, .value = {q.x, q.y, q.z, q.w}});
        out.push_back(motion);
    }
    track = std::move(still);
    return out;
}

} // namespace kagami::cooker
