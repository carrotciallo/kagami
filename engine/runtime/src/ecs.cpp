// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/hash.hpp>
#include <kagami/runtime/ecs.hpp>

#include <algorithm>
#include <bit>
#include <cstring>

namespace kagami::runtime {
namespace {

[[nodiscard]] constexpr std::uint32_t alignUp(std::uint32_t value,
                                              std::uint32_t alignment) noexcept {
    return (value + alignment - 1) / alignment * alignment;
}

[[nodiscard]] bool has(ComponentMask mask, std::uint32_t id) noexcept {
    return ((mask >> id) & 1U) != 0;
}

/// Lays out an archetype's columns for `capacity` rows; returns the chunk size in bytes.
std::uint32_t layout(ComponentMask mask, std::uint32_t capacity,
                     std::array<std::uint32_t, kComponentCount>& offsets) {
    auto offset = static_cast<std::uint32_t>(sizeof(Entity)) * capacity;
    for (std::uint32_t id = 0; id < kComponentCount; ++id) {
        if (!has(mask, id)) {
            continue;
        }
        const reflect::TypeInfo& info = *kComponents[id].info;
        offset = alignUp(offset, info.alignment);
        offsets[id] = offset;
        offset += info.size * capacity;
    }
    return offset;
}

} // namespace

Registry::Registry() {
    std::uint32_t offset = 0;
    for (std::uint32_t id = 0; id < kResourceCount; ++id) {
        const reflect::TypeInfo& info = *kResources[id].info;
        offset = alignUp(offset, info.alignment);
        resourceOffsets_[id] = offset;
        offset += info.size;
    }
    resources_.resize(offset);
    for (std::uint32_t id = 0; id < kResourceCount; ++id) {
        kResources[id].construct(resource(id));
    }
}

const Registry::Slot* Registry::liveSlot(Entity entity) const noexcept {
    if (entity.index() >= slots_.size()) {
        return nullptr;
    }
    const Slot& slot = slots_[entity.index()];
    return slot.alive && slot.generation == entity.generation() ? &slot : nullptr;
}

std::uint32_t Registry::archetypeFor(ComponentMask mask) {
    const auto it = std::ranges::find(archetypes_, mask, &Archetype::mask);
    if (it != archetypes_.end()) {
        return static_cast<std::uint32_t>(it - archetypes_.begin());
    }
    Archetype archetype{.mask = mask};
    std::uint32_t rowBytes = sizeof(Entity);
    for (std::uint32_t id = 0; id < kComponentCount; ++id) {
        rowBytes += has(mask, id) ? kComponents[id].info->size : 0;
    }
    std::uint32_t capacity = std::max<std::uint32_t>(1, kChunkBytes / rowBytes);
    while (capacity > 1 && layout(mask, capacity, archetype.offsets) > kChunkBytes) {
        --capacity;
    }
    archetype.chunkBytes = layout(mask, capacity, archetype.offsets);
    archetype.capacity = capacity;
    archetypes_.push_back(std::move(archetype));
    return static_cast<std::uint32_t>(archetypes_.size() - 1);
}

std::byte* Registry::cell(std::uint32_t archetype, std::uint32_t chunk, std::uint32_t row,
                          std::uint32_t id) noexcept {
    Archetype& a = archetypes_[archetype];
    const std::uint32_t offset = a.offsets[id] + (kComponents[id].info->size * row);
    return std::span(a.chunks[chunk].bytes).subspan(offset).data();
}

std::byte* Registry::columnBytes(ChunkRef ref, std::uint32_t id) noexcept {
    return cell(ref.archetype, ref.chunk, 0, id);
}

const std::byte* Registry::columnBytes(ChunkRef ref, std::uint32_t id) const noexcept {
    const Archetype& a = archetypes_[ref.archetype];
    return std::span(a.chunks[ref.chunk].bytes).subspan(a.offsets[id]).data();
}

std::span<const Entity> Registry::chunkEntities(ChunkRef ref) const noexcept {
    const Chunk& chunk = archetypes_[ref.archetype].chunks[ref.chunk];
    // The first column holds Entity values written by appendRow()/eraseRow().
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): see above
    const auto* const first = reinterpret_cast<const Entity*>(chunk.bytes.data());
    return {first, chunk.count};
}

std::pair<std::uint32_t, std::uint32_t> Registry::appendRow(std::uint32_t archetype,
                                                            Entity entity) {
    Archetype& a = archetypes_[archetype];
    if (a.chunks.empty() || a.chunks.back().count == a.capacity) {
        a.chunks.push_back(Chunk{.bytes = std::vector<std::byte>(a.chunkBytes), .count = 0});
    }
    const auto chunk = static_cast<std::uint32_t>(a.chunks.size() - 1);
    const std::uint32_t row = a.chunks.back().count++;
    std::memcpy(std::span(a.chunks.back().bytes).subspan(sizeof(Entity) * row).data(), &entity,
                sizeof(Entity));
    for (std::uint32_t id = 0; id < kComponentCount; ++id) {
        if (has(a.mask, id)) {
            kComponents[id].construct(cell(archetype, chunk, row, id));
        }
    }
    return {chunk, row};
}

void Registry::eraseRow(std::uint32_t archetype, std::uint32_t chunk, std::uint32_t row) {
    Archetype& a = archetypes_[archetype];
    const auto lastChunk = static_cast<std::uint32_t>(a.chunks.size() - 1);
    const std::uint32_t lastRow = a.chunks[lastChunk].count - 1;
    if (chunk != lastChunk || row != lastRow) {
        Entity moved;
        std::memcpy(&moved,
                    std::span(a.chunks[lastChunk].bytes).subspan(sizeof(Entity) * lastRow).data(),
                    sizeof(Entity));
        std::memcpy(std::span(a.chunks[chunk].bytes).subspan(sizeof(Entity) * row).data(), &moved,
                    sizeof(Entity));
        for (std::uint32_t id = 0; id < kComponentCount; ++id) {
            if (has(a.mask, id)) {
                std::memcpy(cell(archetype, chunk, row, id),
                            cell(archetype, lastChunk, lastRow, id), kComponents[id].info->size);
            }
        }
        Slot& slot = slots_[moved.index()];
        slot.chunk = chunk;
        slot.row = row;
    }
    if (--a.chunks[lastChunk].count == 0) {
        a.chunks.pop_back();
    }
}

Entity Registry::create(ComponentMask components) {
    std::uint32_t index = 0;
    if (!freeList_.empty()) {
        index = freeList_.back();
        freeList_.pop_back();
    } else {
        index = static_cast<std::uint32_t>(slots_.size());
        slots_.emplace_back();
    }
    const std::uint32_t archetype = archetypeFor(components);
    Slot& slot = slots_[index];
    const Entity entity = Entity::fromParts(index, slot.generation);
    const auto [chunk, row] = appendRow(archetype, entity);
    slot = Slot{.generation = slot.generation,
                .archetype = archetype,
                .chunk = chunk,
                .row = row,
                .alive = true};
    ++liveCount_;
    return entity;
}

void Registry::sortFree() {
    std::ranges::sort(freeList_, std::greater{});
}

Entity Registry::upcoming(std::uint32_t count) const noexcept {
    const std::size_t free = freeList_.size();
    if (count < free) {
        const std::uint32_t index = freeList_[free - 1 - count];
        return Entity::fromParts(index, slots_[index].generation);
    }
    return Entity::fromParts(slotCount() + (count - static_cast<std::uint32_t>(free)), 1);
}

bool Registry::destroy(Entity entity) {
    const Slot* found = liveSlot(entity);
    if (found == nullptr) {
        return false;
    }
    const Slot slot = *found;
    eraseRow(slot.archetype, slot.chunk, slot.row);
    Slot& dead = slots_[entity.index()];
    dead.alive = false;
    dead.generation = dead.generation == UINT32_MAX ? 1U : dead.generation + 1U;
    freeList_.push_back(entity.index());
    --liveCount_;
    return true;
}

bool Registry::alive(Entity entity) const noexcept {
    return liveSlot(entity) != nullptr;
}

ComponentMask Registry::mask(Entity entity) const noexcept {
    const Slot* slot = liveSlot(entity);
    return slot != nullptr ? archetypes_[slot->archetype].mask : 0;
}

Entity Registry::entityAt(std::uint32_t index) const noexcept {
    if (index >= slots_.size() || !slots_[index].alive) {
        return {};
    }
    return Entity::fromParts(index, slots_[index].generation);
}

void* Registry::component(Entity entity, std::uint32_t id) noexcept {
    const Slot* slot = liveSlot(entity);
    if (slot == nullptr || !has(archetypes_[slot->archetype].mask, id)) {
        return nullptr;
    }
    return cell(slot->archetype, slot->chunk, slot->row, id);
}

const void* Registry::component(Entity entity, std::uint32_t id) const noexcept {
    const Slot* slot = liveSlot(entity);
    if (slot == nullptr || !has(archetypes_[slot->archetype].mask, id)) {
        return nullptr;
    }
    const Archetype& a = archetypes_[slot->archetype];
    const std::uint32_t offset = a.offsets[id] + (kComponents[id].info->size * slot->row);
    return std::span(a.chunks[slot->chunk].bytes).subspan(offset).data();
}

void Registry::move(Entity entity, ComponentMask mask) {
    const Slot from = slots_[entity.index()];
    const std::uint32_t target = archetypeFor(mask);
    const auto [chunk, row] = appendRow(target, entity);
    const ComponentMask shared = archetypes_[from.archetype].mask & mask;
    for (std::uint32_t id = 0; id < kComponentCount; ++id) {
        if (has(shared, id)) {
            std::memcpy(cell(target, chunk, row, id),
                        cell(from.archetype, from.chunk, from.row, id), kComponents[id].info->size);
        }
    }
    eraseRow(from.archetype, from.chunk, from.row);
    Slot& slot = slots_[entity.index()];
    slot.archetype = target;
    slot.chunk = chunk;
    slot.row = row;
}

void* Registry::add(Entity entity, std::uint32_t id) {
    KAGAMI_ASSERT(id < kComponentCount, "invalid component id");
    const Slot* slot = liveSlot(entity);
    KAGAMI_ASSERT(slot != nullptr, "add() on a dead entity");
    const ComponentMask mask = archetypes_[slot->archetype].mask;
    if (!has(mask, id)) {
        move(entity, mask | (ComponentMask{1} << id));
    }
    return component(entity, id);
}

bool Registry::remove(Entity entity, std::uint32_t id) {
    const ComponentMask current = mask(entity);
    if (!has(current, id)) {
        return false;
    }
    move(entity, current & ~(ComponentMask{1} << id));
    return true;
}

void* Registry::resource(std::uint32_t id) noexcept {
    KAGAMI_ASSERT(id < kResourceCount, "invalid resource id");
    return std::span(resources_).subspan(resourceOffsets_[id]).data();
}

const void* Registry::resource(std::uint32_t id) const noexcept {
    KAGAMI_ASSERT(id < kResourceCount, "invalid resource id");
    return std::span(resources_).subspan(resourceOffsets_[id]).data();
}

std::uint32_t Registry::chunkCount(ComponentMask required) const noexcept {
    std::uint32_t count = 0;
    for (const Archetype& archetype : archetypes_) {
        if ((archetype.mask & required) == required) {
            count += static_cast<std::uint32_t>(archetype.chunks.size());
        }
    }
    return count;
}

void Registry::writeCanonical(BinaryWriter& out) const {
    out.u32(static_cast<std::uint32_t>(slots_.size()));
    for (const Slot& slot : slots_) {
        out.u32(slot.generation);
        out.u8(slot.alive ? 1 : 0);
    }
    out.u32(static_cast<std::uint32_t>(freeList_.size()));
    for (const std::uint32_t index : freeList_) {
        out.u32(index);
    }
    for (std::uint32_t id = 0; id < kResourceCount; ++id) {
        kResources[id].write(out, resource(id));
    }
    // Index order is the canonical order, so this walks slots rather than entities(): a live
    // slot already names its archetype, chunk and row, and mask()/component() would each repeat
    // that lookup (through liveSlot()) once per entity and once per component. The bytes written
    // are identical to what the accessors produce for the same registry.
    for (std::uint32_t index = 0; index < slots_.size(); ++index) {
        const Slot& slot = slots_[index];
        if (!slot.alive) {
            continue;
        }
        const Archetype& archetype = archetypes_[slot.archetype];
        // Column-major storage: offsets[id] is the column's start within the chunk and the
        // component sits row * sizeof(T) into that column, which is exactly what cell() computes.
        const std::span<const std::byte> chunkBytes = archetype.chunks[slot.chunk].bytes;
        out.u64(Entity::fromParts(index, slot.generation).packed());
        out.u64(archetype.mask);
        for (std::uint32_t id = 0; id < kComponentCount; ++id) {
            if (has(archetype.mask, id)) {
                const reflect::TypeInfo& info = *kComponents[id].info;
                const std::size_t at = archetype.offsets[id] + (info.size * slot.row);
                kComponents[id].write(out, chunkBytes.subspan(at).data());
            }
        }
    }
}

std::uint64_t Registry::stateHash() const {
    BinaryWriter out;
    writeCanonical(out);
    return hash64(out.view());
}

Result<Registry> Registry::readCanonical(BinaryReader& in) {
    const auto malformed = [] {
        return makeError(ErrorCode::InvalidArgument, "malformed canonical registry stream");
    };
    Registry registry;
    const std::uint32_t slotCount = in.u32();
    if (!in.ok() || slotCount > in.remaining() / 5) {
        return malformed();
    }
    registry.slots_.resize(slotCount);
    // Slots start dead; each entity record below revives a slot flagged alive (1 -> 2).
    std::vector<std::uint8_t> alive(slotCount);
    std::uint32_t aliveCount = 0;
    for (std::uint32_t i = 0; i < slotCount; ++i) {
        registry.slots_[i].generation = in.u32();
        alive[i] = in.u8();
        if (registry.slots_[i].generation == 0 || alive[i] > 1) {
            return malformed();
        }
        aliveCount += alive[i];
    }
    const std::uint32_t freeCount = in.u32();
    if (!in.ok() || freeCount > slotCount) {
        return malformed();
    }
    for (std::uint32_t i = 0; i < freeCount; ++i) {
        const std::uint32_t index = in.u32();
        if (index >= slotCount || alive[index] != 0) {
            return malformed();
        }
        alive[index] = 2; // Mark consumed so duplicate indices are rejected.
        registry.freeList_.push_back(index);
    }
    for (std::uint32_t id = 0; id < kResourceCount; ++id) {
        kResources[id].read(in, registry.resource(id));
    }
    for (std::uint32_t n = 0; n < aliveCount; ++n) {
        const Entity entity = entityFromPacked(in.u64());
        const ComponentMask entityMask = in.u64();
        if (!in.ok() || entity.index() >= slotCount || alive[entity.index()] != 1 ||
            registry.slots_[entity.index()].generation != entity.generation() ||
            (kComponentCount < 64 && (entityMask >> kComponentCount) != 0)) {
            return malformed();
        }
        alive[entity.index()] = 2;
        const std::uint32_t archetype = registry.archetypeFor(entityMask);
        const auto [chunk, row] = registry.appendRow(archetype, entity);
        registry.slots_[entity.index()] = Slot{.generation = entity.generation(),
                                               .archetype = archetype,
                                               .chunk = chunk,
                                               .row = row,
                                               .alive = true};
        ++registry.liveCount_;
        for (std::uint32_t id = 0; id < kComponentCount; ++id) {
            if (has(entityMask, id)) {
                kComponents[id].read(in, registry.cell(archetype, chunk, row, id));
            }
        }
    }
    if (!in.ok() || registry.liveCount_ + freeCount != slotCount) {
        return malformed();
    }
    return registry;
}

} // namespace kagami::runtime
