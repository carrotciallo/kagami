// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

namespace kagami::audio::test {

/// Counts the allocations and mutex locks of the calling thread while it lives. The counts need the
/// interposed functions of realtime_probe.cpp: glibc without sanitizers, which interpose the same.
class RealtimeProbe {
public:
    RealtimeProbe() noexcept;
    ~RealtimeProbe();
    RealtimeProbe(const RealtimeProbe&) = delete;
    RealtimeProbe& operator=(const RealtimeProbe&) = delete;
    RealtimeProbe(RealtimeProbe&&) = delete;
    RealtimeProbe& operator=(RealtimeProbe&&) = delete;

    [[nodiscard]] static bool supported() noexcept;
    /// Of the latest probe of this thread.
    [[nodiscard]] static std::uint32_t calls() noexcept;
};

} // namespace kagami::audio::test
