// SPDX-License-Identifier: Apache-2.0
#include "pipeline_cache.hpp"

#include "device_impl.hpp"

#include <kagami/core/hash.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <cstring>
#include <format>
#include <type_traits>
#include <utility>

namespace kagami::rhi {
namespace detail {
namespace {

struct FileHeader {
    std::uint32_t magic = 0x4350474BU; ///< "KGPC"
    std::uint32_t version = 1;
    PipelineCacheKey key;
    std::uint32_t reserved = 0;
    std::uint64_t size = 0; ///< Of the data behind the header.
    std::uint64_t hash = 0; ///< hash64() of the data.

    friend bool operator==(const FileHeader&, const FileHeader&) = default;
};
static_assert(sizeof(FileHeader) == 56 && std::is_trivially_copyable_v<FileHeader>);

[[nodiscard]] FileHeader headerOf(const PipelineCacheKey& key, std::span<const std::byte> data) {
    return {.key = key, .size = data.size(), .hash = hash64(data)};
}

} // namespace

std::vector<std::byte> packPipelineCache(const PipelineCacheKey& key,
                                         std::span<const std::byte> data) {
    const FileHeader header = headerOf(key, data);
    std::vector<std::byte> file(sizeof(header) + data.size());
    std::memcpy(file.data(), &header, sizeof(header));
    std::ranges::copy(data, file.begin() + sizeof(header));
    return file;
}

std::span<const std::byte> unpackPipelineCache(const PipelineCacheKey& key,
                                               std::span<const std::byte> file) {
    FileHeader header;
    if (file.size() < sizeof(header)) {
        return {};
    }
    std::memcpy(&header, file.data(), sizeof(header));
    const std::span<const std::byte> data = file.subspan(sizeof(header));
    return header == headerOf(key, data) ? data : std::span<const std::byte>{};
}

} // namespace detail

namespace {

[[nodiscard]] detail::PipelineCacheKey keyOf(const VkPhysicalDeviceProperties& device) {
    detail::PipelineCacheKey key{.vendorId = device.vendorID,
                                 .deviceId = device.deviceID,
                                 .driverVersion = device.driverVersion};
    static_assert(sizeof(device.pipelineCacheUUID) == sizeof(key.cacheUuid));
    std::ranges::copy(device.pipelineCacheUUID, key.cacheUuid.begin());
    return key;
}

} // namespace

Result<void> Device::Impl::loadPipelineCache() {
    std::vector<std::byte> file;
    std::span<const std::byte> initial;
    if (!pipelineCachePath.empty()) {
        if (auto bytes = platform::readFile(pipelineCachePath)) {
            file = std::move(*bytes);
            initial = detail::unpackPipelineCache(keyOf(properties.properties), file);
            if (initial.empty()) {
                logInfo("rhi: pipeline cache '{}' is of another driver or damaged",
                        pipelineCachePath);
            }
        }
    }
    pipelineCacheLoaded = !initial.empty();
    const VkPipelineCacheCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = initial.size(),
        .pInitialData = initial.empty() ? nullptr : initial.data(),
    };
    if (const VkResult result = vkCreatePipelineCache(device, &info, nullptr, &pipelineCache);
        result != VK_SUCCESS) {
        return std::unexpected(vk::makeVkError(result, "vkCreatePipelineCache"));
    }
    return {};
}

void Device::Impl::countPipeline(const VkPipelineCreationFeedback& feedback) {
    constexpr VkPipelineCreationFeedbackFlags kHit =
        VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT |
        VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT;
    const bool hit = (feedback.flags & kHit) == kHit;
    pipelinesBuilt.fetch_add(1, std::memory_order_relaxed);
    pipelineCacheHits.fetch_add(hit ? 1 : 0, std::memory_order_relaxed);
    if (!hit || !pipelineCacheLoaded) {
        pipelineCacheChanged.store(true, std::memory_order_release);
    }
}

PipelineCacheStats Device::pipelineCacheStats() const noexcept {
    return {.built = impl_->pipelinesBuilt.load(std::memory_order_relaxed),
            .hits = impl_->pipelineCacheHits.load(std::memory_order_relaxed)};
}

Result<void> Device::savePipelineCache() {
    Impl& d = *impl_;
    if (auto lost = d.lostError()) {
        return std::unexpected(*lost);
    }
    if (d.pipelineCachePath.empty()) {
        return makeError(ErrorCode::InvalidArgument, "no pipeline cache path configured");
    }
    if (!d.pipelineCacheChanged.exchange(false, std::memory_order_acquire)) {
        return {};
    }
    std::size_t size = 0;
    if (const VkResult result = vkGetPipelineCacheData(d.device, d.pipelineCache, &size, nullptr);
        result != VK_SUCCESS) {
        return std::unexpected(d.fail(result, "vkGetPipelineCacheData"));
    }
    std::vector<std::byte> data(size);
    if (const VkResult result =
            vkGetPipelineCacheData(d.device, d.pipelineCache, &size, data.data());
        result != VK_SUCCESS && result != VK_INCOMPLETE) {
        return std::unexpected(d.fail(result, "vkGetPipelineCacheData"));
    }
    data.resize(size);
    return platform::writeFileAtomic(
               d.pipelineCachePath, detail::packPipelineCache(keyOf(d.properties.properties), data))
        .transform_error([&](const Error& error) {
            return Error{.code = error.code,
                         .message = std::format("cannot write pipeline cache '{}': {}",
                                                d.pipelineCachePath, error.message)};
        });
}

} // namespace kagami::rhi
