// SPDX-License-Identifier: Apache-2.0
#pragma once

// Shared constants, GPU ABI structs (scalar layout) and .ktsnc binary format for Kagami TSNC
// (Texture Set Neural Compression: BC1 latent pyramid + compact 16 -> 32 -> 32 -> 16 ReLU MLP).

#include <kagami/core/error.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace kagami::tsnc {

inline constexpr std::uint32_t kMagic = 0x434E5354U; // "TSNC" little-endian.
inline constexpr std::uint32_t kFormatVersion = 1U;

inline constexpr std::uint32_t kMaxLatents = 5U;
inline constexpr std::uint32_t kInputDim = 16U;
inline constexpr std::uint32_t kHidden1 = 32U;
inline constexpr std::uint32_t kHidden2 = 32U;
inline constexpr std::uint32_t kOutputDim = 16U;

inline constexpr std::uint32_t kW1Offset = 0U;
inline constexpr std::uint32_t kB1Offset = kW1Offset + (kInputDim * kHidden1);
inline constexpr std::uint32_t kW2Offset = kB1Offset + kHidden1;
inline constexpr std::uint32_t kB2Offset = kW2Offset + (kHidden1 * kHidden2);
inline constexpr std::uint32_t kW3Offset = kB2Offset + kHidden2;
inline constexpr std::uint32_t kB3Offset = kW3Offset + (kHidden2 * kOutputDim);
inline constexpr std::uint32_t kWeightCount = kB3Offset + kOutputDim;
static_assert(kWeightCount == 2128U);
static_assert(kWeightCount % 2U == 0U);

inline constexpr float kLatentGradScale = 1048576.0F; // 2^20 fixed-point scale for int atomics.

inline constexpr std::uint32_t kTrainFlagFreezeLatents = 1U << 0U;
inline constexpr std::uint32_t kTrainFlagInjectNoise = 1U << 1U;
inline constexpr std::uint32_t kTrainFlagFullGrid = 1U << 2U;

// --- GPU scalar-layout ABI structs (mirrored in tools/tsnc/shaders/tsnc_common.slang) -----------

struct GpuLayout {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t channelCount = 0;
    std::uint32_t latentCount = 0;
    std::array<std::uint32_t, kMaxLatents> latentWidth{};
    std::array<std::uint32_t, kMaxLatents> latentHeight{};
    std::array<std::uint32_t, kMaxLatents> latentFloatOffset{};
    std::array<float, kOutputDim> channelWeight{};
};
static_assert(sizeof(GpuLayout) == 140U);

struct GpuTrainParams {
    std::uint64_t layout = 0;
    std::uint64_t targetPixels = 0;
    std::uint64_t latentRead = 0;
    std::uint64_t latentGrad = 0;
    std::uint64_t weights = 0;
    std::uint64_t partialWeightGrads = 0;
    std::uint32_t stepSeed = 0;
    std::uint32_t batchGroups = 0;
    std::uint32_t samplesPerThread = 1;
    std::uint32_t flags = 0;
};
static_assert(sizeof(GpuTrainParams) == 64U);

struct GpuAdamWeightsParams {
    std::uint64_t weights = 0;
    std::uint64_t partialWeightGrads = 0;
    std::uint64_t adamM = 0;
    std::uint64_t adamV = 0;
    std::uint64_t weightsFp16 = 0;
    std::uint32_t batchGroups = 0;
    std::uint32_t totalSamples = 0;
    float lr = 0.0F;
    float beta1Pow = 1.0F;
    float beta2Pow = 1.0F;
    std::uint32_t pad = 0;
};
static_assert(sizeof(GpuAdamWeightsParams) == 64U);

struct GpuAdamLatentsParams {
    std::uint64_t latentFloat = 0;
    std::uint64_t latentQuantized = 0;
    std::uint64_t latentGrad = 0;
    std::uint64_t adamM = 0;
    std::uint64_t adamV = 0;
    std::uint32_t totalFloats = 0;
    std::uint32_t copyToQuantized = 0;
    float lr = 0.0F;
    float beta1Pow = 1.0F;
    float beta2Pow = 1.0F;
    float invGradScale = 0.0F;
};
static_assert(sizeof(GpuAdamLatentsParams) == 64U);

struct GpuBc1ProjectParams {
    std::uint64_t latentFloat = 0;
    std::uint64_t latentQuantized = 0;
    std::uint64_t bc1Blocks = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t floatOffset = 0;
    std::uint32_t blockOffset = 0;
};
static_assert(sizeof(GpuBc1ProjectParams) == 40U);

struct GpuDecodeParams {
    std::array<std::uint32_t, kMaxLatents> latentTextures{};
    std::uint32_t samplerSlot = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t channelCount = 0;
    std::uint32_t latentCount = 0;
    std::uint64_t weightsFp16 = 0;
    std::uint64_t outputPixels = 0;
    float lod = 0.0F;
    std::uint32_t pad = 0;
};
static_assert(sizeof(GpuDecodeParams) == 64U);

// --- Asset container (.ktsnc) -------------------------------------------------------------------

enum class QualityPreset : std::uint8_t {
    Low,    ///< Latent scales [2, 2, 2, 4, 4] -> ~0.44 B/px (3.5 bpp).
    Medium, ///< Latent scales [1, 2, 2, 2, 4] -> ~0.91 B/px (7.25 bpp).
    High,   ///< Latent scales [1, 1, 2, 2, 4] -> ~1.28 B/px (10.25 bpp).
};

struct LatentPlane {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    /// Standard VK_FORMAT_BC1_RGB_UNORM_BLOCK data: (width/4) * (height/4) * 8 bytes.
    std::vector<std::uint8_t> bc1Bytes;
};

struct TsncAsset {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t channelCount = 0;
    std::vector<LatentPlane> latents;
    /// kWeightCount FP16 weights stored as raw IEEE-754 binary16 bits.
    std::array<std::uint16_t, kWeightCount> weightsFp16{};

    [[nodiscard]] std::size_t payloadBytes() const noexcept;
};

/// Returns the 5 latent spatial divisors for `preset`.
[[nodiscard]] std::array<std::uint32_t, kMaxLatents> latentDivisors(QualityPreset preset) noexcept;

/// Serializes `asset` into the compact .ktsnc binary format.
[[nodiscard]] Result<std::vector<std::uint8_t>> serializeAsset(const TsncAsset& asset);

/// Deserializes and validates a .ktsnc binary blob.
[[nodiscard]] Result<TsncAsset> deserializeAsset(std::span<const std::uint8_t> bytes);

/// IEEE-754 float32 <-> binary16 helpers (round-to-nearest-even).
[[nodiscard]] std::uint16_t floatToHalf(float value) noexcept;
[[nodiscard]] float halfToFloat(std::uint16_t bits) noexcept;

} // namespace kagami::tsnc
