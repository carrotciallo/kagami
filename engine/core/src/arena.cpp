// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/arena.hpp>
#include <kagami/core/assert.hpp>

#include <bit>
#include <cstdint>
#include <span>

#ifdef __SANITIZE_ADDRESS__
#define KAGAMI_ASAN 1
#elifdef __has_feature
#if __has_feature(address_sanitizer)
#define KAGAMI_ASAN 1
#endif
#endif

#ifdef KAGAMI_ASAN
#include <sanitizer/asan_interface.h>
#endif

namespace kagami {

namespace {

// NOLINTNEXTLINE(misc-const-correctness): the ASan interface takes non-const pointers
void poison([[maybe_unused]] std::byte* begin, [[maybe_unused]] std::size_t size) noexcept {
#ifdef KAGAMI_ASAN
    ASAN_POISON_MEMORY_REGION(begin, size);
#endif
}

// NOLINTNEXTLINE(misc-const-correctness): the ASan interface takes non-const pointers
void unpoison([[maybe_unused]] std::byte* begin, [[maybe_unused]] std::size_t size) noexcept {
#ifdef KAGAMI_ASAN
    ASAN_UNPOISON_MEMORY_REGION(begin, size);
#endif
}

} // namespace

LinearArena::LinearArena(std::size_t capacityBytes)
    : block_(static_cast<std::byte*>(::operator new(capacityBytes == 0 ? 1 : capacityBytes,
                                                    std::align_val_t{kBlockAlignment}))),
      capacity_(capacityBytes) {
    poison(block_.get(), capacity_);
}

LinearArena::~LinearArena() {
    if (block_) {
        unpoison(block_.get(), capacity_);
    }
}

LinearArena::LinearArena(LinearArena&& other) noexcept
    : block_(std::move(other.block_)), capacity_(std::exchange(other.capacity_, 0)),
      offset_(std::exchange(other.offset_, 0)) {}

LinearArena& LinearArena::operator=(LinearArena&& other) noexcept {
    if (this != &other) {
        if (block_) {
            unpoison(block_.get(), capacity_);
        }
        block_ = std::move(other.block_);
        capacity_ = std::exchange(other.capacity_, 0);
        offset_ = std::exchange(other.offset_, 0);
    }
    return *this;
}

void* LinearArena::allocate(std::size_t size, std::size_t alignment) noexcept {
    KAGAMI_ASSERT(std::has_single_bit(alignment) && alignment <= kBlockAlignment,
                  "arena alignment must be a power of two no larger than the block alignment");
    const std::size_t aligned = (offset_ + alignment - 1) & ~(alignment - 1);
    if (aligned > capacity_ || size > capacity_ - aligned) {
        return nullptr;
    }
    const std::span<std::byte> slice = std::span(block_.get(), capacity_).subspan(aligned, size);
    unpoison(slice.data(), slice.size());
    offset_ = aligned + size;
    return slice.data();
}

void LinearArena::rewind(Marker marker) noexcept {
    KAGAMI_ASSERT(marker.offset <= offset_, "arena rewind marker is ahead of the current offset");
    const std::span<std::byte> tail =
        std::span(block_.get(), capacity_).subspan(marker.offset, offset_ - marker.offset);
    poison(tail.data(), tail.size());
    offset_ = marker.offset;
}

} // namespace kagami
