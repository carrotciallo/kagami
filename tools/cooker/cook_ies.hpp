// SPDX-License-Identifier: Apache-2.0
#pragma once

// IES profile cooking (docs/rendering.md §3.5): IESNA LM-63 type C photometry, resampled to
// kLightProfileWidth x kLightProfileHeight R16F values of candela / peak.

#include <kagami/core/error.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <cstddef>
#include <span>

namespace kagami::cooker {

/// Parses an LM-63 file (TILT=NONE, type C, every horizontal-symmetry mode) and resamples it.
/// Malformed files (truncated, negative or non-finite values, unordered angle tables,
/// unsupported angle ranges) are errors.
[[nodiscard]] Result<runtime::CookedLightProfile> cookIes(std::span<const std::byte> bytes);

} // namespace kagami::cooker
