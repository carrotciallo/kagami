// SPDX-License-Identifier: Apache-2.0
#pragma once

// ACES 2.0 Output Transform parameter derivation (CPU side of the DRT pass).

#include <kagami/core/color.hpp>
#include <kagami/shader_lib/aces.hpp>

namespace kagami::renderer::detail {

/// init_ODTParams of the aces-core reference for a display of `peakLuminance` cd/m² whose gamut
/// is limited to `limitingPrimaries` (D65 white), plus the working-space input matrix, the
/// conversions into `encodingPrimaries` and the AgX look constants (docs/rendering.md §10.3).
[[nodiscard]] gpu::AcesParams makeAcesParams(double peakLuminance,
                                             const color::RgbColorSpace& limitingPrimaries,
                                             const color::RgbColorSpace& encodingPrimaries);

} // namespace kagami::renderer::detail
