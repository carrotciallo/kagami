// SPDX-License-Identifier: Apache-2.0
#pragma once

// Linear (bump) arena for per-frame and per-task scratch memory (AGENTS.md §4.5: hot paths
// allocate from core arenas, not global new/malloc).
//
// The backing block is reserved once at construction. Allocation is a pointer bump; memory is
// released only by rewind() or reset(). Only trivially destructible objects may be created in
// an arena because destructors are never run. Under AddressSanitizer the unused tail is
// poisoned, so reads past an allocation or use after rewind are reported.

#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace kagami {

class LinearArena {
public:
    /// Marks a position that rewind() can return to.
    struct Marker {
        std::size_t offset = 0;
    };

    static constexpr std::size_t kBlockAlignment = 64;

    explicit LinearArena(std::size_t capacityBytes);
    ~LinearArena();

    LinearArena(const LinearArena&) = delete;
    LinearArena& operator=(const LinearArena&) = delete;
    LinearArena(LinearArena&& other) noexcept;
    LinearArena& operator=(LinearArena&& other) noexcept;

    /// Returns `size` bytes aligned to `alignment` (a power of two, at most kBlockAlignment),
    /// or nullptr when the arena is exhausted.
    [[nodiscard]] void* allocate(std::size_t size, std::size_t alignment) noexcept;

    /// Uninitialized storage for `count` objects of T, or nullptr when exhausted.
    template <typename T>
        requires(std::is_trivially_destructible_v<T> && alignof(T) <= kBlockAlignment)
    [[nodiscard]] T* allocateArray(std::size_t count) noexcept {
        if (count > static_cast<std::size_t>(-1) / sizeof(T)) {
            return nullptr;
        }
        return static_cast<T*>(allocate(count * sizeof(T), alignof(T)));
    }

    /// Constructs a T in the arena, or returns nullptr when exhausted.
    template <typename T, typename... Args>
        requires(std::is_trivially_destructible_v<T> && alignof(T) <= kBlockAlignment)
    [[nodiscard]] T* create(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>) {
        void* storage = allocate(sizeof(T), alignof(T));
        if (storage == nullptr) {
            return nullptr;
        }
        // The arena owns the storage; callers receive a non-owning pointer.
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
        return ::new (storage) T(std::forward<Args>(args)...);
    }

    [[nodiscard]] Marker mark() const noexcept { return Marker{offset_}; }
    /// Releases everything allocated after `marker`.
    void rewind(Marker marker) noexcept;
    void reset() noexcept { rewind(Marker{}); }

    [[nodiscard]] std::size_t used() const noexcept { return offset_; }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

private:
    struct BlockDeleter {
        void operator()(std::byte* block) const noexcept {
            ::operator delete(block, std::align_val_t{kBlockAlignment});
        }
    };

    std::unique_ptr<std::byte, BlockDeleter> block_;
    std::size_t capacity_ = 0;
    std::size_t offset_ = 0;
};

} // namespace kagami
