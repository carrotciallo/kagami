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
// Binding 3 is unused: TLASes are traced via device address (Intel Windows driver 32.0.101.9261,
// issue #231).
// Storage images with integer formats; slots are numbered like gStorageTextures.
// Unknown format: Slang would otherwise infer Rgba32ui from the element type.
[[vk::binding(4, 0)]] [format("unknown")] RWTexture2D<uint4> gStorageTexturesUint[];
// 3D textures, with their own slot numbering.
[[vk::binding(5, 0)]] Texture3D<float4> gSampledTextures3D[];
[[vk::binding(6, 0)]] RWTexture3D<float4> gStorageTextures3D[];
