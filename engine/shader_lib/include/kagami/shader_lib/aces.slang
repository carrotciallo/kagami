// SPDX-License-Identifier: Apache-2.0
// Slang mirror of kagami/shader_lib/aces.hpp. CTL-derived matrices are row-vector matrices
// (mul(rgb, m)); workingToAp0 is column-vector (mul(m, rgb)).

static const uint kAcesTableSize = 362;

struct AcesParams
{
    float3x3 workingToAp0;
    float3x3 ap0ToAp1;
    float3x3 ap1ToAp0;
    float3x3 inputRgbToCam16;
    float3x3 inputConeToAab;
    float3x3 limitAabToCone;
    float3x3 limitCam16ToRgb;
    float inputFLn;
    float inputCz;
    float inputInvCz;
    float inputAWJ;
    float inputInvAWJ;
    float limitInvCz;
    float peakLuminance;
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
    int hueSearchLower;
    int hueSearchUpper;
    float reachM[kAcesTableSize];
    float3 cusps[kAcesTableSize];
    float upperHullGamma[kAcesTableSize];
};
