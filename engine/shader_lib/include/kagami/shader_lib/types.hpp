// SPDX-License-Identifier: Apache-2.0
#pragma once

// C++ mirrors of the Slang vector and matrix types used in GPU-visible structs.
//
// Layout contract (Charter §5): every shared struct uses Vulkan `scalar` layout, so these types
// have the natural alignment of their scalar components (no 16-byte vec3/vec4 padding).
// Shaders are compiled with `-fvk-use-scalar-layout -matrix-layout-row-major`, so matrices
// are stored as consecutive rows, matching `VkTransformMatrixKHR` (float[3][4]).

#include <array>
#include <cstdint>
#include <type_traits>

namespace kagami::gpu {

struct Float2 {
    float x;
    float y;
};

struct Float3 {
    float x;
    float y;
    float z;
};

struct Float4 {
    float x;
    float y;
    float z;
    float w;
};

struct UInt2 {
    std::uint32_t x;
    std::uint32_t y;
};

struct UInt3 {
    std::uint32_t x;
    std::uint32_t y;
    std::uint32_t z;
};

struct UInt4 {
    std::uint32_t x;
    std::uint32_t y;
    std::uint32_t z;
    std::uint32_t w;
};

// Slang `float3x3`: 3 rows, 3 columns, row-major (12-byte rows under scalar layout).
struct Float3x3 {
    std::array<Float3, 3> rows;
};

// Slang `float3x4`: 3 rows, 4 columns, row-major.
struct Float3x4 {
    std::array<Float4, 3> rows;
};

// Slang `float4x4`: 4 rows, 4 columns, row-major.
struct Float4x4 {
    std::array<Float4, 4> rows;
};

// GPU buffer device address (Slang `uint64_t` / pointer). 8-byte aligned on both sides.
using DeviceAddress = std::uint64_t;

// Rules for every struct shared with Slang (checked against Slang reflection in
// tests/shader_lib): use only the types in this header, uint32_t/int32_t/float and
// DeviceAddress; never `bool` (4 bytes in Slang buffers, 1 byte in C++); and no implicit tail
// padding. Scalar layout does not round a struct's size up to its alignment, so C++ and Slang
// disagree on the size of e.g. { uint64_t; uint32_t; } (16 vs 12) -- add explicit padding fields.

// True for types that may be copied byte-for-byte into GPU buffers.
template <typename T>
inline constexpr bool kIsGpuPod = std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>;

static_assert(kIsGpuPod<Float2> && sizeof(Float2) == 8 && alignof(Float2) == 4);
static_assert(kIsGpuPod<Float3> && sizeof(Float3) == 12 && alignof(Float3) == 4);
static_assert(kIsGpuPod<Float4> && sizeof(Float4) == 16 && alignof(Float4) == 4);
static_assert(kIsGpuPod<UInt2> && sizeof(UInt2) == 8 && alignof(UInt2) == 4);
static_assert(kIsGpuPod<UInt3> && sizeof(UInt3) == 12 && alignof(UInt3) == 4);
static_assert(kIsGpuPod<UInt4> && sizeof(UInt4) == 16 && alignof(UInt4) == 4);
static_assert(kIsGpuPod<Float3x3> && sizeof(Float3x3) == 36 && alignof(Float3x3) == 4);
static_assert(kIsGpuPod<Float3x4> && sizeof(Float3x4) == 48 && alignof(Float3x4) == 4);
static_assert(kIsGpuPod<Float4x4> && sizeof(Float4x4) == 64 && alignof(Float4x4) == 4);

} // namespace kagami::gpu
