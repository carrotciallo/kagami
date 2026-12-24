// SPDX-License-Identifier: Apache-2.0
// The passes of the FSR 3.1 upscaler (docs/rendering.md §7.4) other than its pyramids, in order:
//   clear          the reconstructed depth and the new locks
//   inputs         dilated depth and motion, depth scattered into the previous frame, luminance
//   (fsr3_luma_pyramid, fsr3_shading_pyramid)
//   shading        shading change from the pyramid, half resolution
//   reactivity     disocclusion, shading change, accumulation and thin features
//   instability    luminance that flickers over the last four frames
//   accumulate     reprojection, rectification and the native output

#define KAGAMI_FSR3_LEVELS 0
#include "common/fsr3_callbacks.slang"
#include "fsr3upscaler/ffx_fsr3upscaler_common.h"
#include "fsr3upscaler/ffx_fsr3upscaler_prepare_inputs.h"
#include "fsr3upscaler/ffx_fsr3upscaler_shading_change.h"
#include "fsr3upscaler/ffx_fsr3upscaler_prepare_reactivity.h"
#include "fsr3upscaler/ffx_fsr3upscaler_luma_instability.h"
#include "fsr3upscaler/ffx_fsr3upscaler_sample.h"
#include "fsr3upscaler/ffx_fsr3upscaler_upsample.h"
#include "fsr3upscaler/ffx_fsr3upscaler_reproject.h"
#include "fsr3upscaler/ffx_fsr3upscaler_accumulate.h"

[shader("compute")]
[numthreads(8, 8, 1)]
void fsr3ClearMain(int2 id : SV_DispatchThreadID)
{
    StoreNewLocks(id, 0.0);
    if (inside(id, RenderSize()))
    {
        gParams.reconstructedDepth[reconstructedIndex(id)] = 0;
    }
}

[shader("compute")]
[numthreads(8, 8, 1)]
void fsr3InputsMain(int2 id : SV_DispatchThreadID)
{
    if (inside(id, RenderSize()))
    {
        PrepareInputs(id);
    }
}

[shader("compute")]
[numthreads(8, 8, 1)]
void fsr3ShadingMain(int2 id : SV_DispatchThreadID)
{
    ShadingChange(id);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void fsr3ReactivityMain(int2 id : SV_DispatchThreadID)
{
    if (inside(id, RenderSize()))
    {
        PrepareReactivity(id);
    }
}

[shader("compute")]
[numthreads(8, 8, 1)]
void fsr3InstabilityMain(int2 id : SV_DispatchThreadID)
{
    if (inside(id, RenderSize()))
    {
        LumaInstability(id);
    }
}

[shader("compute")]
[numthreads(8, 8, 1)]
void fsr3AccumulateMain(int2 id : SV_DispatchThreadID)
{
    if (inside(id, UpscaleSize()))
    {
        Accumulate(id);
    }
}
