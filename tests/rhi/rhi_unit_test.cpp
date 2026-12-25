// SPDX-License-Identifier: Apache-2.0
// GPU-free RHI tests: logical-queue mapping (Charter §7.2), the capability refusal report
// (Charter §7.1), the pipeline cache file (docs/shipping.md §5) and the POD types shared with
// Vulkan. White-box: includes Vulkan-free headers of engine/rhi/src.

#include "pipeline_cache.hpp"
#include "queue_selection.hpp"

#include <kagami/rhi/types.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <ostream> // doctest stringifies std::string_view through operator<<
#include <span>
#include <vector>

namespace rhi = kagami::rhi;
using rhi::detail::QueueFamilyDesc;

namespace {

rhi::detail::QueueAssignment at(const rhi::detail::QueueMapping& mapping, rhi::QueueType queue) {
    return mapping[static_cast<std::size_t>(queue)];
}

} // namespace

TEST_CASE("RADV layout: async compute and transfer share the compute family") {
    // Mesa RADV, no RADV_PERFTEST=transfer_queue: graphics+compute+transfer x1, compute+transfer
    // x4.
    const std::array families{
        QueueFamilyDesc{.graphics = true,
                        .compute = true,
                        .transfer = true,
                        .queueCount = 1,
                        .timestampValidBits = 64},
        QueueFamilyDesc{
            .compute = true, .transfer = true, .queueCount = 4, .timestampValidBits = 64},
    };
    const auto mapping = rhi::detail::selectQueues(families);
    REQUIRE(mapping.has_value());
    CHECK(at(*mapping, rhi::QueueType::Graphics).family == 0);
    CHECK(at(*mapping, rhi::QueueType::AsyncCompute).family == 1);
    CHECK(at(*mapping, rhi::QueueType::AsyncCompute).index == 0);
    CHECK(at(*mapping, rhi::QueueType::Transfer).family == 1);
    CHECK(at(*mapping, rhi::QueueType::Transfer).index == 1);
    CHECK(rhi::detail::queuesUsedInFamily(*mapping, 0) == 1);
    CHECK(rhi::detail::queuesUsedInFamily(*mapping, 1) == 2);
}

TEST_CASE("Dedicated transfer-only family is preferred for transfer") {
    const std::array families{
        QueueFamilyDesc{.graphics = true, .compute = true, .transfer = true, .queueCount = 16},
        QueueFamilyDesc{.transfer = true, .queueCount = 2},
        QueueFamilyDesc{.compute = true, .transfer = true, .queueCount = 8},
    };
    const auto mapping = rhi::detail::selectQueues(families);
    REQUIRE(mapping.has_value());
    CHECK(at(*mapping, rhi::QueueType::Graphics).family == 0);
    CHECK(at(*mapping, rhi::QueueType::AsyncCompute).family == 2);
    CHECK(at(*mapping, rhi::QueueType::Transfer).family == 1);
}

TEST_CASE("Single family: logical queues take distinct indices while available") {
    const std::array wide{
        QueueFamilyDesc{.graphics = true, .compute = true, .transfer = true, .queueCount = 3}};
    const auto spread = rhi::detail::selectQueues(wide);
    REQUIRE(spread.has_value());
    CHECK(at(*spread, rhi::QueueType::Graphics).index == 0);
    CHECK(at(*spread, rhi::QueueType::AsyncCompute).index == 1);
    CHECK(at(*spread, rhi::QueueType::Transfer).index == 2);

    const std::array narrow{
        QueueFamilyDesc{.graphics = true, .compute = true, .transfer = true, .queueCount = 1}};
    const auto shared = rhi::detail::selectQueues(narrow);
    REQUIRE(shared.has_value());
    for (const auto& assignment : *shared) {
        CHECK(assignment.family == 0);
        CHECK(assignment.index == 0);
    }
    CHECK(rhi::detail::queuesUsedInFamily(*shared, 0) == 1);
}

TEST_CASE("Frame generation takes queues that the engine leaves free") {
    // Radeon: compute queues for both. The video family offers nothing they need.
    const std::array radeon{
        QueueFamilyDesc{
            .graphics = true, .compute = true, .transfer = true, .present = true, .queueCount = 1},
        QueueFamilyDesc{.queueCount = 2},
        QueueFamilyDesc{.compute = true, .transfer = true, .present = true, .queueCount = 4},
    };
    const auto mapping = rhi::detail::selectQueues(radeon);
    REQUIRE(mapping.has_value());
    const auto queues =
        rhi::detail::selectPresentQueues(radeon, *mapping).value_or(rhi::detail::PresentQueues{});
    CHECK(queues.present.family == 2);
    CHECK(queues.present.index == 2);
    CHECK(queues.acquire.family == 2);
    CHECK(queues.acquire.index == 3);

    // Its compute family cannot present: the graphics family does.
    const std::array graphicsOnly{
        QueueFamilyDesc{
            .graphics = true, .compute = true, .transfer = true, .present = true, .queueCount = 16},
        QueueFamilyDesc{.compute = true, .transfer = true, .queueCount = 8},
    };
    const auto wide = rhi::detail::selectQueues(graphicsOnly);
    REQUIRE(wide.has_value());
    const auto shared = rhi::detail::selectPresentQueues(graphicsOnly, *wide)
                            .value_or(rhi::detail::PresentQueues{});
    CHECK(shared.present.family == 0);
    CHECK(shared.present.index == 1);
    CHECK(shared.acquire.family == 1);
    CHECK(shared.acquire.index == 2);

    const std::array one{QueueFamilyDesc{
        .graphics = true, .compute = true, .transfer = true, .present = true, .queueCount = 1}};
    const auto single = rhi::detail::selectQueues(one);
    REQUIRE(single.has_value());
    CHECK_FALSE(rhi::detail::selectPresentQueues(one, *single).has_value());
}

TEST_CASE("No graphics+compute family is refused") {
    const std::array families{
        QueueFamilyDesc{.graphics = true, .queueCount = 1},
        QueueFamilyDesc{.compute = true, .queueCount = 1},
    };
    const auto mapping = rhi::detail::selectQueues(families);
    REQUIRE_FALSE(mapping.has_value());
    CHECK((mapping.error().code == kagami::ErrorCode::Unsupported));
}

TEST_CASE("Refusal report lists every missing capability") {
    const std::array checks{
        rhi::detail::CapabilityCheck{"VK_KHR_ray_query", false},
        rhi::detail::CapabilityCheck{"meshShader", true},
        rhi::detail::CapabilityCheck{"timelineSemaphore", false},
    };
    CHECK(rhi::detail::describeMissing("Test GPU", checks) ==
          "Test GPU: missing VK_KHR_ray_query, timelineSemaphore");
    const std::array passing{rhi::detail::CapabilityCheck{"meshShader", true}};
    CHECK(rhi::detail::describeMissing("Test GPU", passing).empty());
}

TEST_CASE("Acceleration-structure instances pack like VkAccelerationStructureInstanceKHR") {
    const kagami::gpu::Float3x4 identity{{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}}};
    const auto instance = rhi::makeInstance(identity, 0x1234'5678'9ABC'DEF0ULL, 0xABCDEFU, 0x0FU,
                                            rhi::kInstanceForceOpaque);
    CHECK(instance.customIndexAndMask == (0xABCDEFU | (0x0FU << 24U)));
    CHECK(instance.sbtOffsetAndFlags == (rhi::kInstanceForceOpaque << 24U));
    CHECK(instance.blasAddress == 0x1234'5678'9ABC'DEF0ULL);
    CHECK(offsetof(rhi::AccelerationStructureInstance, customIndexAndMask) == 48);
    CHECK(offsetof(rhi::AccelerationStructureInstance, blasAddress) == 56);
}

TEST_CASE("Alpha-cutout instances pack force-no-opaque and their TLAS mask") {
    // VkGeometryInstanceFlagBitsKHR: FORCE_OPAQUE = 0x4, FORCE_NO_OPAQUE = 0x8.
    static_assert(rhi::kInstanceForceNoOpaque == 0x8U);
    static_assert((rhi::kInstanceForceNoOpaque & rhi::kInstanceForceOpaque) == 0U);
    const kagami::gpu::Float3x4 identity{{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}}};
    const auto instance = rhi::makeInstance(identity, 0x1000ULL, 7U, kagami::gpu::kTlasMaskOpaque,
                                            rhi::kInstanceForceNoOpaque);
    CHECK(instance.customIndexAndMask == (7U | (kagami::gpu::kTlasMaskOpaque << 24U)));
    CHECK(instance.sbtOffsetAndFlags == (rhi::kInstanceForceNoOpaque << 24U));
    // docs/rendering.md §8.3: shadow rays see opaque and transmissive instances, never blended
    // ones; every other ray sees all of them.
    static_assert(kagami::gpu::kRayMaskShadow ==
                  (kagami::gpu::kTlasMaskOpaque | kagami::gpu::kTlasMaskTransmissive));
    static_assert((kagami::gpu::kRayMaskShadow & kagami::gpu::kTlasMaskAlphaBlend) == 0U);
    static_assert((kagami::gpu::kRayMaskAll & kagami::gpu::kTlasMaskAlphaBlend) != 0U);
}

TEST_CASE("Bit-flag enums combine and test") {
    constexpr auto kUsage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst;
    static_assert(rhi::hasAny(kUsage, rhi::BufferUsage::Storage));
    static_assert(!rhi::hasAny(kUsage, rhi::BufferUsage::Index));
    CHECK(rhi::bytesPerTexel(rhi::Format::Rgba16Float) == 8);
    CHECK(rhi::bytesPerTexel(rhi::Format::Rgb32Float) == 12);
    CHECK(rhi::isDepthFormat(rhi::Format::D32Float));
    CHECK(rhi::toString(rhi::QueueType::AsyncCompute) == "async_compute");
}

TEST_CASE("Swapchain encodings fall back along HDR10, scRGB, SDR unless forced") {
    using rhi::DisplayEncoding;
    using rhi::detail::EncodingSupport;
    using rhi::detail::selectEncoding;
    const EncodingSupport all{.hdr10 = true, .scrgb = true, .sdr = true};
    const EncodingSupport noHdr10{.hdr10 = false, .scrgb = true, .sdr = true};
    const EncodingSupport sdrOnly{.hdr10 = false, .scrgb = false, .sdr = true};
    CHECK((selectEncoding(DisplayEncoding::Hdr10, false, all) == DisplayEncoding::Hdr10));
    CHECK((selectEncoding(DisplayEncoding::Hdr10, false, noHdr10) == DisplayEncoding::Scrgb));
    CHECK((selectEncoding(DisplayEncoding::Hdr10, false, sdrOnly) == DisplayEncoding::Sdr));
    CHECK((selectEncoding(DisplayEncoding::Scrgb, false, all) == DisplayEncoding::Scrgb));
    CHECK((selectEncoding(DisplayEncoding::Sdr, false, all) == DisplayEncoding::Sdr));
    CHECK_FALSE(selectEncoding(DisplayEncoding::Hdr10, false, EncodingSupport{}).has_value());
    CHECK((selectEncoding(DisplayEncoding::Scrgb, true, all) == DisplayEncoding::Scrgb));
    CHECK_FALSE(selectEncoding(DisplayEncoding::Hdr10, true, noHdr10).has_value());
    CHECK_FALSE(selectEncoding(DisplayEncoding::Scrgb, true, sdrOnly).has_value());
}

TEST_CASE("A pipeline cache file is read back only whole and by the driver that wrote it") {
    using rhi::detail::packPipelineCache;
    using rhi::detail::PipelineCacheKey;
    using rhi::detail::unpackPipelineCache;
    const PipelineCacheKey key{
        .vendorId = 0x1002, .deviceId = 0x744C, .driverVersion = 7, .cacheUuid = {1, 2, 3}};
    const std::array data{std::byte{10}, std::byte{20}, std::byte{30}, std::byte{40}};
    const std::vector<std::byte> file = packPipelineCache(key, data);
    CHECK(std::ranges::equal(unpackPipelineCache(key, file), data));

    PipelineCacheKey other = key;
    other.driverVersion = 8;
    CHECK(unpackPipelineCache(other, file).empty());
    other = key;
    other.cacheUuid.back() = 1;
    CHECK(unpackPipelineCache(other, file).empty());

    for (std::size_t size = 0; size < file.size(); ++size) {
        CAPTURE(size);
        CHECK(unpackPipelineCache(key, std::span(file).first(size)).empty());
        std::vector<std::byte> damaged = file;
        damaged.at(size) ^= std::byte{1};
        CHECK(unpackPipelineCache(key, damaged).empty());
    }
    std::vector<std::byte> longer(file.size() + 1);
    std::ranges::copy(file, longer.begin());
    CHECK(unpackPipelineCache(key, longer).empty());
}
