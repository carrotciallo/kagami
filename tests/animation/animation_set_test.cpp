// SPDX-License-Identifier: Apache-2.0
// Pose evaluation (docs/animation.md §2, gate G-pose): sampling, wrapping and clamping, and poses
// that depend on nothing but their inputs.

#include <kagami/animation/animation_set.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/core/random.hpp>

#include <doctest/doctest.h>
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
#include <cstdint>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace kagami;
using ozz::animation::offline::RawAnimation;
using ozz::animation::offline::RawSkeleton;

constexpr int kJoints = 9; // Two full SoA groups and a partial one.
constexpr float kDuration = 4.0F;

template <typename T>
std::vector<std::byte> archiveOf(const T& object) {
    ozz::io::MemoryStream stream;
    ozz::io::OArchive archive(&stream);
    archive << object;
    std::vector<std::byte> bytes(stream.Size());
    stream.Seek(0, ozz::io::Stream::kSet);
    REQUIRE(stream.Read(bytes.data(), bytes.size()) == bytes.size());
    return bytes;
}

/// A chain of joints, each 1 m above its parent.
RawSkeleton chain() {
    RawSkeleton raw;
    for (int i = kJoints - 1; i >= 0; --i) {
        RawSkeleton::Joint joint;
        joint.name = "joint" + std::to_string(i);
        joint.transform = ozz::math::Transform::identity();
        joint.transform.translation.y = i > 0 ? 1.0F : 0.0F;
        joint.children = std::move(raw.roots);
        raw.roots.clear();
        raw.roots.push_back(std::move(joint));
    }
    return raw;
}

/// Random keys for every joint. Only multiples of powers of two, so that the clip is the same on
/// every compiler.
RawAnimation randomClip(std::uint64_t seed) {
    Pcg32 random(seed, 1U);
    const auto next = [&random] {
        return (static_cast<float>(random.nextU32() >> 24U) / 128.0F) - 1.0F;
    };
    RawAnimation raw;
    raw.duration = kDuration;
    raw.tracks.resize(kJoints);
    for (RawAnimation::JointTrack& track : raw.tracks) {
        for (int k = 0; k <= 16; ++k) {
            const float time = static_cast<float>(k) / 4.0F;
            const float x = next();
            const float y = next();
            const float z = next();
            track.rotations.push_back({time, {x, y, z, 2.0F}});
            track.translations.push_back({time, {y, 1.0F, x}});
            track.scales.push_back({time, {1.0F, 1.0F + (z / 4.0F), 1.0F}});
        }
    }
    return raw;
}

/// Moves joint 0 along x at 1 m/s.
RawAnimation slide() {
    RawAnimation raw;
    raw.duration = kDuration;
    raw.tracks.resize(kJoints);
    for (std::size_t i = 1; i < raw.tracks.size(); ++i) {
        raw.tracks[i].translations.push_back({0.0F, {0.0F, 1.0F, 0.0F}});
    }
    raw.tracks[0].translations.push_back({0.0F, {0.0F, 0.0F, 0.0F}});
    raw.tracks[0].translations.push_back({kDuration, {kDuration, 0.0F, 0.0F}});
    return raw;
}

animation::AnimationSource testSource() {
    ozz::animation::offline::AnimationBuilder builder;
    builder.iframe_interval = 1.0F;
    const auto skeleton = ozz::animation::offline::SkeletonBuilder()(chain());
    const auto random = builder(randomClip(7));
    const auto sliding = builder(slide());
    REQUIRE(skeleton);
    REQUIRE(random);
    REQUIRE(sliding);
    gpu::Float3x4 inverseBind{};
    inverseBind.rows = {gpu::Float4{1, 0, 0, 0}, gpu::Float4{0, 1, 0, -8}, gpu::Float4{0, 0, 1, 0}};
    return {.skeleton = archiveOf(*skeleton),
            .skins = {{.joints = {8}, .inverseBind = {inverseBind}}},
            .clips = {{.name = "random", .stream = archiveOf(*random)},
                      {.name = "slide", .stream = archiveOf(*sliding)}}};
}

animation::AnimationSet testSet() {
    auto set = animation::AnimationSet::load(animation::writeAnimationSet(testSource()));
    REQUIRE(set.has_value());
    return std::move(*set);
}

std::vector<std::byte> bytesOf(const animation::Pose& pose) {
    const auto bytes = std::as_bytes(pose.joints());
    return {bytes.begin(), bytes.end()};
}

float rootX(const animation::Pose& pose) {
    return pose.joints()[0].rows[0].w;
}

} // namespace

TEST_CASE("a set reports its clips, and a pose follows the clock") {
    const animation::AnimationSet set = testSet();
    CHECK(set.jointCount() == kJoints);
    REQUIRE(set.clipCount() == 2);
    CHECK(set.clipName(0) == "random");
    CHECK(set.clipDuration(1) == kDuration);
    CHECK_FALSE(set.findClip("walk").has_value());
    const std::uint32_t slide = set.findClip("slide").value_or(~0U);
    REQUIRE(slide == 1);

    animation::Pose pose;
    CHECK(pose.joints().empty());
    struct Case {
        double seconds;
        bool loop;
        float x;
    };
    for (const Case& c : {Case{1.0, false, 1.0F}, Case{5.0, false, 4.0F}, Case{-1.0, false, 0.0F},
                          Case{1.0, true, 1.0F}, Case{4.0, true, 0.0F}, Case{4001.0, true, 1.0F},
                          Case{-1.0, true, 3.0F}}) {
        CAPTURE(c.seconds);
        CAPTURE(c.loop);
        set.evaluate(slide, c.seconds, c.loop, pose);
        CHECK(rootX(pose) == doctest::Approx(c.x).epsilon(1e-3));
        // The chain follows its root, up to the 15-bit quaternions of its eight rotations.
        CHECK(std::abs(pose.joints()[8].rows[0].w - c.x) < 2e-3F);
        CHECK(pose.joints()[8].rows[1].w == doctest::Approx(8.0F));
    }

    // The inverse bind matrix undoes the rest pose.
    std::array<gpu::Float3x4, 1> palette{};
    set.rest(pose);
    set.skinMatrices(0, pose, palette);
    CHECK(palette[0].rows[0].x == doctest::Approx(1.0F));
    CHECK(palette[0].rows[1].w == doctest::Approx(0.0F));
}

TEST_CASE("a pose does not depend on what was evaluated before") {
    const animation::AnimationSet set = testSet();
    const animation::AnimationSet other = testSet();
    Pcg32 random(11U, 5U);
    animation::Pose reused;
    for (int i = 0; i < 200; ++i) {
        const double seconds = random.nextDouble01() * 20.0;
        CAPTURE(seconds);
        animation::Pose fresh;
        set.evaluate(0, seconds, true, fresh);
        (i % 3 == 0 ? other : set).evaluate(1, seconds, true, reused);
        // Forward from the last sample, backward, and after another clip or set.
        set.evaluate(0, seconds, true, reused);
        REQUIRE(bytesOf(reused) == bytesOf(fresh));
    }
}

TEST_CASE("poses are the same bits on every compiler and machine") {
    const animation::AnimationSet set = testSet();
    animation::Pose pose;
    std::vector<std::byte> all;
    for (int i = 0; i < 256; ++i) {
        set.evaluate(0, static_cast<double>(i) / 60.0, true, pose);
        const std::vector<std::byte> bytes = bytesOf(pose);
        all.insert(all.end(), bytes.begin(), bytes.end());
    }
    // Changes only with the sampling code: a new value invalidates recorded replays.
    CHECK(toHex(hash128(all)) == "c86996d23d3f10c449d2e6bcb46ea59b");
}

TEST_CASE("damaged sets are rejected") {
    const animation::AnimationSource source = testSource();
    const std::vector<std::byte> bytes = animation::writeAnimationSet(source);
    REQUIRE(animation::AnimationSet::load(bytes).has_value());

    std::vector<std::byte> version = bytes;
    version[4] = std::byte{0xff};
    CHECK_FALSE(animation::AnimationSet::load(version).has_value());
    CHECK_FALSE(
        animation::AnimationSet::load(std::span(bytes).first(bytes.size() - 1)).has_value());
    std::vector<std::byte> longer = bytes;
    longer.push_back(std::byte{0});
    CHECK_FALSE(animation::AnimationSet::load(longer).has_value());

    animation::AnimationSource joint = source;
    joint.skins[0].joints[0] = kJoints;
    CHECK_FALSE(animation::AnimationSet::load(animation::writeAnimationSet(joint)).has_value());
    animation::AnimationSource swapped = source;
    swapped.clips[0].stream = source.skeleton;
    CHECK_FALSE(animation::AnimationSet::load(animation::writeAnimationSet(swapped)).has_value());
    animation::AnimationSource empty = source;
    empty.skeleton.clear();
    CHECK_FALSE(animation::AnimationSet::load(animation::writeAnimationSet(empty)).has_value());
}
