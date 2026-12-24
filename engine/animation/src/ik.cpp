// SPDX-License-Identifier: Apache-2.0
#include <kagami/animation/ik.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace kagami::animation {
namespace {

/// Shorter vectors have no direction, in meters.
constexpr float kTiny = 1e-6F;
/// A chain whose middle joint is nearer to the line between its ends than this part of its length
/// bends more and more to its pole.
constexpr float kStraight = 0.02F;

/// A rotation: takes the orthonormal axes `from` to `to`.
struct Turn {
    std::array<Vec3, 3> from;
    std::array<Vec3, 3> to;
    [[nodiscard]] Vec3 operator()(const Vec3& v) const noexcept {
        return (to[0] * dot(from[0], v)) + (to[1] * dot(from[1], v)) + (to[2] * dot(from[2], v));
    }
};

/// The rotation that takes the unit vectors `x0` to `x1` and `y0` to `y1`; each y is
/// perpendicular to its x.
[[nodiscard]] Turn turnOf(const Vec3& x0, const Vec3& y0, const Vec3& x1, const Vec3& y1) noexcept {
    return {.from = {x0, y0, cross(x0, y0)}, .to = {x1, y1, cross(x1, y1)}};
}

/// The direction of `v` perpendicular to the unit vector `axis`; any when `v` has none.
[[nodiscard]] Vec3 across(const Vec3& v, const Vec3& axis) noexcept {
    const Vec3 part = v - (axis * dot(v, axis));
    if (length(part) > kTiny) {
        return normalize(part);
    }
    const Vec3 other = std::abs(axis.x) < 0.7F ? Vec3{1.0F, 0.0F, 0.0F} : Vec3{0.0F, 1.0F, 0.0F};
    return normalize(cross(axis, other));
}

/// The shortest rotation from one unit vector to another.
[[nodiscard]] Turn shortest(const Vec3& from, const Vec3& to) noexcept {
    const Vec3 hinge = across(cross(from, to), from);
    // Parallel to rounding, `hinge` is any perpendicular of `from`, and one of `to` as well.
    return turnOf(from, hinge, to, across(hinge, to));
}

[[nodiscard]] gpu::Float3x4 moved(const gpu::Float3x4& m, const Turn& turn, const Vec3& pivot,
                                  const Vec3& to) {
    const auto& r = m.rows;
    const Vec3 x = turn({r[0].x, r[1].x, r[2].x});
    const Vec3 y = turn({r[0].y, r[1].y, r[2].y});
    const Vec3 z = turn({r[0].z, r[1].z, r[2].z});
    const Vec3 o = turn(originOf(m) - pivot) + to;
    gpu::Float3x4 out{};
    out.rows[0] = {.x = x.x, .y = y.x, .z = z.x, .w = o.x};
    out.rows[1] = {.x = x.y, .y = y.y, .z = z.y, .w = o.y};
    out.rows[2] = {.x = x.z, .y = y.z, .z = z.z, .w = o.z};
    return out;
}

/// Turns `joint` and all below it about its origin, which goes to `to`.
void move(const JointTree& tree, std::size_t joint, const Turn& turn, const Vec3& to) {
    const Vec3 pivot = originOf(tree.joints[joint]);
    const auto below = [&tree, joint](std::size_t i) {
        return i < tree.joints.size() && tree.parents[i] >= static_cast<std::int16_t>(joint);
    };
    for (std::size_t i = joint; i == joint || below(i); ++i) {
        tree.joints[i] = moved(tree.joints[i], turn, pivot, to);
    }
}

constexpr std::array<Vec3, 3> kAxes{Vec3{1.0F, 0.0F, 0.0F}, Vec3{0.0F, 1.0F, 0.0F},
                                    Vec3{0.0F, 0.0F, 1.0F}};

/// reach() with the whole weight; returns how it turned the last joint.
Turn reachFully(const JointTree& tree, const IkChain& chain, const Vec3& target) {
    const auto [upper, lower, last] = chain.joints;
    const Vec3 a = originOf(tree.joints[upper]);
    const Vec3 b = originOf(tree.joints[lower]);
    const Vec3 c = originOf(tree.joints[last]);
    const Vec3 to = target - a;
    const float first = length(b - a);
    const float second = length(c - b);
    // A clip may scale a bone to nothing, and a target on the shoulder has no direction.
    if (std::min({first, second, length(c - a), length(to)}) < kTiny) {
        return {.from = kAxes, .to = kAxes};
    }
    const Vec3 line = normalize(c - a);
    const Vec3 bend = (b - a) - (line * dot(b - a, line));
    const float straight = std::max(0.0F, (kStraight * (first + second)) - length(bend));
    const Vec3 side = across(bend + (across(chain.pole, line) * straight), line);

    // The triangle that the bones make with the new line, bent to the same side of it.
    const Vec3 goalLine = normalize(to);
    const Vec3 goalSide = across(shortest(line, goalLine)(side), goalLine);
    const float distance =
        std::clamp(length(to), std::max(std::abs(first - second), kTiny), first + second);
    const float along =
        ((first * first) - (second * second) + (distance * distance)) / (2.0F * distance);
    const float height = std::sqrt(std::max(0.0F, (first * first) - (along * along)));
    const Vec3 middle = a + (goalLine * along) + (goalSide * height);
    const Vec3 end = a + (goalLine * distance);

    // The bones keep their side to the plane of the triangle, so they do not twist.
    const Vec3 hinge = cross(line, side);
    const Vec3 goalHinge = cross(goalLine, goalSide);
    const Vec3 oldUpper = normalize(b - a);
    const Vec3 newUpper = normalize(middle - a);
    const Turn upperTurn =
        turnOf(oldUpper, across(hinge, oldUpper), newUpper, across(goalHinge, newUpper));
    move(tree, upper, upperTurn, a);
    const Vec3 elbow = originOf(tree.joints[lower]);
    const Vec3 oldLower = normalize(originOf(tree.joints[last]) - elbow);
    const Vec3 newLower = normalize(end - elbow);
    const Turn lowerTurn =
        turnOf(oldLower, across(goalHinge, oldLower), newLower, across(goalHinge, newLower));
    move(tree, lower, lowerTurn, elbow);
    Turn whole{.from = kAxes, .to = {}};
    std::ranges::transform(kAxes, whole.to.begin(),
                           [&](const Vec3& axis) { return lowerTurn(upperTurn(axis)); });
    return whole;
}

} // namespace

Vec3 originOf(const gpu::Float3x4& joint) noexcept {
    return {joint.rows[0].w, joint.rows[1].w, joint.rows[2].w};
}

void reach(const JointTree& tree, const IkChain& chain, const Vec3& target, float weight) {
    const Vec3 from = originOf(tree.joints[chain.joints[2]]);
    static_cast<void>(reachFully(tree, chain, from + ((target - from) * weight)));
}

void plantFeet(const JointTree& tree, const IkRig& rig, std::span<const Foothold> footholds,
               float weight) {
    if (footholds.empty()) {
        return;
    }
    constexpr Vec3 kUp{0.0F, 1.0F, 0.0F};
    std::vector<Vec3> ankles;
    float drop = 0.0F;
    for (const Foothold& hold : footholds) {
        const IkChain& leg = rig.chains[hold.chain];
        const Vec3 from = originOf(tree.joints[leg.joints[2]]);
        const float height = leg.foot.value_or(0.0F);
        const Vec3 to = hold.ground + (hold.normal * height) + (kUp * (from.y - height));
        ankles.push_back(from + ((to - from) * weight));
        drop = std::min(drop, ankles.back().y - from.y);
    }
    move(tree, rig.hips, {.from = kAxes, .to = kAxes},
         originOf(tree.joints[rig.hips]) + (kUp * drop));
    for (std::size_t i = 0; i < ankles.size(); ++i) {
        const IkChain& leg = rig.chains[footholds[i].chain];
        const Turn bent = reachFully(tree, leg, ankles[i]);
        // The foot takes the direction that the clip gave it, turned with the ground.
        const Vec3 normal = normalize(kUp + ((footholds[i].normal - kUp) * weight));
        const Turn tilt = shortest(kUp, normal);
        Turn turn{.from = bent.to, .to = {}};
        std::ranges::transform(kAxes, turn.to.begin(), tilt);
        const std::uint16_t foot = leg.joints[2];
        move(tree, foot, turn, originOf(tree.joints[foot]));
    }
}

} // namespace kagami::animation
