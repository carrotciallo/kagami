// SPDX-License-Identifier: Apache-2.0
// Indirect light of every pixel at a sparse GiRate (docs/rendering.md §5.2.1), from the samples
// gi_trace left in the cells around it.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/gbuffer.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/indirect.slang";
import "common/random.slang";
import "common/restir_di.slang";
import "common/sampling.slang";

[[vk::push_constant]] ConstantBuffer<GiSparseParams> gSparse;

// Bound on the ratio of the geometry terms at the pixel and at the cell's receiver (the
// reconnection Jacobian).
static const float kGiMaxJacobian = 10.0;
// Weight of a cell whose receiver fails the §4.2 similarity test against this pixel: it still
// lights the pixel when no similar cell is near (thin features), but never mixes in otherwise.
static const float kGiDissimilarWeight = 1e-3;

// Indirect lighting of every pixel from the cells around it (§5.2.1): its own cell and the three
// nearest across the pixel's side of it (2 x 2 blocks), or the cells left or right, above and
// below (2 x 1, whose receivers are this pixel's direct neighbors). Each cell's hit is reconnected
// at this pixel, within kGiMaxJacobian and with its receiver's visibility, or its miss reflected
// here; the cells are averaged with weight 1 / (1 + d^2) over the pixel
// distance d to their receiver, times kGiDissimilarWeight unless the surfaces are similar.
[shader("compute")]
[numthreads(8, 8, 1)]
void giUpsampleMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gSparse.frame;
    if (any(id.xy >= frame.extent) || (frame.flags & kFrameIndirectLighting) == 0)
    {
        return;
    }
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gSparse.gbuffer, id.xy));
    if (!r.valid)
    {
        return;
    }
    uint2 cells = sparseCells(frame.extent, gSparse.block);
    int2 own = int2(id.xy / gSparse.block);
    int side = (id.x & 1u) != 0 ? 1 : -1;
    int2 offsets[4];
    offsets[0] = int2(0, 0);
    offsets[1] = int2(side, 0);
    if (gSparse.block.y == 1u)
    {
        offsets[2] = int2(0, -1);
        offsets[3] = int2(0, 1);
    }
    else
    {
        int down = (id.y & 1u) != 0 ? 1 : -1;
        offsets[2] = int2(0, down);
        offsets[3] = int2(side, down);
    }
    BsdfLobes gi = indirectLobes(frame, r);
    Random random = Random(id.xy, frame.frameIndex, kRandomGiUpsample);
    float depth = viewDistance(frame, r.position);
    float tolerance = kDiDepthThreshold * footprintDistance(frame, r.position);
    float3 diffuse = float3(0.0);
    float3 specular = float3(0.0);
    float weights = 0.0;
    float strongest = 0.0;
    float distance = kMaxHitDistance;
    for (uint k = 0; k < 4; ++k)
    {
        int2 cell = own + offsets[k];
        if (any(cell < 0) || any(cell >= int2(cells)))
        {
            continue;
        }
        uint2 at = sparsePixel(uint2(cell), gSparse.block, gSparse.phase, frame.extent);
        float4 position = gStorageTextures[gSparse.gbuffer.position][at];
        if (position.w <= 0.0)
        {
            continue;
        }
        float3 there = position.xyz * (1.0 - kGBufferPullback);
        float3 normal = gStorageTextures[gSparse.gbuffer.normal][at].xyz;
        float2 d = float2(at) - float2(id.xy);
        bool similar = abs(viewDistance(frame, there) - depth) < tolerance &&
                       dot(r.material.normal, normal) > kDiNormalThreshold;
        float w = (similar ? 1.0 : kGiDissimilarWeight) / (1.0 + dot(d, d));
        uint c = uint(cell.y) * cells.x + uint(cell.x);
        GiSample s = gSparse.samples[c];
        bool hit = s.weight > 0.0;
        float3 radiance = unpackGiRadiance(s.radiance);
        float3 l = s.position; // Of a miss.
        float reach = kMaxHitDistance;
        if (hit)
        {
            float3 hitNormal = unpackOctahedral(s.normal);
            float from = geometryTerm(s.position, hitNormal, there);
            float to = geometryTerm(s.position, hitNormal, r.position);
            if (from <= 0.0 || to > kGiMaxJacobian * from || to * kGiMaxJacobian < from)
            {
                continue;
            }
            l = s.position - r.position;
            reach = length(l);
            l /= reach;
            radiance = fogBetween(frame, r.position, s.position, radiance, random.next()) * (s.weight * to);
        }
        // Only a rejected reconnection is absent; valid black samples still count.
        weights += w;
        if (all(radiance <= 0.0) || (dot(l, r.geometric) <= 0.0 && !transmitsDiffuse(r.lobes)))
        {
            continue;
        }
        BsdfValue f = evaluateLobes(gi, r.material.normal, r.v, l);
        diffuse += f.diffuse * radiance * w;
        specular += f.specular * radiance * w;
        float light = luminance((f.diffuse + f.specular) * radiance) * w;
        if (light > strongest)
        {
            strongest = light;
            distance = reach;
        }
    }
    if (weights > 0.0)
    {
        addDiffuse(gSparse.signals, id.xy, diffuse / weights, distance, frame.exposure);
        addSpecular(gSparse.signals, id.xy, specular / weights, distance, frame.exposure);
    }
}
