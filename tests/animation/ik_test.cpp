// SPDX-License-Identifier: Apache-2.0
// Inverse kinematics (docs/gameplay.md §6.3, gate P-ik): bones that reach a target, and feet that
// stand on uneven ground.

#include <kagami/animation/ik.hpp>
#include <kagami/core/random.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace {

using namespace kagami;
using animation::Foothold;
using animation::IkRig;
using animation::originOf;

constexpr float kSole = 0.08F;

/// Hips with two legs: thigh, shin, foot and toe. The knees are bent forward, to -Z.
struct Body {
    std::vector<gpu::Float3x4> joints;
    std::vector<std::int16_t> parents{-1, 0, 1, 2, 3, 0, 5, 6, 7};
    IkRig rig{.hips = 0,
              .chains = {{.name = "legL", .joints = {1, 2, 3}, .pole = {0, 0, -1}, .foot = kSole},
                         {.name = "legR", .joints = {5, 6, 7}, .pole = {0, 0, -1}, .foot = kSole}}};

    explicit Body(float knee = 0.05F) {
        const auto add = [this](float x, float y, float z) {
            joints.push_back({.rows = {gpu::Float4{1, 0, 0, x}, gpu::Float4{0, 1, 0, y},
                                       gpu::Float4{0, 0, 1, z}}});
        };
        add(0.0F, 1.0F, 0.0F);
        for (const float side : {-0.12F, 0.12F}) {
            add(side, 0.95F, 0.0F);
            add(side, 0.52F, -knee);
            add(side, kSole, 0.0F);
            add(side, 0.02F, -0.15F);
        }
    }

    [[nodiscard]] animation::JointTree tree() { return {.joints = joints, .parents = parents}; }
    [[nodiscard]] Vec3 at(std::size_t joint) const { return originOf(joints[joint]); }
    [[nodiscard]] float bone(std::size_t a, std::size_t b) const { return length(at(a) - at(b)); }
};

/// The greatest distance between the same axes and origins of two bodies.
[[nodiscard]] float distance(const Body& a, const Body& b) {
    float most = 0.0F;
    for (std::size_t i = 0; i < a.joints.size(); ++i) {
        for (std::size_t r = 0; r < 3; ++r) {
            const gpu::Float4& p = a.joints[i].rows.at(r);
            const gpu::Float4& q = b.joints[i].rows.at(r);
            most = std::max({most, std::abs(p.x - q.x), std::abs(p.y - q.y), std::abs(p.z - q.z),
                             std::abs(p.w - q.w)});
        }
    }
    return most;
}

[[nodiscard]] Vec3 axisY(const gpu::Float3x4& m) {
    return {m.rows[0].y, m.rows[1].y, m.rows[2].y};
}

} // namespace

TEST_CASE("P-ik: the end of a chain reaches every target in range, and its bones keep their form") {
    Pcg32 random(11, 1);
    for (int i = 0; i < 500; ++i) {
        const Body before(i % 2 == 0 ? 0.05F : 0.3F);
        Body body = before;
        const float reach = body.bone(1, 2) + body.bone(2, 3);
        const float near = std::abs(body.bone(1, 2) - body.bone(2, 3));
        const auto next = [&random] { return (random.nextFloat01() * 2.0F) - 1.0F; };
        const float x = next();
        const float y = next();
        const Vec3 direction = normalize(Vec3{x, y, next() + 1e-3F});
        const Vec3 target =
            body.at(1) + (direction * std::lerp(near + 0.001F, reach, random.nextFloat01()));
        CAPTURE(target.x);
        CAPTURE(target.y);
        CAPTURE(target.z);
        animation::reach(body.tree(), body.rig.chains[0], target, 1.0F);
        CHECK(length(body.at(3) - target) < 1e-3F);
        CHECK(length(body.at(1) - before.at(1)) < 1e-6F);
        for (const auto& [a, b] : {std::array{1, 2}, std::array{2, 3}, std::array{3, 4}}) {
            const auto from = static_cast<std::size_t>(a);
            const auto to = static_cast<std::size_t>(b);
            CHECK(body.bone(from, to) == doctest::Approx(before.bone(from, to)).epsilon(1e-4));
        }
        CHECK(length(axisY(body.joints[4])) == doctest::Approx(1.0).epsilon(1e-4));
        CHECK(body.at(8) == before.at(8)); // The other leg stays.
    }
}

TEST_CASE("a chain moves with its weight and stays where its target already is") {
    const Body before;
    Body body = before;
    const Vec3 far = before.at(3) + Vec3{0.1F, 0.2F, -0.1F};
    animation::reach(body.tree(), body.rig.chains[0], far, 0.0F);
    CHECK(distance(body, before) < 1e-5F);
    animation::reach(body.tree(), body.rig.chains[0], before.at(3), 1.0F);
    CHECK(distance(body, before) < 1e-5F);
    animation::reach(body.tree(), body.rig.chains[0], far, 0.5F);
    CHECK(length(body.at(3) - before.at(3) - Vec3{0.05F, 0.1F, -0.05F}) < 1e-3F);
}

TEST_CASE("a target out of reach stretches the chain, and a straight one bends to its pole") {
    Body body;
    const float reach = body.bone(1, 2) + body.bone(2, 3);
    animation::reach(body.tree(), body.rig.chains[0], body.at(1) + Vec3{0.0F, 0.0F, -9.0F}, 1.0F);
    CHECK(length(body.at(3) - body.at(1) - Vec3{0.0F, 0.0F, -reach}) < 1e-3F);

    Body straight(0.0F);
    animation::reach(straight.tree(), straight.rig.chains[0],
                     straight.at(3) + Vec3{0.0F, 0.2F, 0.0F}, 1.0F);
    CHECK(length(straight.at(3) - Vec3{-0.12F, kSole + 0.2F, 0.0F}) < 1e-3F);
    CHECK(straight.at(2).z < -0.1F);
    CHECK(std::abs(straight.at(2).x + 0.12F) < 1e-4F);
    // A bend of a hair's breadth to the other side does not turn the knee around.
    Body hair(-1e-4F);
    animation::reach(hair.tree(), hair.rig.chains[0], hair.at(3) + Vec3{0.0F, 0.2F, 0.0F}, 1.0F);
    CHECK(length(hair.at(2) - straight.at(2)) < 0.01F);
}

TEST_CASE("P-ik: feet stand on a slope with their soles, and the hips follow the lower one") {
    const float angle = 20.0F * kPi / 180.0F;
    // Rises to +X, through the origin.
    const Vec3 normal{-std::sin(angle), std::cos(angle), 0.0F};
    const auto under = [&](const Vec3& foot) {
        return Vec3{foot.x, foot.x * std::tan(angle), foot.z};
    };
    const Body before;
    const std::array holds{Foothold{.chain = 0, .ground = under(before.at(3)), .normal = normal},
                           Foothold{.chain = 1, .ground = under(before.at(7)), .normal = normal}};
    Body body = before;
    animation::plantFeet(body.tree(), body.rig, holds, 1.0F);
    for (const std::size_t foot : {std::size_t{3}, std::size_t{7}}) {
        CAPTURE(foot);
        const Vec3 up = axisY(body.joints[foot]);
        const Vec3 sole = body.at(foot) - (up * kSole);
        CHECK(std::abs(dot(sole, normal)) < 5e-3F);
        CHECK(length(sole - under(before.at(foot))) < 5e-3F);
        CHECK(length(up - normal) < 1e-4F);
        CHECK(body.bone(foot, foot + 1) == doctest::Approx(before.bone(foot, foot + 1)));
    }
    CHECK(body.at(0).y < before.at(0).y - 0.03F);
    CHECK(body.at(0).x == before.at(0).x);

    // Flat ground at the height of the model changes nothing, and neither does the weight 0.
    Body flat = before;
    const std::array level{
        Foothold{.chain = 0, .ground = {-0.12F, 0.0F, 0.0F}, .normal = {0, 1, 0}},
        Foothold{.chain = 1, .ground = {0.12F, 0.0F, 0.0F}, .normal = {0, 1, 0}}};
    animation::plantFeet(flat.tree(), flat.rig, level, 1.0F);
    CHECK(distance(flat, before) < 1e-5F);
    animation::plantFeet(flat.tree(), flat.rig, holds, 0.0F);
    CHECK(distance(flat, before) < 1e-5F);

    // A foot that the clip lifts stays lifted over a step.
    Body lifted = before;
    animation::reach(lifted.tree(), lifted.rig.chains[0], before.at(3) + Vec3{0.0F, 0.1F, 0.0F},
                     1.0F);
    const std::array step{
        Foothold{.chain = 0, .ground = {-0.12F, 0.15F, 0.0F}, .normal = {0, 1, 0}}, level[1]};
    animation::plantFeet(lifted.tree(), lifted.rig, step, 1.0F);
    CHECK(lifted.at(3).y == doctest::Approx(kSole + 0.1F + 0.15F).epsilon(1e-3));
    CHECK(lifted.at(0).y == before.at(0).y);
}
