// SPDX-License-Identifier: Apache-2.0
#pragma once

// Vulkan-free device-selection logic, kept separate so it is unit-testable without a GPU:
// logical-queue mapping (Charter §7.2), the capability refusal report (Charter §7.1) and the
// swapchain encoding choice (docs/rendering.md §10.1).

#include <kagami/core/error.hpp>
#include <kagami/rhi/types.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace kagami::rhi::detail {

struct QueueFamilyDesc {
    bool graphics = false;
    bool compute = false;
    bool transfer = false;
    bool present = false; ///< Only needed by selectPresentQueues().
    std::uint32_t queueCount = 0;
    std::uint32_t timestampValidBits = 0;
};

struct QueueAssignment {
    std::uint32_t family = 0;
    std::uint32_t index = 0;
};

using QueueMapping = std::array<QueueAssignment, kQueueTypeCount>;

/// Maps the logical queues onto families (Charter §7.2):
///   graphics      -> the first graphics+compute family;
///   async_compute -> a compute family without graphics, else the graphics family;
///   transfer      -> a transfer-only family, else a compute family without graphics, else the
///                    graphics family.
/// Within a family, logical queues take distinct queue indices while the family has them and
/// share the last one otherwise. Fails when no graphics+compute family exists.
[[nodiscard]] Result<QueueMapping> selectQueues(std::span<const QueueFamilyDesc> families);

/// Number of queues to create in `family` for `mapping`.
[[nodiscard]] std::uint32_t queuesUsedInFamily(const QueueMapping& mapping, std::uint32_t family);

/// Two more queues, for a library that presents from its own threads (frame generation).
struct PresentQueues {
    QueueAssignment present; ///< Copies and presents images: compute, the wider supported kind.
    QueueAssignment acquire; ///< Only signals semaphores.
};

/// Queues that `mapping` leaves free, or nullopt. Both prefer families without graphics.
[[nodiscard]] std::optional<PresentQueues>
selectPresentQueues(std::span<const QueueFamilyDesc> families, const QueueMapping& mapping);

struct CapabilityCheck {
    std::string_view name;
    bool supported = false;
};

/// Empty when every check passes; otherwise "<adapter>: missing a, b, c".
[[nodiscard]] std::string describeMissing(std::string_view adapter,
                                          std::span<const CapabilityCheck> checks);

/// Which encodings a surface offers a supported format for.
struct EncodingSupport {
    bool hdr10 = false;
    bool scrgb = false;
    bool sdr = false;
};

/// The first encoding the surface supports, walking HDR10, scRGB, SDR from `preferred` down
/// (docs/rendering.md §10.1). With `force`, `preferred` or nothing.
[[nodiscard]] std::optional<DisplayEncoding> selectEncoding(DisplayEncoding preferred, bool force,
                                                            const EncodingSupport& support);

} // namespace kagami::rhi::detail
