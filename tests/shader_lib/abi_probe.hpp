// SPDX-License-Identifier: Apache-2.0
#pragma once

// C++ side of the C++/Slang ABI probe (tests/shader_lib/abi_probe.slang).

#include <kagami/shader_lib/types.hpp>

#include <array>
#include <cstddef>
#include <cstdint>

namespace kagami::test {

struct AbiInner {
    float a;
    gpu::Float3 b;
};

struct AbiTail {
    gpu::Float3 p;
};

struct AbiAddress {
    gpu::DeviceAddress address;
    std::uint32_t count;
    std::uint32_t padding;
};

struct AbiProbe {
    float f;
    gpu::Float3 v;
    std::array<gpu::Float3, 2> arr;
    AbiInner inner;
    gpu::Float3x4 t;
    gpu::Float4x4 m;
    std::uint32_t tail;
};

struct AbiProbe2 {
    AbiTail tailStruct;
    float afterTail;
    std::array<std::array<gpu::Float3, 2>, 2> grid;
    gpu::Float3x3 basis;
    std::uint32_t beforeAddress;
    AbiAddress addr;
    std::uint32_t afterAddress;
    std::uint32_t padding; // explicit: sizeof must equal the Slang size (no implicit tail pad)
};

/// Deliberately violates the no-implicit-tail-padding rule (see the sensitivity test).
struct AbiTailPadded {
    gpu::DeviceAddress address;
    std::uint32_t count;
};

static_assert(gpu::kIsGpuPod<AbiInner> && gpu::kIsGpuPod<AbiProbe> && gpu::kIsGpuPod<AbiProbe2>);

static_assert(sizeof(AbiInner) == 16 && alignof(AbiInner) == 4);
static_assert(offsetof(AbiInner, a) == 0 && offsetof(AbiInner, b) == 4);
static_assert(sizeof(AbiTail) == 12 && alignof(AbiTail) == 4);
static_assert(sizeof(AbiAddress) == 16 && alignof(AbiAddress) == 8);

static_assert(sizeof(AbiProbe) == 172 && alignof(AbiProbe) == 4);
static_assert(offsetof(AbiProbe, f) == 0);
static_assert(offsetof(AbiProbe, v) == 4);
static_assert(offsetof(AbiProbe, arr) == 16);
static_assert(offsetof(AbiProbe, inner) == 40);
static_assert(offsetof(AbiProbe, t) == 56);
static_assert(offsetof(AbiProbe, m) == 104);
static_assert(offsetof(AbiProbe, tail) == 168);

static_assert(offsetof(AbiProbe2, afterTail) == 12);
static_assert(offsetof(AbiProbe2, grid) == 16);
static_assert(offsetof(AbiProbe2, basis) == 64);
static_assert(offsetof(AbiProbe2, beforeAddress) == 100);
static_assert(offsetof(AbiProbe2, addr) == 104);
static_assert(offsetof(AbiProbe2, afterAddress) == 120);
static_assert(sizeof(AbiProbe2) == 128 && alignof(AbiProbe2) == 8);

static_assert(sizeof(AbiTailPadded) == 16);

} // namespace kagami::test
