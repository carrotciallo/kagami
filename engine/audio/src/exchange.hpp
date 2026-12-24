// SPDX-License-Identifier: Apache-2.0
#pragma once

// Wait-free exchange between one producer and one consumer thread (docs/audio.md §3).

#include <kagami/core/assert.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace kagami::audio {

inline constexpr std::size_t kCacheLine = 64;

/// A queue for at most N pending items; N is a power of two that the caller never exceeds.
template <typename T, std::uint32_t N>
    requires(N > 0 && (N & (N - 1)) == 0)
class Ring {
public:
    void push(const T& item) noexcept {
        const std::array one{item};
        push(std::span<const T>(one));
    }
    /// The other side sees all of `items` or none.
    void push(std::span<const T> items) noexcept {
        const std::uint32_t tail = tail_.load(std::memory_order_relaxed);
        KAGAMI_ASSERT(tail - head_.load(std::memory_order_acquire) + items.size() <= N,
                      "a full audio queue");
        for (std::size_t i = 0; i < items.size(); ++i) {
            items_.at((tail + i) % N) = items[i];
        }
        tail_.store(tail + static_cast<std::uint32_t>(items.size()), std::memory_order_release);
    }
    [[nodiscard]] std::optional<T> pop() noexcept {
        const std::uint32_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_.load(std::memory_order_acquire)) {
            return std::nullopt;
        }
        const T item = items_.at(head % N);
        head_.store(head + 1, std::memory_order_release);
        return item;
    }

private:
    std::array<T, N> items_{};
    alignas(kCacheLine) std::atomic<std::uint32_t> head_ = 0;
    alignas(kCacheLine) std::atomic<std::uint32_t> tail_ = 0;
};

/// The latest value written, of any number of writes.
template <typename T>
class Latest {
public:
    void write(const T& value) noexcept {
        slots_.at(writing_) = value;
        writing_ = shared_.exchange(writing_ | kFresh, std::memory_order_acq_rel) & kIndex;
    }
    /// The reference stays valid until the next read().
    [[nodiscard]] const T& read() noexcept {
        if ((shared_.load(std::memory_order_relaxed) & kFresh) != 0) {
            reading_ = shared_.exchange(reading_, std::memory_order_acq_rel) & kIndex;
        }
        return slots_.at(reading_);
    }

private:
    static constexpr std::uint32_t kIndex = 3;
    static constexpr std::uint32_t kFresh = 4;
    std::array<T, 3> slots_{};
    std::uint32_t writing_ = 0;
    std::uint32_t reading_ = 1;
    std::atomic<std::uint32_t> shared_ = 2;
};

} // namespace kagami::audio
