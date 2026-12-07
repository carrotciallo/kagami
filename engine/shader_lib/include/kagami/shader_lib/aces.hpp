// SPDX-License-Identifier: Apache-2.0
#pragma once

// Parameters of the ACES 2.0 Output Transform (Charter §11.2), mirrored by
// kagami/shader_lib/aces.slang. The renderer derives them on the CPU from the ASWF aces-core
// reference (init_ODTParams); the DRT pass evaluates outputTransform_fwd per pixel.
//
// Matrix conventions: the CTL-derived matrices keep the reference's row-vector convention
// (Slang: mul(rgb, m)); workingToAp0 is a column-vector matrix like the rest of the engine
// (Slang: mul(m, rgb)).

#include <kagami/shader_lib/types.hpp>

#include <array>
#include <cstddef>
#include <cstdint>

namespace kagami::gpu {

/// Hue tables: 360 uniform entries plus one wrap-around entry at each end.
inline constexpr std::uint32_t kAcesTableSize = 362;

struct AcesParams {
    Float3x3 workingToAp0; ///< Linear Rec.2020 (D65) -> AP0, Bradford-adapted (column vector).
    Float3x3 ap0ToAp1;
    Float3x3 ap1ToAp0;
    Float3x3 inputRgbToCam16; ///< JMh model of the AP0 input.
    Float3x3 inputConeToAab;
    Float3x3 limitAabToCone; ///< JMh model of the limiting (display) primaries, inverse direction.
    Float3x3 limitCam16ToRgb;
    float inputFLn;
    float inputCz;
    float inputInvCz;
    float inputAWJ;
    float inputInvAWJ;
    float limitInvCz;
    float peakLuminance; ///< cd/m².
    float tsNr;
    float tsG;
    float tsT1;
    float tsS2;
    float tsM2;
    float forwardLimit;
    float limitJMax;
    float modelGammaInv;
    float sat;
    float satThr;
    float compr;
    float chromaCompressScale;
    float midJ;
    float focusDist;
    float lowerHullGammaInv;
    std::int32_t hueSearchLower;
    std::int32_t hueSearchUpper;
    std::array<float, kAcesTableSize> reachM;
    std::array<Float3, kAcesTableSize> cusps; ///< (J, M, hue) of the display gamut cusp.
    std::array<float, kAcesTableSize> upperHullGamma;
};

static_assert(kIsGpuPod<AcesParams> && alignof(AcesParams) == 4);
static_assert(offsetof(AcesParams, inputFLn) == 252 && offsetof(AcesParams, hueSearchLower) == 340);
static_assert(offsetof(AcesParams, reachM) == 348 && offsetof(AcesParams, cusps) == 1796);
static_assert(offsetof(AcesParams, upperHullGamma) == 6140 && sizeof(AcesParams) == 7588);

} // namespace kagami::gpu
