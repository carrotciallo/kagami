// SPDX-License-Identifier: Apache-2.0
// CPU planning: culling and transient memory placement (docs/render_graph.md).

#include "graph_impl.hpp"

#include <kagami/core/math.hpp>
#include <kagami/core/profile.hpp>

#include <algorithm>
#include <bit>
#include <limits>
#include <utility>

namespace kagami::rg {

using rhi::QueueType;

namespace {

constexpr std::uint8_t queueBit(QueueType queue) {
    return static_cast<std::uint8_t>(1U << static_cast<unsigned>(queue));
}

bool aliasable(const Lifetime& lifetime) {
    return std::popcount(lifetime.queues) == 1;
}

/// Whether two transients may not share memory.
bool conflicts(const Lifetime& lhs, const Lifetime& rhs) {
    if (!aliasable(lhs) || !aliasable(rhs) || lhs.queues != rhs.queues) {
        return true;
    }
    return lhs.first <= rhs.last && rhs.first <= lhs.last;
}

} // namespace

Result<void> RenderGraph::compile(const MemoryOracle& oracle) {
    KAGAMI_PROFILE_ZONE("RenderGraph::compile");
    Impl& d = *impl_;
    d.plan.passes.clear();
    d.plan.batches.clear();
    d.plan.barriers.clear();
    d.plan.externalWaits.clear();
    d.plan.transients.clear();
    d.plan.transientBytes = 0;
    d.plan.blockBytes = 0;
    d.plan.memoryTypeBits = 0;
    d.compiled = false;

    d.cull();
    if (auto placed = d.placeTransients(oracle); !placed) {
        return std::unexpected(placed.error());
    }
    d.deriveSynchronization();
    d.finalizePlan();
    d.compiled = true;
    return {};
}

// --- Culling -------------------------------------------------------------------------------------

void RenderGraph::Impl::cull() {
    // Walking backwards, needed[r] says whether the version of r current at this point is read
    // by a live pass (or exported). Writes conservatively depend on the previous contents.
    needed.assign(resources.size(), false);
    for (std::size_t r = 0; r < resources.size(); ++r) {
        needed[r] = resources[r].exported;
    }
    plan.livePasses.assign(passes.size(), false);
    for (std::size_t p = passes.size(); p-- > 0;) {
        const Pass& pass = passes[p];
        const std::span<const Use> passUses = std::span(uses).subspan(pass.firstUse, pass.useCount);
        bool live = pass.sideEffect;
        for (const Use& use : passUses) {
            live = live || (use.write && needed[use.resource]);
        }
        plan.livePasses[p] = live;
        // A dead pass changes nothing: none of its writes is needed (or it would be live), and
        // its reads need nothing (#96 A19).
        if (!live) {
            continue;
        }
        for (const Use& use : passUses) {
            needed[use.resource] = true;
        }
    }
    liveOrder.clear();
    for (std::uint32_t p = 0; p < passes.size(); ++p) {
        if (plan.livePasses[p]) {
            liveOrder.push_back(p);
        }
    }
}

// --- Transients ----------------------------------------------------------------------------------

void RenderGraph::Impl::computeLifetimes() {
    lifetimes.assign(resources.size(), Lifetime{});
    for (std::uint32_t position = 0; position < liveOrder.size(); ++position) {
        const Pass& pass = passes[liveOrder[position]];
        for (const Use& use : std::span(uses).subspan(pass.firstUse, pass.useCount)) {
            if (resources[use.resource].imported) {
                continue;
            }
            Lifetime& lifetime = lifetimes[use.resource];
            lifetime.first = std::min(lifetime.first, position);
            lifetime.last = std::max(lifetime.last, position);
            // A concurrent resource keeps its range to itself, like one that changes queue.
            lifetime.queues = static_cast<std::uint8_t>(
                lifetime.queues |
                (resources[use.resource].concurrent() ? ~0U : queueBit(pass.queue)));
        }
    }

    transientOrder.clear();
    for (std::uint32_t r = 0; r < resources.size(); ++r) {
        if (lifetimes[r].first != kInvalidIndex) {
            transientOrder.push_back(r);
        }
    }
    std::ranges::sort(transientOrder, [&](std::uint32_t lhs, std::uint32_t rhs) {
        return std::pair(lifetimes[lhs].first, lhs) < std::pair(lifetimes[rhs].first, rhs);
    });
}

std::uint64_t RenderGraph::Impl::firstFit(const Lifetime& lifetime) {
    const std::uint64_t size = lifetime.requirements.size;
    const std::uint64_t alignment = std::max<std::uint64_t>(lifetime.requirements.alignment, 1);
    // A buffer aliases another buffer only over exactly the same range: GPU-assisted validation
    // checks device-address accesses against buffer ranges, and an aliased buffer's end inside
    // another buffer splits that range, so a valid access straddling it is reported as out of
    // bounds. Reuse the lowest such range whose every occupant is dead by now.
    if (!lifetime.texture) {
        std::uint64_t best = std::numeric_limits<std::uint64_t>::max();
        for (const TransientPlacement& candidate : plan.transients) {
            if (lifetimes[candidate.resource].texture || candidate.size != size ||
                candidate.offset % alignment != 0 || candidate.offset >= best) {
                continue;
            }
            const bool reusable = std::ranges::none_of(plan.transients, [&](const auto& placed) {
                const Lifetime& other = lifetimes[placed.resource];
                const bool overlaps = placed.offset < candidate.offset + size &&
                                      candidate.offset < placed.offset + placed.size;
                return !other.texture && overlaps &&
                       (placed.offset != candidate.offset || placed.size != size ||
                        conflicts(lifetime, other));
            });
            if (reusable) {
                best = candidate.offset;
            }
        }
        if (best != std::numeric_limits<std::uint64_t>::max()) {
            return best;
        }
    }
    // Otherwise first fit among ranges of the same class (buffers or textures) that overlap in
    // time or cannot alias; every buffer range counts as occupied (see above). The two classes
    // are packed separately; see placeTransients().
    occupied.clear();
    for (const TransientPlacement& placed : plan.transients) {
        const Lifetime& other = lifetimes[placed.resource];
        if (other.texture == lifetime.texture &&
            (!lifetime.texture || conflicts(lifetime, other))) {
            occupied.emplace_back(placed.offset, placed.offset + placed.size);
        }
    }
    std::ranges::sort(occupied);
    std::uint64_t offset = 0;
    for (const auto& [begin, end] : occupied) {
        if (alignUp(offset, alignment) + size <= begin) {
            break;
        }
        offset = std::max(offset, end);
    }
    return alignUp(offset, alignment);
}

Result<void> RenderGraph::Impl::placeTransients(const MemoryOracle& oracle) {
    computeLifetimes();

    aliasPredecessors.clear();
    std::uint32_t memoryTypeBits = ~std::uint32_t{0};
    for (const std::uint32_t r : transientOrder) {
        const Resource& resource = resources[r];
        auto requirements = resource.kind == ResourceKind::Texture
                                ? oracle.requirements(resource.textureDesc)
                                : oracle.requirements(resource.bufferDesc);
        if (!requirements) {
            return std::unexpected(requirements.error());
        }
        Lifetime& lifetime = lifetimes[r];
        lifetime.requirements = *requirements;
        lifetime.texture = resource.kind == ResourceKind::Texture;
        memoryTypeBits &= requirements->memoryTypeBits;
        const std::uint64_t size = requirements->size;
        const std::uint64_t offset = firstFit(lifetime);

        for (const TransientPlacement& placed : plan.transients) {
            const Lifetime& other = lifetimes[placed.resource];
            const bool sharesMemory = other.texture == lifetime.texture &&
                                      placed.offset < offset + size &&
                                      offset < placed.offset + placed.size;
            if (sharesMemory && !conflicts(lifetime, other)) {
                aliasPredecessors.emplace_back(r, placed.resource);
            }
        }
        plan.transients.push_back(TransientPlacement{.resource = r,
                                                     .offset = offset,
                                                     .size = size,
                                                     .firstUse = lifetime.first,
                                                     .lastUse = lifetime.last});
        plan.transientBytes += size;
    }
    separateTextureRegion(oracle.bufferImageGranularity());
    if (!transientOrder.empty()) {
        if (memoryTypeBits == 0) {
            return makeError(ErrorCode::Unsupported, "transient resources share no memory type");
        }
        plan.memoryTypeBits = memoryTypeBits;
    }
    return {};
}

void RenderGraph::Impl::separateTextureRegion(std::uint64_t granularity) {
    // Linear buffers and optimal-tiling textures must not share a bufferImageGranularity page,
    // so textures go after the buffer region, starting on a page boundary. The start is also a
    // multiple of every texture alignment (all powers of two), which keeps their offsets valid.
    std::uint64_t bufferEnd = 0;
    std::uint64_t textureAlignment = std::max<std::uint64_t>(granularity, 1);
    for (const TransientPlacement& placed : plan.transients) {
        const Lifetime& lifetime = lifetimes[placed.resource];
        if (lifetime.texture) {
            textureAlignment = std::max(textureAlignment, lifetime.requirements.alignment);
        } else {
            bufferEnd = std::max(bufferEnd, placed.offset + placed.size);
        }
    }
    const std::uint64_t textureStart = alignUp(bufferEnd, textureAlignment);
    plan.blockBytes = 0;
    for (TransientPlacement& placed : plan.transients) {
        if (lifetimes[placed.resource].texture) {
            placed.offset += textureStart;
        }
        plan.blockBytes = std::max(plan.blockBytes, placed.offset + placed.size);
    }
}

} // namespace kagami::rg
