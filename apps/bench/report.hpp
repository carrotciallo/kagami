// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "run.hpp"

namespace kagami::bench {

struct Score {
    double performance = 0.0; ///< 100 times the mean frame rate of all frames.
    double picture = 0.0;     ///< 0 to 100: how close the regions come to their limits, on average.
    std::uint32_t checks = 0;
    std::uint32_t passed = 0;
};
[[nodiscard]] Score scoreOf(const Results& results);

/// Writes results.json, index.html and their pictures to Options::out, and the table to the log.
[[nodiscard]] Result<void> writeReport(const Options& options, const Plan& plan,
                                       const Results& results);

} // namespace kagami::bench
