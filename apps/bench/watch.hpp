// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "run.hpp"

namespace kagami::bench {

/// Plays the tests in a window, one after the other, beside the counters of the frame.
[[nodiscard]] Result<void> watch(const Options& options, const Plan& plan);

} // namespace kagami::bench
