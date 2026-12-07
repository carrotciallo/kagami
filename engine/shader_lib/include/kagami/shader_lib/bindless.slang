// SPDX-License-Identifier: Apache-2.0
// Global bindless descriptor set (Charter §7.3). Mirrors kagami/shader_lib/bindless.hpp: set 0
// is the only descriptor set, bound once per command buffer; buffers are reached through
// BufferDeviceAddress pointers carried in push constants or shader_lib structs.
//
// Usage: `import "kagami/shader_lib/bindless.slang";`, then index with NonUniformResourceIndex()
// whenever the index may diverge within a wave.

[[vk::binding(0, 0)]] Texture2D<float4> gSampledTextures[];
[[vk::binding(1, 0)]] SamplerState gSamplers[];
[[vk::binding(2, 0)]] RWTexture2D<float4> gStorageTextures[];
[[vk::binding(3, 0)]] RaytracingAccelerationStructure gAccelerationStructures[];
