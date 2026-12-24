// SPDX-License-Identifier: Apache-2.0
// ReSTIR DI light presampling (docs/rendering.md §4.2): kDiTileCount tiles of kDiTileSize light
// candidates drawn from the §4.1 selection, independent of any receiver. Pixels draw their
// initial candidates from one tile, so the emitter data they touch is shared and cache-resident
// (Wyman and Panteleev 2021).

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/random.slang";
import "common/restir_di_candidates.slang";

[[vk::push_constant]] ConstantBuffer<DiPresampleParams> gParams;

[shader("compute")]
[numthreads(64, 1, 1)]
void diPresampleMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= kDiTileCount * kDiTileSize)
    {
        return;
    }
    Random random = Random(uint2(id.x % kDiTileSize, id.x / kDiTileSize), gParams.frame.frameIndex, kRandomDiPresample);
    gParams.tiles[id.x] = presampleLight(gParams.frame, float3(random.next(), random.next2()));
}
