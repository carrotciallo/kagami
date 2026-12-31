// SPDX-License-Identifier: Apache-2.0
// GPU end-to-end test for Kagami TSNC (Vulkan 1.4 + Slang Auto-Diff encoder, hardware BC1
// texture sampling, portable FMA & optional CooperativeMatrix decoders, and CPU reference parity).

#include "gpu_test_support.hpp"
#include "tsnc_codec.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace tsnc = kagami::tsnc;
namespace test = kagami::test;

namespace {

std::vector<float> makeTestPbr(std::uint32_t width, std::uint32_t height) {
    constexpr std::uint32_t kChannels = 9U;
    std::vector<float> out(std::size_t{width} * height * kChannels);
    for (std::uint32_t y = 0; y < height; ++y) {
        const float v = (static_cast<float>(y) + 0.5F) / static_cast<float>(height);
        for (std::uint32_t x = 0; x < width; ++x) {
            const float u = (static_cast<float>(x) + 0.5F) / static_cast<float>(width);
            const float wave = 0.5F + (0.4F * std::sin(u * 18.0F) * std::cos(v * 18.0F));
            const bool stripe = std::fmod((u * 4.0F) + (v * 2.0F), 1.0F) < 0.25F;
            const std::array<float, kChannels> px{
                stripe ? 0.80F : (0.25F + (0.5F * wave)),
                stripe ? 0.65F : (0.20F + (0.3F * wave)),
                stripe ? 0.30F : (0.18F + (0.2F * u)),
                0.5F + (0.25F * std::cos(u * 18.0F)),
                0.5F + (0.25F * std::sin(v * 18.0F)),
                0.90F,
                stripe ? 0.22F : (0.55F + (0.3F * wave)),
                stripe ? 0.92F : 0.05F,
                0.70F + (0.25F * v),
            };
            const std::size_t base = ((std::size_t{y} * width) + x) * kChannels;
            std::ranges::copy(px, out.begin() + static_cast<std::ptrdiff_t>(base));
        }
    }
    return out;
}

} // namespace

TEST_CASE("tsnc: GPU encode, ktsnc roundtrip, hardware BC1 decode and CPU parity") {
    auto device = test::createDevice({.applicationName = "tsnc_gpu_test"});
    auto codec = test::value(tsnc::TsncCodec::create(*device, KAGAMI_TSNC_SHADER_DIR), "create");

    constexpr std::uint32_t kSize = 128U;
    constexpr std::uint32_t kChannels = 9U;
    const std::vector<float> ref = makeTestPbr(kSize, kSize);

    const tsnc::TextureSetInput input{
        .width = kSize, .height = kSize, .channelCount = kChannels, .pixels = ref};
    const tsnc::EncodeOptions opts{
        .quality = tsnc::QualityPreset::Medium, .steps = 400, .batchPixels = 16384};
    const auto encoded = test::value(codec->encode(input, opts), "encode");

    // Round-trip through .ktsnc container.
    const auto blob = test::value(tsnc::serializeAsset(encoded.asset), "serialize");
    const auto loaded = test::value(tsnc::deserializeAsset(blob), "deserialize");
    CHECK(blob.size() < std::size_t{kSize} * kSize * 2U); // Smaller than 2 B/px (3x BC7 = 3 B/px).

    // Portable Vulkan 1.4 FMA decode using hardware VK_FORMAT_BC1_RGB_UNORM_BLOCK sampling.
    const auto fma =
        test::value(codec->decode(loaded, tsnc::DecodeBackend::Fma, 0.0F, 2U), "decode FMA");
    const tsnc::QualityMetrics fmaMetrics = tsnc::computeMetrics(ref, fma.pixels, kChannels);
    CHECK(fmaMetrics.overallPsnrDb > 32.0);

    // Hardware BC1 sampling + GPU FMA MLP must match the exact CPU reference within hardware
    // BC1/bilinear rounding tolerance.
    const std::vector<float> cpuRef = tsnc::TsncCodec::decodeCpuReference(loaded);
    const tsnc::QualityMetrics cpuParity = tsnc::computeMetrics(cpuRef, fma.pixels, kChannels);
    CHECK(cpuParity.overallRmse < 5e-3);

    // Cross-vendor VK_KHR_cooperative_matrix path must match FMA when supported.
    if (codec->supportsCooperativeMatrix()) {
        const auto wmma = test::value(
            codec->decode(loaded, tsnc::DecodeBackend::CooperativeMatrix, 0.0F, 2U), "decode WMMA");
        const tsnc::QualityMetrics wmmaParity =
            tsnc::computeMetrics(fma.pixels, wmma.pixels, kChannels);
        CHECK(wmmaParity.overallRmse < 5e-3);
        const tsnc::QualityMetrics wmmaMetrics = tsnc::computeMetrics(ref, wmma.pixels, kChannels);
        CHECK(wmmaMetrics.overallPsnrDb > 32.0);
    }

    test::requireCleanValidation(*device);
}
