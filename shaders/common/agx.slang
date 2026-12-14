// SPDX-License-Identifier: Apache-2.0
// AgX and AgX-HDR display rendering transforms (docs/rendering.md §10.3), a port of
// engine/core/include/kagami/core/agx.hpp. Matrices and the mid-grey tangent come from
// AcesParams (engine/renderer/src/aces.cpp) in the column-vector convention: mul(m, rgb).

import "kagami/shader_lib/aces.slang";

static const float kAgxMiddleGray = 0.18;
static const float kAgxMinLog2 = -12.473931188332412;
static const float kAgxMaxLog2 = 4.026068811667588;
static const float kAgxPaperWhite = 203.0;

float agxPolynomial(float x)
{
    return x * (0.021 + x * (4.0111 + x * (-25.682 + x * (70.359 + x * (-74.778 + x * 27.069)))));
}

// Scene-linear -> display-linear channel of the SDR curve, normalized to its peak.
float agxLinearChannel(float linear)
{
    // Black, negative values and NaN map to zero (the negated test catches NaN).
    float exposure = !(linear > kAgxMiddleGray / 1024.0)
                         ? 0.0
                         : min((log2(linear) - kAgxMinLog2) / (kAgxMaxLog2 - kAgxMinLog2), 1.0);
    return pow(agxPolynomial(exposure) / agxPolynomial(1.0), 2.4);
}

// Above mid-grey, an exponential shoulder tangent to the SDR curve approaches `peak`.
float agxHdrChannel(float linear, float peak, AcesParams* p)
{
    if (!(linear > kAgxMiddleGray))
    {
        return agxLinearChannel(linear);
    }
    float headroom = peak - p.agxMidOutput;
    return p.agxMidOutput - headroom * (exp(-p.agxMidSlope * (linear - kAgxMiddleGray) / headroom) - 1.0);
}

// SDR: display-linear Rec.2020 normalized to its peak.
float3 agxSdr(float3 scene, AcesParams* p)
{
    float3 inset = mul(p.agxInset, scene);
    float3 mapped = float3(agxLinearChannel(inset.r), agxLinearChannel(inset.g), agxLinearChannel(inset.b));
    return clamp(mul(p.agxOutset, mapped), 0.0, 1.0);
}

// HDR: display-linear Rec.2020 in cd/m^2 with 203 cd/m^2 paper white; peakNits >= 203.
float3 agxHdr(float3 scene, float peakNits, AcesParams* p)
{
    float peak = peakNits / kAgxPaperWhite;
    float3 inset = mul(p.agxInset, scene);
    float3 mapped = float3(agxHdrChannel(inset.r, peak, p), agxHdrChannel(inset.g, peak, p),
                           agxHdrChannel(inset.b, peak, p));
    return clamp(mul(p.agxOutset, mapped), 0.0, peak) * kAgxPaperWhite;
}
