// SPDX-License-Identifier: Apache-2.0
// Geometry page streaming (docs/geometry.md §3.3, §6.1, §6.2). A streamed mesh always keeps its
// coarse page; its fine page (the finest clusters, BLAS LOD0 and LOD1) is wanted while an
// instance's raster cut or BLAS LOD needs it (traceLod), and the most urgent wanted pages that
// fit the Geometry budget stay. Both pages share one buffer in which every stream is contiguous,
// so shaders never choose a page: gaining or dropping the fine page moves the mesh to a new
// buffer, the coarse page is copied on the GPU, and the old buffer retires through the timeline.

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace kagami::renderer {
namespace {

/// A resident page yields only to one this much more urgent, so that two pages of about equal
/// priority do not take turns.
constexpr float kKeepBias = 1.25F;

/// Eviction destroys the fine BLAS LODs, so none may be about to be built or compacted.
[[nodiscard]] bool fineBlasIdle(const MeshResource& mesh) {
    return std::ranges::all_of(std::span(mesh.blas).first(kFineBlasLods), [](const BlasLevel& l) {
        return l.state == BlasState::Absent || l.state == BlasState::Built;
    });
}

/// Bytes over every streamed mesh: allocated now, and with the coarse pages alone.
struct PageTotals {
    std::uint64_t resident = 0;
    std::uint64_t coarse = 0;
};

/// Turns the need noted since the last fit into a wanted page, listed in scratchPageItems.
void collectWanted(Renderer::Impl& r, MeshId id, MeshPaging& page, bool converge, std::uint64_t now,
                   PageTotals& totals) {
    const float need = converge ? 1.0F : std::exchange(page.need, 0.0F);
    if (need > 0.0F) {
        page.neededAt = now + 1;
    }
    const bool held =
        page.resident && page.neededAt != 0 && now + 1 - page.neededAt < kStreamingHoldFrames;
    page.want = need > 0.0F || held;
    page.fit = false;
    totals.resident += page.resident ? page.fullBytes : page.coarseBytes;
    totals.coarse += page.coarseBytes;
    GpuStats::Residency& stats = r.streaming.geometry;
    stats.wantedBytes += page.want ? page.fullBytes : page.coarseBytes;
    stats.missing += page.want && !page.resident ? 1U : 0U;
    if (page.want) {
        r.scratchPageItems.push_back({.mesh = id,
                                      .priority = need * (page.resident ? kKeepBias : 1.0F),
                                      .bytes = page.fullBytes - page.coarseBytes});
    }
}

/// Drops the page, or its loaded bytes, of a mesh outside the fit.
void dropPage(Renderer::Impl& r, MeshId id, MeshResource& mesh, MeshPaging& page) {
    if (page.staged.isValid() && page.reading == 0) {
        r.device->destroyBuffer(std::exchange(page.staged, {}));
    }
    if (page.resident && !page.uploadPending && fineBlasIdle(mesh)) {
        r.resizeMesh(id, mesh, page, false);
    }
}

/// Uploads the page of a mesh inside the fit once it is loaded, and requests it before that.
void raisePage(Renderer::Impl& r, MeshId id, MeshResource& mesh, MeshPaging& page) {
    if (page.resident || page.reading != 0) {
        return;
    }
    if (!page.staged.isValid()) {
        r.streaming.requests.emplace_back(MeshPage{.mesh = id, .bytes = page.pageBytes});
    } else if (!page.uploadPending) {
        r.resizeMesh(id, mesh, page, true);
    }
}

} // namespace

void Renderer::Impl::updateMeshStreaming(bool converge) {
    const std::uint64_t now = device->frameIndex();
    std::vector<ResidencyState::PageItem>& items = scratchPageItems;
    items.clear();
    const auto forEachStreamed = [this](const auto& visit) {
        for (const MeshId id : meshOrder) {
            if (MeshResource& mesh = *meshes.get(id); mesh.paging) {
                visit(id, mesh, *mesh.paging);
            }
        }
    };
    PageTotals totals;
    forEachStreamed([&](MeshId id, MeshResource&, MeshPaging& page) {
        collectWanted(*this, id, page, converge, now, totals);
    });
    streaming.geometry.residentBytes = totals.resident;
    const std::uint64_t available = streamingRoom(*device, rhi::MemoryCategory::Geometry,
                                                  streaming.retiringMeshes, totals.resident);
    std::uint64_t total = totals.coarse;
    std::ranges::stable_sort(items, std::ranges::greater{}, &ResidencyState::PageItem::priority);
    std::erase_if(items, [&](const ResidencyState::PageItem& item) {
        if (total + item.bytes > available) {
            return true;
        }
        total += item.bytes;
        return false;
    });
    const auto forEachFitting = [&](const auto& visit) {
        for (const ResidencyState::PageItem& item : items) {
            if (MeshResource& mesh = *meshes.get(item.mesh); mesh.paging) {
                visit(item.mesh, mesh, *mesh.paging);
            }
        }
    };
    forEachFitting([](MeshId, MeshResource&, MeshPaging& page) { page.fit = true; });
    forEachStreamed([this](MeshId id, MeshResource& mesh, MeshPaging& page) {
        if (!page.fit) {
            dropPage(*this, id, mesh, page);
        }
    });
    forEachFitting([this](MeshId id, MeshResource& mesh, MeshPaging& page) {
        raisePage(*this, id, mesh, page);
    });
}

void Renderer::Impl::resizeMesh(MeshId id, MeshResource& mesh, MeshPaging& page, bool fine) {
    const MeshPlacement from = placeMesh(mesh, !fine);
    const MeshPlacement to = placeMesh(mesh, fine);
    if (!replacementFits(*device, rhi::MemoryCategory::Geometry, to.size)) {
        return; // until replaced buffers retire
    }
    auto buffer = device->createBuffer(rhi::BufferDesc{
        .size = to.size,
        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst |
                 rhi::BufferUsage::TransferSrc | rhi::BufferUsage::AccelerationStructureInput,
        .category = rhi::MemoryCategory::Geometry,
        .debugName = mesh.name});
    if (!buffer) {
        // §6.1: the driver is out of memory despite the budget; keep the current residency.
        ++streaming.geometry.failedAllocations;
        return;
    }
    PendingBuffer pending{.target = *buffer, .source = mesh.buffer, .mesh = id};
    for (std::size_t i = 0; i < kMeshSections; ++i) {
        if (const std::uint64_t bytes = mesh.sections.at(i).coarse; bytes != 0) {
            pending.regions.push_back({.from = mesh.buffer,
                                       .offset = from.offsets.at(i),
                                       .targetOffset = to.offsets.at(i),
                                       .size = bytes});
        }
    }
    if (fine) {
        using enum MeshSection;
        pending.staging = std::exchange(page.staged, {});
        std::uint64_t offset = 0;
        // The page's stream order (renderer::FinePage).
        for (const MeshSection s :
             {Vertices, MeshletVertices, MeshletTriangles, Indices, BlasLod1}) {
            const MeshResource::SectionBytes& bytes = mesh.sections.at(static_cast<std::size_t>(s));
            if (bytes.fine != 0) {
                pending.regions.push_back({.from = pending.staging,
                                           .offset = offset,
                                           .targetOffset = to.at(s) + bytes.coarse,
                                           .size = bytes.fine});
            }
            offset += bytes.fine;
        }
        streaming.geometry.uploadedBytes += page.pageBytes;
    } else {
        // Rays need BLAS LOD0 and LOD1's index lists at their hits, so both go with the page.
        std::erase_if(compactQueue, [id](const BlasRef& ref) {
            return ref.mesh == id && ref.lod < kFineBlasLods;
        });
        for (BlasLevel& level : std::span(mesh.blas).first(kFineBlasLods)) {
            if (level.state != BlasState::Absent) {
                device->destroyAccelerationStructure(std::exchange(level.handle, {}));
                level.state = BlasState::Absent;
            }
        }
        ++streaming.geometry.evicted;
    }
    streaming.retiringMeshes.emplace_back(device->frameIndex(), from.size);
    pendingBuffers.push_back(std::move(pending));
    mesh.buffer = *buffer;
    page.resident = fine;
    page.uploadPending = true;
    bindMesh(*device, mesh, to, fine);
}

} // namespace kagami::renderer
