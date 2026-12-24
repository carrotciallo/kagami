// SPDX-License-Identifier: Apache-2.0
// FSR 3.1 (docs/rendering.md §7.4): luminance change against the reprojected previous frame, and its
// first levels.

#define KAGAMI_FSR3_LEVELS 3
#include "common/fsr3_callbacks.slang"
#include "fsr3upscaler/ffx_fsr3upscaler_common.h"
#include "fsr3upscaler/ffx_fsr3upscaler_shading_change_pyramid.h"

[shader("compute")]
[numthreads(256, 1, 1)]
void fsr3ShadingPyramidMain(uint3 group : SV_GroupID, uint thread : SV_GroupIndex)
{
    ComputeShadingChangePyramid(group, thread);
}
