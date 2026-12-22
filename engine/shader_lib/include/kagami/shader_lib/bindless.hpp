// SPDX-License-Identifier: Apache-2.0
#pragma once

// C++ side of the global bindless descriptor set (Charter §7.3), mirrored by
// kagami/shader_lib/bindless.slang. Shaders receive slot indices (uint) in push constants or
// shader_lib structs and index the arrays below. Slot 0 of every array is reserved and never
// written (the arrays are partially bound), so 0 means "no resource" and must not be accessed.

#include <cstdint>

namespace kagami::gpu {

inline constexpr std::uint32_t kBindlessSet = 0;

inline constexpr std::uint32_t kBindingSampledTextures = 0;
inline constexpr std::uint32_t kBindingSamplers = 1;
inline constexpr std::uint32_t kBindingStorageTextures = 2;
inline constexpr std::uint32_t kBindingAccelerationStructures = 3;
/// Storage images with integer formats (R32Uint, Rg32Uint, Rgba32Uint). They share the slot
/// numbering of kBindingStorageTextures: a texture's storage slot indexes whichever array matches
/// its format, so shaders declare the element type the format needs.
inline constexpr std::uint32_t kBindingStorageTexturesUint = 4;
/// 3D textures (rhi::TextureDesc::depth > 1), sampled and storage, with their own slot numbering
/// (docs/rendering.md §8.3: aerial perspective, froxels).
inline constexpr std::uint32_t kBindingSampledTextures3D = 5;
inline constexpr std::uint32_t kBindingStorageTextures3D = 6;

/// Array capacities (kMaxStorageTextures applies to both storage arrays). Device selection
/// refuses devices whose update-after-bind limits are lower.
inline constexpr std::uint32_t kMaxSampledTextures = 16384;
inline constexpr std::uint32_t kMaxSamplers = 256;
inline constexpr std::uint32_t kMaxStorageTextures = 4096;
/// Only top-level structures take slots: two per frame in flight, plus retiring ones while they
/// grow. Intel's Windows driver reports an update-after-bind limit of 16 (issue #231).
inline constexpr std::uint32_t kMaxAccelerationStructures = 16;
/// Capacity of each 3D array.
inline constexpr std::uint32_t kMaxTextures3D = 256;

/// Push-constant block size shared by every pipeline (Vulkan 1.4 guarantees at least 256).
inline constexpr std::uint32_t kPushConstantSize = 256;

} // namespace kagami::gpu
