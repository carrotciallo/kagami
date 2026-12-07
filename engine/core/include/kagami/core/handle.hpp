// SPDX-License-Identifier: Apache-2.0
#pragma once

// Generational handles (AGENTS.md §1.3): cross-module APIs refer to objects by Handle<Tag>
// instead of pointers. A handle stays a 64-bit value; a stale handle (its slot was released
// and reused) is detected by a generation mismatch instead of aliasing the new object.

#include <kagami/core/assert.hpp>
#include <kagami/core/error.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace kagami {

template <typename Tag>
class Handle {
public:
    constexpr Handle() noexcept = default;

    /// Generation 0 is reserved for the invalid (default-constructed) handle.
    [[nodiscard]] static constexpr Handle fromParts(std::uint32_t index,
                                                    std::uint32_t generation) noexcept {
        Handle handle;
        handle.index_ = index;
        handle.generation_ = generation;
        return handle;
    }

    [[nodiscard]] constexpr bool isValid() const noexcept { return generation_ != 0; }
    [[nodiscard]] constexpr std::uint32_t index() const noexcept { return index_; }
    [[nodiscard]] constexpr std::uint32_t generation() const noexcept { return generation_; }
    [[nodiscard]] constexpr std::uint64_t packed() const noexcept {
        return (std::uint64_t{generation_} << 32U) | index_;
    }

    friend constexpr bool operator==(Handle, Handle) noexcept = default;

private:
    std::uint32_t index_ = 0;
    std::uint32_t generation_ = 0;
};

/// Fixed-capacity slot map owning values of T, addressed by Handle<Tag>.
/// Storage is reserved at construction, so insert/remove never allocate.
template <typename T, typename Tag = T>
class HandlePool {
public:
    using HandleType = Handle<Tag>;

    explicit HandlePool(std::uint32_t capacity) : slots_(capacity) {
        KAGAMI_ASSERT(capacity > 0, "HandlePool capacity must be positive");
        for (std::uint32_t i = 0; i < capacity; ++i) {
            slots_[i].nextFree = i + 1;
        }
    }

    template <typename... Args>
    [[nodiscard]] Result<HandleType> emplace(Args&&... args) {
        if (freeHead_ >= slots_.size()) {
            return makeError(ErrorCode::OutOfMemory, "HandlePool is full");
        }
        const std::uint32_t index = freeHead_;
        Slot& slot = slots_[index];
        slot.value.emplace(std::forward<Args>(args)...);
        freeHead_ = slot.nextFree; // only after construction succeeded
        ++size_;
        return HandleType::fromParts(index, slot.generation);
    }

    /// Destroys the value and invalidates every handle to it. Returns false for stale handles.
    bool remove(HandleType handle) noexcept {
        Slot* slot = find(handle);
        if (slot == nullptr) {
            return false;
        }
        slot->value.reset();
        // Skip generation 0 on wrap-around so the slot never produces an invalid-looking handle.
        slot->generation = slot->generation == UINT32_MAX ? 1U : slot->generation + 1U;
        slot->nextFree = freeHead_;
        freeHead_ = handle.index();
        --size_;
        return true;
    }

    /// Returns the value, or nullptr for stale/invalid handles. Constness follows the pool.
    template <typename Self>
    [[nodiscard]] auto* get(this Self& self, HandleType handle) noexcept {
        auto* slot = self.find(handle);
        return slot != nullptr && slot->value.has_value() ? &*slot->value : nullptr;
    }

    [[nodiscard]] bool contains(HandleType handle) const noexcept { return get(handle) != nullptr; }

    /// Calls fn(handle, value) for every live value, in slot order. fn must not insert or
    /// remove; collect handles first to remove while iterating.
    template <typename Self, typename Fn>
    void forEach(this Self& self, const Fn& fn) {
        for (std::uint32_t i = 0; i < self.slots_.size(); ++i) {
            auto& slot = self.slots_[i];
            if (slot.value.has_value()) {
                fn(HandleType::fromParts(i, slot.generation), *slot.value);
            }
        }
    }
    [[nodiscard]] std::uint32_t size() const noexcept { return size_; }
    [[nodiscard]] std::uint32_t capacity() const noexcept {
        return static_cast<std::uint32_t>(slots_.size());
    }

private:
    struct Slot {
        std::optional<T> value;
        std::uint32_t generation = 1;
        std::uint32_t nextFree = 0;
    };

    template <typename Self>
    [[nodiscard]] auto* find(this Self& self, HandleType handle) noexcept {
        using SlotPtr = decltype(&self.slots_[0]);
        if (!handle.isValid() || handle.index() >= self.slots_.size()) {
            return SlotPtr{nullptr};
        }
        auto& slot = self.slots_[handle.index()];
        if (slot.generation != handle.generation() || !slot.value.has_value()) {
            return SlotPtr{nullptr};
        }
        return &slot;
    }

    std::vector<Slot> slots_;
    std::uint32_t freeHead_ = 0;
    std::uint32_t size_ = 0;
};

} // namespace kagami

template <typename Tag>
struct std::hash<kagami::Handle<Tag>> {
    std::size_t operator()(kagami::Handle<Tag> handle) const noexcept {
        return std::hash<std::uint64_t>{}(handle.packed());
    }
};
