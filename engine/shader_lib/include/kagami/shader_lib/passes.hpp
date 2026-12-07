// SPDX-License-Identifier: Apache-2.0
#pragma once

// Push-constant blocks of the renderer passes in shaders/, mirrored by
// kagami/shader_lib/passes.slang. Texture fields are bindless storage slots
// (gStorageTextures, or gStorageTexturesUint for integer formats).

#include <kagami/shader_lib/bindless.hpp>
#include <kagami/shader_lib/types.hpp>

#include <cstdint>

namespace kagami::gpu {

struct VisBufferParams {
    DeviceAddress frame; ///< FrameConstants
};

struct GBufferSlots {
    std::uint32_t position;  ///< Rgba32Float: camera-relative xyz, w distance (0 = empty).
    std::uint32_t normal;    ///< Rgba16Float: shading normal, w roughness.
    std::uint32_t geometric; ///< Rgba16Float: geometric normal, w metallic.
    std::uint32_t albedo;    ///< Rgba16Float: base color (Rec.2020), w specular.
};

struct ResolveParams {
    DeviceAddress frame;
    std::uint32_t visibility; ///< Rg32Uint
    GBufferSlots gbuffer;
    std::uint32_t radiance; ///< Rgba32Float direct radiance, seeded with emission.
};

struct DirectParams {
    DeviceAddress frame;
    GBufferSlots gbuffer;
    std::uint32_t radiance;
    std::uint32_t padding;
};

struct IndirectParams {
    DeviceAddress frame;
    GBufferSlots gbuffer;
    std::uint32_t incident; ///< Rgba32Float incident-radiance estimate.
    std::uint32_t padding;
};

inline constexpr std::uint32_t kAccumulateTemporal = 0;
inline constexpr std::uint32_t kAccumulateConverge = 1;

struct AccumulateParams {
    DeviceAddress frame;
    GBufferSlots gbuffer;
    std::uint32_t direct;
    std::uint32_t incident;
    std::uint32_t motion;    ///< Rg32Float, pixels.
    std::uint32_t historyIn; ///< Rgba32Float: rgb radiance, a sample count.
    std::uint32_t historyOut;
    std::uint32_t distanceIn; ///< R32Float
    std::uint32_t distanceOut;
    std::uint32_t mode; ///< kAccumulate*
    std::uint32_t reset;
    std::uint32_t maxSamples;
};

struct SpatialParams {
    DeviceAddress frame;
    GBufferSlots gbuffer;
    std::uint32_t history;
    std::uint32_t output; ///< Rgba32Float pre-DRT scene radiance.
    std::uint32_t enabled;
    std::uint32_t padding;
};

inline constexpr std::uint32_t kViewLit = 0;
inline constexpr std::uint32_t kViewInstanceIds = 1;

struct DrtParams {
    DeviceAddress frame;
    DeviceAddress aces; ///< AcesParams
    std::uint32_t radiance;
    std::uint32_t visibility;
    std::uint32_t hudless; ///< Rgba16Float display-linear cd/m².
    std::uint32_t view;    ///< kView*
};

inline constexpr std::uint32_t kEncodingSrgb = 0;
inline constexpr std::uint32_t kEncodingPq = 1;

struct EncodeParams {
    UInt2 extent;
    std::uint32_t hudless;
    std::uint32_t target;
    std::uint32_t encoding;    ///< kEncoding*
    std::uint32_t testPattern; ///< Nonzero: gray bands of 100/203/400/1000 cd/m².
};

struct PickParams {
    DeviceAddress frame;
    DeviceAddress result; ///< PickResult
    std::uint32_t visibility;
    std::uint32_t position;
    UInt2 pixel;
};

static_assert(kIsGpuPod<VisBufferParams> && sizeof(VisBufferParams) == 8);
static_assert(kIsGpuPod<ResolveParams> && sizeof(ResolveParams) == 32);
static_assert(kIsGpuPod<DirectParams> && sizeof(DirectParams) == 32);
static_assert(kIsGpuPod<IndirectParams> && sizeof(IndirectParams) == 32);
static_assert(kIsGpuPod<AccumulateParams> && sizeof(AccumulateParams) == 64);
static_assert(kIsGpuPod<SpatialParams> && sizeof(SpatialParams) == 40);
static_assert(kIsGpuPod<DrtParams> && sizeof(DrtParams) == 32);
static_assert(kIsGpuPod<EncodeParams> && sizeof(EncodeParams) == 24);
static_assert(kIsGpuPod<PickParams> && sizeof(PickParams) == 32);
static_assert(sizeof(AccumulateParams) <= kPushConstantSize);

} // namespace kagami::gpu
