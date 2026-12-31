// SPDX-License-Identifier: Apache-2.0
// CPU unit tests for Kagami TSNC format serialization, FP16 conversion and metrics.

#include "tsnc_codec.hpp"
#include "tsnc_common.hpp"

#include <kagami/runtime/tsnc.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace tsnc = kagami::tsnc;

TEST_CASE("tsnc: float16 roundtrip accuracy") {
    constexpr std::array<float, 9> kSamples{0.0F,   -0.0F,  1.0F,   -1.0F,   0.5F,
                                            0.125F, -3.25F, 12.75F, 65504.0F};
    for (const float v : kSamples) {
        const std::uint16_t h = tsnc::floatToHalf(v);
        const float back = tsnc::halfToFloat(h);
        CHECK(back == doctest::Approx(v).epsilon(1e-3));
    }
    CHECK(tsnc::halfToFloat(tsnc::floatToHalf(1e9F)) == doctest::Approx(65504.0F));
    CHECK(tsnc::halfToFloat(tsnc::floatToHalf(-1e9F)) == doctest::Approx(-65504.0F));
}

TEST_CASE("tsnc: ktsnc binary serialization roundtrip and validation") {
    tsnc::TsncAsset asset{.width = 64, .height = 64, .channelCount = 9};
    const auto divisors = tsnc::latentDivisors(tsnc::QualityPreset::Medium);
    for (std::uint32_t k = 0; k < tsnc::kMaxLatents; ++k) {
        const std::uint32_t lw = 64U / divisors[k];
        const std::uint32_t lh = 64U / divisors[k];
        tsnc::LatentPlane plane{.width = lw, .height = lh};
        plane.bc1Bytes.resize((std::size_t{lw} / 4U) * (std::size_t{lh} / 4U) * 8U);
        for (std::size_t i = 0; i < plane.bc1Bytes.size(); ++i) {
            plane.bc1Bytes[i] = static_cast<std::uint8_t>(((i * 37U) + k) & 0xFFU);
        }
        asset.latents.push_back(std::move(plane));
    }
    for (std::uint32_t i = 0; i < tsnc::kWeightCount; ++i) {
        asset.weightsFp16[i] = tsnc::floatToHalf((static_cast<float>(i % 17U) * 0.05F) - 0.4F);
    }

    const auto blob = tsnc::serializeAsset(asset);
    REQUIRE(blob.has_value());
    CHECK(blob->size() == asset.payloadBytes());

    const auto restored = tsnc::deserializeAsset(*blob);
    REQUIRE(restored.has_value());
    CHECK(restored->width == asset.width);
    CHECK(restored->height == asset.height);
    CHECK(restored->channelCount == asset.channelCount);
    REQUIRE(restored->latents.size() == asset.latents.size());
    for (std::size_t k = 0; k < asset.latents.size(); ++k) {
        CHECK(restored->latents[k].width == asset.latents[k].width);
        CHECK(restored->latents[k].height == asset.latents[k].height);
        CHECK(restored->latents[k].bc1Bytes == asset.latents[k].bc1Bytes);
    }
    CHECK(restored->weightsFp16 == asset.weightsFp16);

    // Reject truncated and corrupted payloads.
    CHECK_FALSE(tsnc::deserializeAsset(std::span(*blob).first(12)).has_value());
    auto badMagic = *blob;
    badMagic[0] ^= 0xFFU;
    CHECK_FALSE(tsnc::deserializeAsset(badMagic).has_value());
}

TEST_CASE("tsnc: runtime ktsnc v1 and v2 roundtrip with map table") {
    kagami::runtime::TsncTextureSet set{.width = 64, .height = 64, .channelCount = 9};
    kagami::runtime::TsncLatentPlane plane{.width = 32, .height = 32};
    plane.bc1Bytes.assign(kagami::runtime::tsncPlaneBytes(32, 32), std::byte{0x5AU});
    set.latents.push_back(plane);
    for (std::size_t i = 0; i < set.weightsFp16.size(); ++i) {
        set.weightsFp16[i] = static_cast<std::uint16_t>((i * 13U) & 0xFFFFU);
    }

    // Empty maps -> v1 format.
    const auto v1Bytes = kagami::runtime::writeTsnc(set);
    REQUIRE(v1Bytes.has_value());
    const auto v1Restored = kagami::runtime::readTsnc(*v1Bytes);
    REQUIRE(v1Restored.has_value());
    CHECK(v1Restored->maps.empty());
    CHECK(v1Restored->weightsFp16 == set.weightsFp16);

    // Populated maps -> v2 format.
    set.maps = {
        {.channelOffset = 0, .channelCount = 3, .srgb = true},
        {.channelOffset = 3, .channelCount = 2, .srgb = false, .reconstructNormalZ = true},
        {.channelOffset = 5, .channelCount = 3, .srgb = false, .linearToSrgb = false},
    };
    const auto v2Bytes = kagami::runtime::writeTsnc(set);
    REQUIRE(v2Bytes.has_value());
    const auto v2Restored = kagami::runtime::readTsnc(*v2Bytes);
    REQUIRE(v2Restored.has_value());
    REQUIRE(v2Restored->maps.size() == 3);
    CHECK(v2Restored->maps[0].srgb);
    CHECK(v2Restored->maps[1].reconstructNormalZ);
    CHECK(v2Restored->maps[1].channelOffset == 3);
    CHECK(v2Restored->maps[2].channelOffset == 5);
    CHECK(v2Restored->weightsFp16 == set.weightsFp16);

    // Reject invalid map channel range.
    auto bad = set;
    bad.maps[0].channelOffset = 8;
    CHECK_FALSE(kagami::runtime::writeTsnc(bad).has_value());
}
