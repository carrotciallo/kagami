// SPDX-License-Identifier: Apache-2.0
// Fetches from images of earlier frames.

import "kagami/shader_lib/bindless.slang";

float3 historyTap(uint slot, uint sampler, float2 uv)
{
    return gSampledTextures[slot].SampleLevel(gSamplers[sampler], uv, 0.0).rgb;
}

// 5-tap Catmull-Rom through bilinear taps (Jimenez 2016); `p` in pixels of the history in sampled slot `slot`.
float3 catmullRom(uint slot, uint sampler, float2 p, float2 size)
{
    float2 centre = floor(p - 0.5) + 0.5;
    float2 f = p - centre;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 p0 = (centre - 1.0) / size;
    float2 p12 = (centre + w2 / w12) / size;
    float2 p3 = (centre + 2.0) / size;
    float3 sum = historyTap(slot, sampler, float2(p12.x, p0.y)) * (w12.x * w0.y) +
                 historyTap(slot, sampler, float2(p0.x, p12.y)) * (w0.x * w12.y) +
                 historyTap(slot, sampler, p12) * (w12.x * w12.y) +
                 historyTap(slot, sampler, float2(p3.x, p12.y)) * (w3.x * w12.y) +
                 historyTap(slot, sampler, float2(p12.x, p3.y)) * (w12.x * w3.y);
    float weight = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return max(sum / weight, float3(0.0));
}
