// SPDX-License-Identifier: Apache-2.0
#include "backends.hpp"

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

} // namespace kagami::platform::detail
