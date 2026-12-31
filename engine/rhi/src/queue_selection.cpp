// SPDX-License-Identifier: Apache-2.0

#include "queue_selection.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <ranges>
#include <vector>

namespace kagami::rhi::detail {
namespace {

template <typename Predicate>
std::optional<std::uint32_t> findFamily(std::span<const QueueFamilyDesc> families,
                                        Predicate predicate) {
    for (std::size_t i = 0; i < families.size(); ++i) {
        if (families[i].queueCount > 0 && predicate(families[i])) {
            return static_cast<std::uint32_t>(i);
        }
    }
    return std::nullopt;
}

} // namespace

Result<QueueMapping> selectQueues(std::span<const QueueFamilyDesc> families) {
    const auto graphics =
        findFamily(families, [](const QueueFamilyDesc& f) { return f.graphics && f.compute; });
    if (!graphics) {
        return makeError(ErrorCode::Unsupported, "no queue family supports graphics and compute");
    }
    const auto dedicatedCompute =
        findFamily(families, [](const QueueFamilyDesc& f) { return f.compute && !f.graphics; });
    const auto transferOnly = findFamily(
        families, [](const QueueFamilyDesc& f) { return f.transfer && !f.graphics && !f.compute; });

    const std::uint32_t computeFamily = dedicatedCompute.value_or(*graphics);
    std::uint32_t transferFamily = *graphics;
    if (transferOnly) {
        transferFamily = *transferOnly;
    } else if (dedicatedCompute) {
        transferFamily = *dedicatedCompute;
    }

    // Hand out queue indices family by family. Transfer goes before compute: RADV runs the task
    // shaders of a graphics queue on the first compute queue, where they would wait for
    // asynchronous work.
    const std::array<std::uint32_t, kQueueTypeCount> assigned{*graphics, computeFamily,
                                                              transferFamily};
    std::vector<std::uint32_t> taken(families.size());
    QueueMapping mapping{};
    for (const QueueType type :
         {QueueType::Graphics, QueueType::Transfer, QueueType::AsyncCompute}) {
        const auto q = static_cast<std::size_t>(type);
        const std::uint32_t family = assigned.at(q);
        mapping.at(q) = QueueAssignment{
            .family = family, .index = std::min(taken[family]++, families[family].queueCount - 1)};
    }
    return mapping;
}

std::uint32_t queuesUsedInFamily(const QueueMapping& mapping, std::uint32_t family) {
    std::uint32_t count = 0;
    for (const QueueAssignment& assignment : mapping) {
        if (assignment.family == family) {
            count = std::max(count, assignment.index + 1);
        }
    }
    return count;
}

std::optional<PresentQueues> selectPresentQueues(std::span<const QueueFamilyDesc> families,
                                                 const QueueMapping& mapping) {
    std::vector<QueueFamilyDesc> left(families.begin(), families.end());
    const auto used = [&](std::uint32_t family) {
        return families[family].queueCount - left[family].queueCount;
    };
    for (std::uint32_t family = 0; family < left.size(); ++family) {
        left[family].queueCount -= queuesUsedInFamily(mapping, family);
    }
    const auto take = [&](auto suits) -> std::optional<QueueAssignment> {
        auto family =
            findFamily(left, [&](const QueueFamilyDesc& f) { return !f.graphics && suits(f); });
        if (!family) {
            family = findFamily(left, suits);
        }
        if (!family) {
            return std::nullopt;
        }
        const QueueAssignment queue{.family = *family, .index = used(*family)};
        --left[*family].queueCount;
        return queue;
    };
    const auto present = take([](const QueueFamilyDesc& f) { return f.compute && f.present; });
    const auto acquire =
        take([](const QueueFamilyDesc& f) { return f.transfer || f.compute || f.graphics; });
    if (!present || !acquire) {
        return std::nullopt;
    }
    return PresentQueues{.present = *present, .acquire = *acquire};
}

std::string describeMissing(std::string_view adapter, std::span<const CapabilityCheck> checks) {
    std::string missing;
    for (const CapabilityCheck& check : checks) {
        if (!check.supported) {
            missing += missing.empty() ? "" : ", ";
            missing += check.name;
        }
    }
    if (missing.empty()) {
        return missing;
    }
    std::string report(adapter);
    report += ": missing ";
    report += missing;
    return report;
}

std::optional<DisplayEncoding> selectEncoding(DisplayEncoding preferred, bool force,
                                              const EncodingSupport& support) {
    const auto supported = [&](DisplayEncoding encoding) {
        switch (encoding) {
        case DisplayEncoding::Hdr10:
            return support.hdr10;
        case DisplayEncoding::Scrgb:
            return support.scrgb;
        case DisplayEncoding::Sdr:
            return support.sdr;
        }
        return false;
    };
    if (force) {
        return supported(preferred) ? std::optional(preferred) : std::nullopt;
    }
    constexpr std::array kOrder{DisplayEncoding::Hdr10, DisplayEncoding::Scrgb,
                                DisplayEncoding::Sdr};
    for (const DisplayEncoding encoding :
         std::ranges::subrange(std::ranges::find(kOrder, preferred), kOrder.end())) {
        if (supported(encoding)) {
            return encoding;
        }
    }
    return std::nullopt;
}

} // namespace kagami::rhi::detail
