// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "cooker.hpp"

namespace kagami::cooker {

[[nodiscard]] Result<CookRecord> cookStress7b(const CookOptions& options, const Source& source,
                                              CookStats& stats);

} // namespace kagami::cooker
