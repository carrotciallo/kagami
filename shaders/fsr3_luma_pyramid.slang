// SPDX-License-Identifier: Apache-2.0
// FSR 3.1 (docs/rendering.md §7.4): the farthest depth at half resolution.

#define KAGAMI_FSR3_LEVELS 1
#include "common/fsr3_callbacks.slang"
#include "fsr3upscaler/ffx_fsr3upscaler_common.h"
#include "fsr3upscaler/ffx_fsr3upscaler_luma_pyramid.h"

[shader("compute")]
[numthreads(256, 1, 1)]
void fsr3LumaPyramidMain(uint3 group : SV_GroupID, uint thread : SV_GroupIndex)
{
    ComputeAutoExposure(group, thread);
}
