// SPDX-License-Identifier: Apache-2.0
#pragma once

// Environment map cooking (docs/data_model.md §4): an equirectangular Radiance .hdr becomes a
// BC6H texture and the table that light sampling draws directions from.

#include <kagami/core/error.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/runtime/ktx2.hpp>

#include <cstddef>
#include <span>

namespace kagami::cooker {

struct EnvironmentMap {
    runtime::Ktx2Image image;
    runtime::CookedEnvironment environment; ///< `image` is left null: the caller names it.
};

/// `encoded` is a Radiance .hdr twice as wide as high. `jobs` may be null (serial); the output is
/// identical either way.
[[nodiscard]] Result<EnvironmentMap> cookEnvironment(std::span<const std::byte> encoded,
                                                     JobSystem* jobs);

} // namespace kagami::cooker
