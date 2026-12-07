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

struct AbiProbe {
    float f;
    gpu::Float3 v;
    std::array<gpu::Float3, 2> arr;
    AbiInner inner;
    gpu::Float3x4 t;
    gpu::Float4x4 m;
    std::uint32_t tail;
};

static_assert(gpu::kIsGpuPod<AbiInner> && gpu::kIsGpuPod<AbiProbe>);
static_assert(sizeof(AbiInner) == 16 && alignof(AbiInner) == 4);
static_assert(offsetof(AbiInner, a) == 0 && offsetof(AbiInner, b) == 4);
static_assert(sizeof(AbiProbe) == 172 && alignof(AbiProbe) == 4);
static_assert(offsetof(AbiProbe, f) == 0);
static_assert(offsetof(AbiProbe, v) == 4);
static_assert(offsetof(AbiProbe, arr) == 16);
static_assert(offsetof(AbiProbe, inner) == 40);
static_assert(offsetof(AbiProbe, t) == 56);
static_assert(offsetof(AbiProbe, m) == 104);
static_assert(offsetof(AbiProbe, tail) == 168);

} // namespace kagami::test
