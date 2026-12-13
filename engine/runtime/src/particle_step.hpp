// SPDX-License-Identifier: Apache-2.0
#pragma once

// One render-side particle step (FrameBuilder): ages, moves and retires live particles, then
// spawns the births due in the step that are still alive at its end.

#include <kagami/core/math.hpp>
#include <kagami/runtime/components.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace kagami::runtime {

/// `state` has `particles` (position, velocity, age, rotation), a Pcg32 `random` and a double
/// `carry` (the fraction of the next birth accrued). Work is bounded by the emitter's budget,
/// ceil(rate * lifetime), and every live particle ends with age in [0, lifetime).
template <typename State>
void stepEmitter(const ParticleEmitter& emitter, const Transform& at, float dt, State& state) {
    std::erase_if(state.particles, [&](auto& p) {
        p.age += dt;
        return p.age >= emitter.lifetime;
    });
    const Vec3& a = emitter.acceleration;
    for (auto& p : state.particles) {
        p.velocity = {p.velocity.x + (a.x * dt), p.velocity.y + (a.y * dt),
                      p.velocity.z + (a.z * dt)};
        p.position = {p.position.x + double{p.velocity.x * dt},
                      p.position.y + double{p.velocity.y * dt},
                      p.position.z + double{p.velocity.z * dt}};
    }
    state.carry += double{emitter.rate} * dt;
    const double due = std::floor(state.carry);
    state.carry -= due;
    if (due == 0.0) {
        return;
    }
    // Births spread evenly over the step; those older than the lifetime died within it. The
    // expected survivors round stochastically, so a short-lived emitter still shows its mean.
    const float window = std::min(dt, emitter.lifetime);
    double alive = due;
    if (window < dt) {
        const double expected = due * double{window} / double{dt};
        alive = std::floor(expected);
        alive += state.random.nextDouble01() < expected - alive ? 1.0 : 0.0;
    }
    const auto budget = static_cast<std::size_t>(std::ceil(emitter.rate * emitter.lifetime));
    const std::size_t room = budget - std::min(budget, state.particles.size());
    const auto births = static_cast<std::size_t>(std::min(alive, static_cast<double>(room)));
    const float oldest = std::nextafter(emitter.lifetime, 0.0F);
    const float cosCone = std::cos(emitter.coneAngle);
    for (std::size_t i = 0; i < births; ++i) {
        // Uniform over the cone's solid angle around local +Y; born within the window.
        const float cosTheta = 1.0F - (state.random.nextFloat01() * (1.0F - cosCone));
        const float sinTheta = std::sqrt(std::max(0.0F, 1.0F - (cosTheta * cosTheta)));
        const float phi = 2.0F * kPi * state.random.nextFloat01();
        const Vec3 d =
            rotate(at.rotation, {sinTheta * std::cos(phi), cosTheta, sinTheta * std::sin(phi)});
        const Vec3 v{d.x * emitter.speed, d.y * emitter.speed, d.z * emitter.speed};
        const float age = std::min(state.random.nextFloat01() * window, oldest);
        state.particles.push_back(
            {.position = {at.position.x + double{v.x * age}, at.position.y + double{v.y * age},
                          at.position.z + double{v.z * age}},
             .velocity = v,
             .age = age,
             .rotation = 2.0F * kPi * state.random.nextFloat01()});
    }
}

} // namespace kagami::runtime
