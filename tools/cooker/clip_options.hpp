// SPDX-License-Identifier: Apache-2.0
#pragma once

// What the meta of a model says about its clips for gameplay (docs/gameplay.md §6.1).

#include <kagami/animation/animation_set.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/json.hpp>

#include <string>
#include <vector>

namespace kagami::cooker {

struct ClipOptions {
    std::string clip;
    std::vector<animation::ClipEvent> events; ///< By time.
    std::string rootJoint;                    ///< Empty for none.
};

/// `clips` of a meta, or none when it is null.
[[nodiscard]] Result<std::vector<ClipOptions>> parseClipOptions(yyjson_val const* clips);

} // namespace kagami::cooker
