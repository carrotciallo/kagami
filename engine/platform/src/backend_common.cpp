// SPDX-License-Identifier: Apache-2.0
#include "backends.hpp"

#include <algorithm>
#include <cmath>

namespace kagami::platform::detail {

Extent scaledExtent(std::uint32_t logicalWidth, std::uint32_t logicalHeight,
                    double scale) noexcept {
    // std::lround rounds half away from zero.
    return Extent{static_cast<std::uint32_t>(std::lround(logicalWidth * scale)),
                  static_cast<std::uint32_t>(std::lround(logicalHeight * scale))};
}

std::uint64_t plausibleTimestamp(std::uint64_t candidateNs, std::uint64_t nowNs) noexcept {
    constexpr std::uint64_t kWindowNs = 1'000'000'000ULL;
    const std::uint64_t distance = candidateNs > nowNs ? candidateNs - nowNs : nowNs - candidateNs;
    return distance <= kWindowNs ? candidateNs : nowNs;
}

std::uint8_t ClickCounter::press(MouseButton button, std::uint64_t timeNs, double x, double y,
                                 Limits limits) {
    // An earlier time wraps around to a long one.
    const bool again = count_ > 0 && button == button_ && timeNs - timeNs_ <= limits.intervalNs &&
                       std::abs(x - x_) <= limits.distance && std::abs(y - y_) <= limits.distance;
    count_ = again ? static_cast<std::uint8_t>(std::min(count_ + 1, 255)) : std::uint8_t{1};
    button_ = button;
    timeNs_ = timeNs;
    x_ = x;
    y_ = y;
    return count_;
}

} // namespace kagami::platform::detail
