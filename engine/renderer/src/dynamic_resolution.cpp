// SPDX-License-Identifier: Apache-2.0
#include "dynamic_resolution.hpp"

#include "renderer_resources.hpp"

#include <algorithm>
#include <cmath>

namespace kagami::renderer {
namespace {

/// Dynamic resolution (§7.3): a frame reads the timings of the frame kFramesInFlight + 1 back.
/// The controller averages DynamicResolution::kSamples frames rendered at the current extent
/// before it decides, holds the frame time inside [kHysteresis, 1] × budget and aims at kAim ×
/// budget.
constexpr double kHysteresis = 0.9;
constexpr double kAim = 0.95;
constexpr double kProportional = 0.8;
constexpr double kIntegral = 0.2;
constexpr double kIntegralLimit = 1.0;
/// What gi_trace takes longer with blocks of half the side: four times the rays, at most.
constexpr double kFinerGiCost = 3.0;
/// The network runs at the same extent whatever its input, which is this many steps of scale wide.
/// Another takes a new network without a history: only where the frames of kNetworkWindows windows
/// agree.
constexpr float kNetworkStep = 1.0F / 16.0F;
constexpr std::uint32_t kNetworkWindows = 4;
constexpr float kMinScale = static_cast<float>(kLeastFitSteps) / kFitStepsPerUnit;

/// The widest input of the network for frames of `scale`.
[[nodiscard]] float networkStepOf(float scale, float nominal) {
    return std::min(std::ceil(scale / kNetworkStep) * kNetworkStep, nominal);
}

} // namespace

std::uint32_t internalSize(std::uint32_t native, float scale) {
    if (scale >= 1.0F) {
        return native;
    }
    const auto blocks = std::lround(static_cast<double>(native) * scale / 8.0);
    const std::uint32_t least = std::min((native + 23U) / 24U * 8U, native);
    return std::clamp(static_cast<std::uint32_t>(blocks) * 8U, least, native);
}

void decide(DynamicResolution& state, double ms, double giMs) {
    const double budget = state.budget;
    const float less = networkStepOf(state.scale, state.nominal);
    const float more = std::min(state.network + kNetworkStep, state.nominal);
    const double wider = static_cast<double>(more) / state.network;
    const bool grows = state.scale == state.network && ms * wider * wider <= kAim * budget;
    const float network = grows ? more : less;
    if (grows != state.growing) {
        state.networkWindows = 0;
        state.growing = grows;
    }
    state.networkWindows = network != state.network ? state.networkWindows + 1 : 0;
    if (state.networkWindows == kNetworkWindows) {
        state.network = network;
        state.networkWindows = 0;
    }
    // The GI rays go first when time is short and come last when there is time: a pixel gathers the
    // light of many blocks, but its detail comes from the internal extent alone.
    if (ms > budget && state.giBlock < kMostGiBlock) {
        state.giBlock *= 2;
        return;
    }
    if (state.scale == state.nominal && state.giBlock > state.finestGiBlock &&
        ms + (kFinerGiCost * giMs) <= kAim * budget) {
        state.giBlock /= 2;
        return;
    }
    if (ms <= budget && ms >= kHysteresis * budget) {
        state.integral = 0.0;
        return;
    }
    // The cost mostly follows the pixel count, scale squared: the error in log-scale units. What
    // does not scale makes a step fall short; the next window closes the rest.
    const double error = 0.5 * std::log(kAim * budget / ms);
    state.integral = std::clamp(state.integral + error, -kIntegralLimit, kIntegralLimit);
    const double step = (kProportional * error) + (kIntegral * state.integral);
    const float scale =
        std::clamp(static_cast<float>(state.scale * std::exp(step)), kMinScale, state.network);
    const platform::Extent n = state.native;
    if (internalSize(n.width, scale) != internalSize(n.width, state.scale) ||
        internalSize(n.height, scale) != internalSize(n.height, state.scale)) {
        state.integral = 0.0;
    }
    state.scale = scale;
}

} // namespace kagami::renderer
