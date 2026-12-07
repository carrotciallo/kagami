// SPDX-License-Identifier: Apache-2.0
// VisBuffer pick (Charter §21.2): entity, material and exact camera-relative surface position at
// one pixel. The CPU adds the camera origin in double precision.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";

[[vk::push_constant]] ConstantBuffer<PickParams> gParams;

[shader("compute")]
[numthreads(1, 1, 1)]
void pickMain()
{
    FrameConstants* frame = gParams.frame;
    uint2 vis = gStorageTexturesUint[gParams.visibility][gParams.pixel].xy;
    PickResult result;
    result.hit = vis.x == kInvalidInstance ? 0 : 1;
    result.instance = vis.x;
    result.entity = result.hit != 0 ? frame.instances[vis.x].entity : 0;
    result.material = result.hit != 0 ? frame.instances[vis.x].material : 0;
    result.position = gStorageTextures[gParams.position][gParams.pixel].xyz;
    result.padding = 0.0;
    *gParams.result = result;
}
