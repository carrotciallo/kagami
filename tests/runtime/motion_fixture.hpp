// SPDX-License-Identifier: Apache-2.0
#pragma once

// An animated model and an animation graph of a cook output, made without the cooker.

#include "cook_output.hpp"

#include <kagami/animation/animation_set.hpp>
#include <kagami/core/assert.hpp>
#include <kagami/runtime/motion_graph.hpp>
#include <kagami/runtime/timeline.hpp>

#include <ozz/animation/offline/animation_builder.h>
#include <ozz/animation/offline/raw_animation.h>
#include <ozz/animation/offline/raw_skeleton.h>
#include <ozz/animation/offline/skeleton_builder.h>
#include <ozz/animation/runtime/animation.h>
#include <ozz/animation/runtime/skeleton.h>
#include <ozz/base/io/archive.h>
#include <ozz/base/io/stream.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace kagami::test {

/// Two joints: a hip and a leg that the clips turn about X. "idle" (2 s) holds it, "walk" (1 s,
/// 1.4 m forward) and "run" (0.5 s, 2 m) swing it and have a "step" at a quarter and three
/// quarters, "hit" (0.5 s) holds it at 1.2 rad with an "impact" at 0.1 s and "turn" (1 s) turns the
/// model by a quarter to its left.
inline constexpr Guid kWalker{.high = 7, .low = 1};
/// States: Move (blends idle, walk and run along "speed" at 0, 1.4 and 4), Hit (once) and Turn.
/// "angry" above 0.5 leads from Move to Hit in 0.1 s, whose end leads back in 0.2 s; "angry" below
/// -0.5 leads from anywhere to Turn in 0.3 s, and above it back in 0.3 s.
inline constexpr Guid kLocomotion{.high = 7, .low = 2};
/// A sequence of 2 s: the camera "still" moves by 4 m along X and zooms, and after 1 s the view
/// blends to the camera "follower".
inline constexpr Guid kReel{.high = 7, .low = 4};

namespace detail {

template <typename T>
[[nodiscard]] std::vector<std::byte> archiveOf(const T& object) {
    ozz::io::MemoryStream stream;
    ozz::io::OArchive archive(&stream);
    archive << object;
    std::vector<std::byte> bytes(stream.Size());
    stream.Seek(0, ozz::io::Stream::kSet);
    KAGAMI_ASSERT(stream.Read(bytes.data(), bytes.size()) == bytes.size(), "fixture clip is cut");
    return bytes;
}

/// `angles` are those of the leg, evenly spaced over the clip.
[[nodiscard]] inline animation::AnimationSource::Clip
clipOf(std::string name, float duration, const std::vector<float>& angles,
       std::vector<animation::ClipEvent> events, std::vector<animation::GroundMotion> root) {
    ozz::animation::offline::RawAnimation raw;
    raw.duration = duration;
    raw.tracks.resize(2);
    raw.tracks[0].translations.push_back({0.0F, {0.0F, 1.0F, 0.0F}});
    for (std::size_t i = 0; i < angles.size(); ++i) {
        const float at = angles.size() > 1 ? duration * static_cast<float>(i) /
                                                 static_cast<float>(angles.size() - 1)
                                           : 0.0F;
        const float half = 0.5F * angles[i];
        raw.tracks[1].rotations.push_back({at, {std::sin(half), 0.0F, 0.0F, std::cos(half)}});
    }
    const auto built = ozz::animation::offline::AnimationBuilder()(raw);
    KAGAMI_ASSERT(built != nullptr, "fixture clip does not build");
    return {.name = std::move(name),
            .stream = archiveOf(*built),
            .events = std::move(events),
            .root = std::move(root)};
}

[[nodiscard]] inline std::vector<std::byte> walkerClips() {
    ozz::animation::offline::RawSkeleton raw;
    raw.roots.resize(1);
    raw.roots[0].name = "hip";
    raw.roots[0].transform = ozz::math::Transform::identity();
    raw.roots[0].transform.translation.y = 1.0F;
    raw.roots[0].children.resize(1);
    raw.roots[0].children[0].name = "leg";
    raw.roots[0].children[0].transform = ozz::math::Transform::identity();
    const auto skeleton = ozz::animation::offline::SkeletonBuilder()(raw);
    KAGAMI_ASSERT(skeleton != nullptr, "fixture skeleton does not build");
    const std::vector<float> swing{0.0F, 0.5F, 0.0F, -0.5F, 0.0F};
    return animation::writeAnimationSet(
        {.skeleton = archiveOf(*skeleton),
         .skins = {},
         .clips = {
             clipOf("idle", 2.0F, {0.1F}, {}, {}),
             clipOf("walk", 1.0F, swing, {{0.25F, "step"}, {0.75F, "step"}}, {{}, {.z = -1.4}}),
             clipOf("run", 0.5F, swing, {{0.125F, "step"}, {0.375F, "step"}}, {{}, {.z = -2.0}}),
             clipOf("hit", 0.5F, {1.2F}, {{0.1F, "impact"}}, {}),
             clipOf("turn", 1.0F, {-0.3F}, {}, {{}, {.yaw = 1.5707963267948966}})}});
}

} // namespace detail

[[nodiscard]] inline runtime::Timeline reel() {
    return {.duration = 2.0F,
            .shots = {{.camera = "still"}, {.time = 1.0F, .camera = "follower", .blend = 0.5F}},
            .tracks = {{.entity = "still",
                        .placements = {{.position = Vec3d{-2.0, 3.0, 9.0},
                                        .ease = runtime::Timeline::Ease::Smooth},
                                       {.time = 2.0F, .position = Vec3d{2.0, 3.0, 9.0}}},
                        .lenses = {{.verticalFov = 1.0F}, {.time = 2.0F, .verticalFov = 0.5F}}}}};
}

[[nodiscard]] inline runtime::MotionGraph locomotion() {
    using Test = runtime::MotionGraph::Test;
    return {
        .parameters = {"speed", "angry"},
        .states = {{.name = "Move",
                    .clips = {{"idle", 0.0F}, {"walk", 1.4F}, {"run", 4.0F}},
                    .parameter = 0},
                   {.name = "Hit", .clips = {{"hit", 0.0F}}, .loop = false},
                   {.name = "Turn", .clips = {{"turn", 0.0F}}}},
        .transitions = {{.from = 0, .to = 1, .seconds = 0.1F, .when = {{Test::Above, 1, 0.5F}}},
                        {.from = 1, .to = 0, .seconds = 0.2F, .when = {{.test = Test::Ended}}},
                        {.to = 2, .seconds = 0.3F, .when = {{Test::Below, 1, -0.5F}}},
                        {.from = 2, .to = 0, .seconds = 0.3F, .when = {{Test::Above, 1, -0.5F}}}}};
}

/// Adds kWalker, whose model file only the simulation can use, and kLocomotion.
inline void addMotion(CookOutput& output) {
    using runtime::cooked::AssetType;
    constexpr Guid kClips{.high = 7, .low = 3};
    output.add(kWalker, AssetType::Model, {}, std::array{kClips});
    output.add(kClips, AssetType::Animation, detail::walkerClips());
    output.add(kLocomotion, AssetType::MotionGraph, runtime::writeMotionGraph(locomotion()));
    output.add(kReel, AssetType::Sequence, runtime::writeTimeline(reel()));
}

} // namespace kagami::test
