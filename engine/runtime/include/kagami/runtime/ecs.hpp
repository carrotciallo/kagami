// SPDX-License-Identifier: Apache-2.0
#pragma once

// Archetype ECS storage (Charter §19.1, docs/data_model.md §2). Entities with the same set of
// components share an archetype whose 16 KiB chunks hold them structure-of-arrays: an entity
// column, then one column per component. Components are the schema types of
// kagami/runtime/components.hpp (trivially copyable), so moving rows is a byte copy and a
// Registry copy is a complete, byte-identical snapshot.
//
// Determinism: entity indices are reused LIFO; iteration follows archetype creation order, then
// chunk and row; removal swaps the last row into the hole. The same sequence of operations
// therefore always produces the same layout, iteration order and state hash.

#include <kagami/core/assert.hpp>
#include <kagami/core/binary_io.hpp>
#include <kagami/core/error.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/entity.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace kagami::runtime {

inline constexpr std::uint32_t kComponentCount = static_cast<std::uint32_t>(kComponents.size());
inline constexpr std::uint32_t kResourceCount = static_cast<std::uint32_t>(kResources.size());

/// Bit `kComponentId<T>` per component type.
using ComponentMask = std::uint64_t;
static_assert(kComponentCount <= 64, "ComponentMask holds at most 64 component types");

template <typename... T>
[[nodiscard]] consteval ComponentMask componentMask() noexcept {
    static_assert(((kComponentId<std::remove_const_t<T>> != kNoTypeId) && ...),
                  "not a schema component");
    return (ComponentMask{0} | ... | (ComponentMask{1} << kComponentId<std::remove_const_t<T>>));
}

/// One chunk of an archetype as seen by iteration.
struct ChunkRef {
    std::uint32_t archetype = 0;
    std::uint32_t chunk = 0;
};

class Registry {
public:
    static constexpr std::size_t kChunkBytes = std::size_t{16} * 1024;

    Registry();

    /// Creates an entity with default-constructed `components`.
    [[nodiscard]] Entity create(ComponentMask components = 0);
    /// Destroys a live entity; false for stale or invalid handles.
    bool destroy(Entity entity);
    [[nodiscard]] bool alive(Entity entity) const noexcept;
    [[nodiscard]] ComponentMask mask(Entity entity) const noexcept;
    [[nodiscard]] std::uint32_t size() const noexcept { return liveCount_; }
    /// Slots ever created, live or free: what a walk over entities() visits.
    [[nodiscard]] std::uint32_t slotCount() const noexcept {
        return static_cast<std::uint32_t>(slots_.size());
    }
    /// Index the next create() takes (the free list is LIFO).
    [[nodiscard]] std::uint32_t nextIndex() const noexcept {
        return freeList_.empty() ? static_cast<std::uint32_t>(slots_.size()) : freeList_.back();
    }
    /// Makes create() take the free indices in ascending order.
    void sortFree();
    /// What create() will return after `count` other calls, with no destroy() in between.
    [[nodiscard]] Entity upcoming(std::uint32_t count) const noexcept;
    /// Live entity at `index` (e.g. a GPU pick result), or an invalid handle.
    [[nodiscard]] Entity entityAt(std::uint32_t index) const noexcept;
    /// Live entities in index order (the canonical order), as a non-allocating view. create()
    /// invalidates it; copy it into a vector for a snapshot.
    [[nodiscard]] auto entities() const {
        return std::views::iota(std::uint32_t{0}, static_cast<std::uint32_t>(slots_.size())) |
               std::views::filter([this](std::uint32_t index) { return slots_[index].alive; }) |
               std::views::transform([this](std::uint32_t index) {
                   return Entity::fromParts(index, slots_[index].generation);
               });
    }

    /// Component storage by schema id; nullptr when absent or the entity is not alive.
    [[nodiscard]] void* component(Entity entity, std::uint32_t id) noexcept;
    [[nodiscard]] const void* component(Entity entity, std::uint32_t id) const noexcept;
    /// Adds a default-constructed component (keeps an existing one) and returns its storage.
    void* add(Entity entity, std::uint32_t id);
    /// Removes a component; false when absent.
    bool remove(Entity entity, std::uint32_t id);

    template <typename T>
    [[nodiscard]] T* get(Entity entity) noexcept {
        return static_cast<T*>(component(entity, kComponentId<T>));
    }
    template <typename T>
    [[nodiscard]] const T* get(Entity entity) const noexcept {
        return static_cast<const T*>(component(entity, kComponentId<T>));
    }
    template <typename T>
    T& set(Entity entity, const T& value) {
        T* stored = static_cast<T*>(add(entity, kComponentId<T>));
        *stored = value;
        return *stored;
    }
    template <typename T>
    bool remove(Entity entity) {
        return remove(entity, kComponentId<T>);
    }

    [[nodiscard]] void* resource(std::uint32_t id) noexcept;
    [[nodiscard]] const void* resource(std::uint32_t id) const noexcept;
    template <typename T>
    [[nodiscard]] T& resource() noexcept {
        return *static_cast<T*>(resource(kResourceId<T>));
    }
    template <typename T>
    [[nodiscard]] const T& resource() const noexcept {
        return *static_cast<const T*>(resource(kResourceId<T>));
    }

    /// Number of chunks of every archetype containing all of `required`.
    [[nodiscard]] std::uint32_t chunkCount(ComponentMask required) const noexcept;
    /// Calls `f(ChunkRef)` for matching chunks [begin, end) in iteration order (archetype
    /// creation order, then chunk) without allocating; each() and parallel ranges use it.
    template <typename F>
    void forChunks(ComponentMask required, std::uint32_t begin, std::uint32_t end,
                   const F& f) const {
        std::uint32_t first = 0; // Matching-chunk index of the archetype's chunk 0.
        for (std::uint32_t a = 0; a < archetypes_.size() && first < end; ++a) {
            if ((archetypes_[a].mask & required) != required) {
                continue;
            }
            const auto count = static_cast<std::uint32_t>(archetypes_[a].chunks.size());
            for (std::uint32_t c = begin > first ? begin - first : 0; c < count && first + c < end;
                 ++c) {
                f(ChunkRef{.archetype = a, .chunk = c});
            }
            first += count;
        }
    }
    [[nodiscard]] std::span<const Entity> chunkEntities(ChunkRef ref) const noexcept;
    template <typename T>
    [[nodiscard]] std::span<T> column(ChunkRef ref) noexcept {
        using Stored = std::remove_const_t<T>;
        // Chunk bytes hold Stored objects placed by construct() or byte copies of them.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): see above
        T* const first = reinterpret_cast<T*>(columnBytes(ref, kComponentId<Stored>));
        return {first, chunkEntities(ref).size()};
    }

    template <typename T>
        requires std::is_const_v<T>
    [[nodiscard]] std::span<T> column(ChunkRef ref) const noexcept {
        const std::byte* const bytes = columnBytes(ref, kComponentId<std::remove_const_t<T>>);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): as above
        T* const first = reinterpret_cast<T*>(bytes);
        return {first, chunkEntities(ref).size()};
    }

    /// Calls `f(Entity, T&...)` for every entity having all `T`, in iteration order. The `T` of a
    /// const registry are const.
    template <typename... T, typename F>
    void each(this auto& self, const F& f) {
        self.forChunks(componentMask<T...>(), 0, UINT32_MAX, [&](ChunkRef ref) {
            const std::span<const Entity> entities = self.chunkEntities(ref);
            const std::tuple<std::span<T>...> columns{self.template column<T>(ref)...};
            for (std::size_t row = 0; row < entities.size(); ++row) {
                std::apply([&](auto&... column) { f(entities[row], column[row]...); }, columns);
            }
        });
    }

    /// Canonical stream: slot table and free list, resources in schema order, then each live
    /// entity in index order with its component mask and generated serializations.
    void writeCanonical(BinaryWriter& out) const;
    /// XXH3-64 of writeCanonical(): independent of chunk placement.
    [[nodiscard]] std::uint64_t stateHash() const;
    /// Rebuilds a registry from writeCanonical() output: same entity handles, free list and
    /// component values (chunks are laid out in index order). Fails on malformed input.
    [[nodiscard]] static Result<Registry> readCanonical(BinaryReader& in);

private:
    struct Chunk {
        std::vector<std::byte> bytes;
        std::uint32_t count = 0;
    };
    struct Archetype {
        ComponentMask mask = 0;
        std::uint32_t capacity = 0;
        std::uint32_t chunkBytes = 0;                         ///< Laid-out size of one chunk.
        std::array<std::uint32_t, kComponentCount> offsets{}; ///< Column byte offsets.
        std::vector<Chunk> chunks;
    };
    struct Slot {
        std::uint32_t generation = 1;
        std::uint32_t archetype = 0;
        std::uint32_t chunk = 0;
        std::uint32_t row = 0;
        bool alive = false;
    };

    [[nodiscard]] const Slot* liveSlot(Entity entity) const noexcept;
    [[nodiscard]] std::uint32_t archetypeFor(ComponentMask mask);
    /// Appends a row with default-constructed components; returns {chunk, row}.
    std::pair<std::uint32_t, std::uint32_t> appendRow(std::uint32_t archetype, Entity entity);
    /// Swap-removes a row, fixing the slot of the entity moved into it.
    void eraseRow(std::uint32_t archetype, std::uint32_t chunk, std::uint32_t row);
    /// Moves an entity to `mask`'s archetype, keeping shared components.
    void move(Entity entity, ComponentMask mask);
    [[nodiscard]] std::byte* columnBytes(ChunkRef ref, std::uint32_t id) noexcept;
    [[nodiscard]] const std::byte* columnBytes(ChunkRef ref, std::uint32_t id) const noexcept;
    [[nodiscard]] std::byte* cell(std::uint32_t archetype, std::uint32_t chunk, std::uint32_t row,
                                  std::uint32_t id) noexcept;

    std::vector<Archetype> archetypes_;
    std::vector<Slot> slots_;
    std::vector<std::uint32_t> freeList_; ///< LIFO
    std::uint32_t liveCount_ = 0;
    std::vector<std::byte> resources_;
    std::array<std::uint32_t, kResourceCount> resourceOffsets_{};
};

} // namespace kagami::runtime
