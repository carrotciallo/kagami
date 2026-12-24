// SPDX-License-Identifier: Apache-2.0
#pragma once

// The file of a pipeline cache (docs/shipping.md §5), kept apart from Vulkan for its unit test.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::rhi::detail {

/// The device and driver that a cache belongs to.
struct PipelineCacheKey {
    std::uint32_t vendorId = 0;
    std::uint32_t deviceId = 0;
    std::uint32_t driverVersion = 0;
    std::array<std::uint8_t, 16> cacheUuid{};

    friend bool operator==(const PipelineCacheKey&, const PipelineCacheKey&) = default;
};

/// `data` behind a header with the key, the size and a hash.
[[nodiscard]] std::vector<std::byte> packPipelineCache(const PipelineCacheKey& key,
                                                       std::span<const std::byte> data);

/// The data in `file`, or nothing if another driver wrote it or it is damaged: drivers check only
/// a header of their own.
[[nodiscard]] std::span<const std::byte> unpackPipelineCache(const PipelineCacheKey& key,
                                                             std::span<const std::byte> file);

} // namespace kagami::rhi::detail
