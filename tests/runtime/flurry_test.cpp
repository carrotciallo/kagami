// SPDX-License-Identifier: Apache-2.0
// The copies of a Flurry (docs/rendering.md §9.6): pure functions of the simulation time.
#include "flurry.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace kagami::test {
namespace {

using runtime::Flurry;
using runtime::FlurryCopy;
using runtime::Transform;

[[nodiscard]] std::vector<FlurryCopy> at(const Flurry& flurry, const Transform& box, double time,
                                         double previousTime) {
    std::vector<FlurryCopy> out;
    runtime::placeFlurry(flurry, box, time, previousTime, out);
    return out;
}

[[nodiscard]] double apart(const Vec3d& a, const Vec3d& b) {
    return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z);
}

[[nodiscard]] bool same(const renderer::Placement& a, const renderer::Placement& b) {
    return apart(a.position, b.position) == 0.0 && a.rotation.x == b.rotation.x &&
           a.rotation.y == b.rotation.y && a.rotation.z == b.rotation.z &&
           a.rotation.w == b.rotation.w && a.scale.x == b.scale.x;
}

const Transform kBox{.position = {100.0, 2.0, -50.0},
                     .rotation = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.7F),
                     .scale = {4.0F, 3.0F, 2.0F}};

TEST_CASE("the copies of a Flurry stay in its box and move no faster than it says") {
    const Flurry flurry{.count = 200, .velocity = {0.5F, -0.8F, 0.1F}, .sway = 0.1F};
    constexpr double kStep = 1.0 / 60.0;
    // 1.25 times the velocity, and the sway along three axes at up to 2 pi / period.
    const double speed = (1.25 * std::hypot(0.5, 0.8, 0.1)) + (1.25 * 0.1 * 2.0 * kPi / 3.0 * 1.4);
    std::vector<FlurryCopy> before = at(flurry, kBox, 0.0, 0.0);
    REQUIRE(before.size() == 200);
    std::size_t wrapped = 0;
    double farthest = 0.0;
    double fastest = 0.0;
    float largest = 0.0F;
    for (int i = 1; i <= 600; ++i) {
        const std::vector<FlurryCopy> now = at(flurry, kBox, i * kStep, (i - 1) * kStep);
        for (std::size_t c = 0; c < now.size(); ++c) {
            const Vec3d& p = now[c].current.position;
            const Vec3 inside =
                rotate(conjugate(kBox.rotation), toCameraRelative(p, kBox.position));
            farthest =
                std::max({farthest, std::abs(double{inside.x}) - 2.0,
                          std::abs(double{inside.y}) - 1.5, std::abs(double{inside.z}) - 1.0});
            fastest = std::max(fastest, apart(p, now[c].previous.position) / kStep);
            // A copy that came in on the other side was not at its last place before.
            const bool jumped = apart(before[c].current.position, now[c].previous.position) > 0.01;
            wrapped += jumped ? 1 : 0;
            if (jumped) { // It does so unseen.
                largest = std::max(largest, now[c].current.scale.x);
            }
        }
        before = now;
    }
    CHECK(farthest <= 0.15); // The sway leads out of it.
    CHECK(fastest <= speed);
    CHECK(wrapped > 400); // Ten seconds are three to four falls.
    CHECK(largest <= 0.2F);
}

TEST_CASE("the copies of a Flurry follow from the time and their number alone") {
    const Flurry flurry{.count = 20, .scaleMin = 0.5F, .scaleMax = 2.0F, .seed = 7};
    const std::vector<FlurryCopy> few = at(flurry, kBox, 1234.5, 1234.4);
    Flurry more = flurry;
    more.count = 50;
    const std::vector<FlurryCopy> many = at(more, kBox, 1234.5, 1234.4);
    REQUIRE(few.size() == 20);
    REQUIRE(many.size() == 50);
    for (std::size_t i = 0; i < few.size(); ++i) {
        CHECK(same(few[i].current, many[i].current));
        CHECK(same(few[i].previous, many[i].previous));
        CHECK(few[i].current.scale.x <= 2.0F);
    }
    Flurry other = flurry;
    other.seed = 8;
    CHECK_FALSE(same(at(other, kBox, 1234.5, 1234.4).front().current, few.front().current));
    // While time stands still, so do they.
    CHECK(same(at(flurry, kBox, 3.0, 3.0).front().current,
               at(flurry, kBox, 3.0, 3.0).front().previous));
}

} // namespace
} // namespace kagami::test
