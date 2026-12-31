// SPDX-License-Identifier: Apache-2.0
#pragma once

// Vulkan 1.4 + Slang Auto-Diff TSNC encoder & portable/WMMA decoder.

#include "tsnc_common.hpp"

#include <kagami/rhi/device.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::tsnc {

struct TextureSetInput {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t channelCount = 0;
    /// Tightly packed row-major [pixel][channel] float32 values in [0, 1].
    std::span<const float> pixels;
    /// Per-channel loss weights (channels >= channelCount are ignored). Default 1.0.
    std::array<float, kOutputDim> channelWeights{1.0F, 1.0F, 1.0F, 1.0F, 1.0F, 1.0F, 1.0F, 1.0F,
                                                 1.0F, 1.0F, 1.0F, 1.0F, 1.0F, 1.0F, 1.0F, 1.0F};
};

struct EncodeOptions {
    QualityPreset quality = QualityPreset::Medium;
    std::uint32_t steps = 800;
    /// Pixels sampled per training step (rounded up to multiples of 64).
    std::uint32_t batchPixels = 65536;
    /// Number of training steps batched per RenderGraph submission.
    std::uint32_t stepsPerSubmit = 25;
    float weightLr = 0.012F;
    float latentLr = 0.045F;
    std::uint32_t seed = 42;
};

struct EncodeResult {
    TsncAsset asset;
    double encodeSeconds = 0.0;
};

enum class DecodeBackend : std::uint8_t {
    Auto,              ///< CooperativeMatrix when supported, otherwise portable FMA.
    Fma,               ///< Portable Vulkan 1.4 FP32/FP16 FMA (zero matrix extensions).
    CooperativeMatrix, ///< Cross-vendor VK_KHR_cooperative_matrix (16x16x16 FP16).
};

struct DecodeResult {
    std::vector<float> pixels; ///< [pixel][channel], size width * height * channelCount.
    DecodeBackend backendUsed = DecodeBackend::Fma;
    double gpuDecodeMs = 0.0;
};

struct QualityMetrics {
    double overallPsnrDb = 0.0;
    double overallRmse = 0.0;
    std::vector<double> channelPsnrDb;
    std::vector<double> channelRmse;
};

class TsncCodec {
public:
    [[nodiscard]] static Result<std::unique_ptr<TsncCodec>>
    create(rhi::Device& device, std::string_view shaderDirectory);

    ~TsncCodec();
    TsncCodec(const TsncCodec&) = delete;
    TsncCodec& operator=(const TsncCodec&) = delete;
    TsncCodec(TsncCodec&&) = delete;
    TsncCodec& operator=(TsncCodec&&) = delete;

    [[nodiscard]] bool supportsCooperativeMatrix() const noexcept;

    [[nodiscard]] Result<EncodeResult> encode(const TextureSetInput& input,
                                              const EncodeOptions& options = {});

    [[nodiscard]] Result<DecodeResult> decode(const TsncAsset& asset,
                                              DecodeBackend backend = DecodeBackend::Auto,
                                              float lod = 0.0F, std::uint32_t timingRepeats = 1);

    /// CPU reference evaluation (unpacks BC1 blocks identically to hardware + FP16 MLP weights)
    /// for bit-level verification against GPU decoders.
    [[nodiscard]] static std::vector<float> decodeCpuReference(const TsncAsset& asset);

    struct Impl;

private:
    explicit TsncCodec(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

/// Computes per-channel and overall PSNR/RMSE between reference and reconstructed pixel buffers.
[[nodiscard]] QualityMetrics computeMetrics(std::span<const float> reference,
                                            std::span<const float> reconstructed,
                                            std::uint32_t channelCount);

} // namespace kagami::tsnc
