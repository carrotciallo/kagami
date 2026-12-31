// SPDX-License-Identifier: Apache-2.0
// Pick pass and readback copies of a frame, and their host-side decoding.

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numeric>
#include <span>
#include <variant>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr auto kUnusedOffset = std::numeric_limits<std::uint64_t>::max();

struct ReadbackCopy {
    rg::TextureId FrameIds::* texture;
    std::uint64_t ReadbackLayout::* offset;
};

constexpr std::array kReadbackCopies{
    ReadbackCopy{&FrameIds::output, &ReadbackLayout::radiance},
    ReadbackCopy{&FrameIds::target, &ReadbackLayout::display},
    ReadbackCopy{&FrameIds::motion, &ReadbackLayout::motion},
    ReadbackCopy{&FrameIds::visibility, &ReadbackLayout::visibility},
    ReadbackCopy{&FrameIds::depth, &ReadbackLayout::depth},
    ReadbackCopy{&FrameIds::historyOut, &ReadbackLayout::accumulated}};

/// Readback::Denoiser texel sizes in buffer order: the denoiserTextures(), then the three À-Trous
/// outputs. The 16-byte position plane goes first, so every plane starts aligned to its texel
/// size.
constexpr std::array<std::uint64_t, 17> kDenoiserTexelBytes{16, 8, 8, 8, 8, 8, 8, 8, 8,
                                                            8,  8, 8, 8, 8, 8, 8, 8};
constexpr std::size_t kDenoiserInputPlanes = 14;
constexpr std::uint64_t kDenoiserInputPixelBytes = [] {
    const auto inputs = std::span(kDenoiserTexelBytes).first<kDenoiserInputPlanes>();
    return std::accumulate(inputs.begin(), inputs.end(), std::uint64_t{0});
}();
constexpr std::uint64_t kDenoiserPixelBytes =
    std::accumulate(kDenoiserTexelBytes.begin(), kDenoiserTexelBytes.end(), std::uint64_t{0});

/// The Readback::Denoiser textures in buffer order, as dn_temporal left them.
[[nodiscard]] std::array<rg::TextureId, kDenoiserInputPlanes>
denoiserTextures(const FrameIds& ids) {
    return {ids.gbuffer[0],      ids.signals[0],           ids.signals[1], ids.signals[2],
            ids.signals[3],      ids.signals[4],           ids.gbuffer[1], ids.dnScratch[0][0],
            ids.dnScratch[0][1], ids.denoiserOut[kDnFast], ids.motion,     ids.visibility,
            ids.signals[5],      ids.dnScratch[0][2]};
}

[[nodiscard]] std::uint64_t pixelsOf(platform::Extent extent) {
    return std::uint64_t{extent.width} * extent.height;
}

/// 32-bit words per display pixel: RGBA16F for scRGB, one packed word otherwise.
[[nodiscard]] std::size_t displayWords(rhi::DisplayEncoding encoding) {
    return encoding == rhi::DisplayEncoding::Scrgb ? 2 : 1;
}

[[nodiscard]] ReadbackLayout readbackLayout(platform::Extent extent, platform::Extent display,
                                            Readback flags, bool hasProbe,
                                            rhi::DisplayEncoding encoding) {
    const std::uint64_t pixels = pixelsOf(extent);
    ReadbackLayout l;
    const auto reserve = [&](bool enabled, std::uint64_t bytes, std::uint64_t alignment) {
        if (!enabled) {
            return kUnusedOffset;
        }
        const std::uint64_t mask = alignment - 1;
        const std::uint64_t offset = (l.size + mask) & ~mask;
        l.size = offset + bytes;
        return offset;
    };
    // Align texture copies to their texel size and pick/probe addresses to their shader ABI.
    l.radiance = reserve(has(flags, Readback::Radiance), pixels * 16, 16);
    l.display =
        reserve(has(flags, Readback::Display), pixelsOf(display) * 4 * displayWords(encoding), 4);
    l.motion = reserve(has(flags, Readback::Motion), pixels * 8, 8);
    l.visibility = reserve(has(flags, Readback::Visibility), pixels * 8, 8);
    l.depth = reserve(has(flags, Readback::Depth), pixels * 4, 4);
    l.accumulated = reserve(has(flags, Readback::Accumulated), pixels * 16, 16);
    l.pick = reserve(has(flags, Readback::Pick), sizeof(gpu::PickResult), alignof(gpu::PickResult));
    l.probe = reserve(hasProbe, sizeof(gpu::ProbeResult), alignof(gpu::ProbeResult));
    return l;
}

} // namespace

Result<ReadbackLayout> Renderer::Impl::declareReadbacks(const FrameTarget& target,
                                                        FrameSlot& slot) {
    const Readback flags = target.readbacks;
    const bool hasProbe = target.probePixel.has_value();
    const ReadbackLayout layout =
        readbackLayout(nativeExtent, outputExtent, flags, hasProbe, target.encoding);
    if (layout.size == 0) {
        return layout;
    }
    if (slot.readbackCapacity < layout.size) {
        auto buffer = device->createBuffer(
            rhi::BufferDesc{.size = layout.size,
                            .usage = rhi::BufferUsage::TransferDst | rhi::BufferUsage::Storage,
                            .location = rhi::MemoryLocation::Readback,
                            .category = rhi::MemoryCategory::Staging,
                            .debugName = "readback"});
        if (!buffer) {
            return std::unexpected(buffer.error());
        }
        // A failed submission must never expose a request for the retired buffer.
        if (readback.valid && &slots[readback.slot] == &slot) {
            readback.valid = false;
        }
        device->destroyBuffer(slot.readback);
        slot.readback = *buffer;
        slot.readbackCapacity = layout.size;
    }
    ids.readback = graph.importBuffer(slot.readback, rg::ImportDesc{.name = "readback"});

    if (has(flags, Readback::Pick)) {
        pickPixel = {std::min(target.pickPixel[0], nativeExtent.width - 1),
                     std::min(target.pickPixel[1], nativeExtent.height - 1)};
        const std::uint64_t result = device->bufferAddress(slot.readback) + layout.pick;
#if !defined(KAGAMI_SHIPPING) || !KAGAMI_SHIPPING
        if (!ids.tlas.isValid()) {
            auto pass =
                graph.addPass("pick", rhi::QueueType::Graphics, [this, result](rg::PassContext& c) {
                    c.commands().bindPipeline(pipelines.pickVisBuffer);
                    c.commands().pushConstants(
                        gpu::PickParams{.frame = frameAddress,
                                        .result = result,
                                        .pixel = {pickPixel[0], pickPixel[1]},
                                        .visibility = storageSlot(c, ids.visibility),
                                        .useVisBuffer = 1U});
                    c.commands().dispatch(1, 1, 1);
                });
            pass.read(ids.scene, rg::Access::StorageRead, kCompute);
            pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
            ids.readback = pass.write(ids.readback, rg::Access::StorageWrite, kCompute);
        } else
#endif
        {
            frameTracedRays = true;
            auto pass =
                graph.addPass("pick", rhi::QueueType::Graphics, [this, result](rg::PassContext& c) {
                    c.commands().bindPipeline(pipelines.pick);
                    c.commands().pushConstants(
                        gpu::PickParams{.frame = frameAddress,
                                        .result = result,
                                        .pixel = {pickPixel[0], pickPixel[1]},
                                        .visibility = 0U,
                                        .useVisBuffer = 0U});
                    c.commands().dispatch(1, 1, 1);
                });
            pass.read(ids.scene, rg::Access::StorageRead, kCompute);
            pass.read(ids.tlas, rg::Access::AccelerationStructureRead, kCompute);
            pass.read(ids.tlasTransmissive, rg::Access::AccelerationStructureRead, kCompute);
            ids.readback = pass.write(ids.readback, rg::Access::StorageWrite, kCompute);
        }
    }

    if (hasProbe) {
        probePixel = {std::min((*target.probePixel)[0], nativeExtent.width - 1),
                      std::min((*target.probePixel)[1], nativeExtent.height - 1)};
        const std::uint64_t result = device->bufferAddress(slot.readback) + layout.probe;
        auto pass =
            graph.addPass("probe", rhi::QueueType::Graphics, [this, result](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.probe);
                c.commands().pushConstants(
                    gpu::ProbeParams{.result = result,
                                     .radiance = storageSlot(c, ids.output),
                                     .pixel = {probePixel[0], probePixel[1]}});
                c.commands().dispatch(1, 1, 1);
            });
        pass.read(ids.output, rg::Access::StorageRead, kCompute);
        ids.readback = pass.write(ids.readback, rg::Access::StorageWrite, kCompute);
    }

    // The callback captures only the copy offsets: ReadbackLayout exceeds the capture budget.
    std::array<std::uint64_t, kReadbackCopies.size()> offsets{};
    std::ranges::transform(kReadbackCopies, offsets.begin(),
                           [&](const ReadbackCopy& copy) { return layout.*copy.offset; });
    if (std::ranges::any_of(offsets, [](std::uint64_t o) { return o != kUnusedOffset; })) {
        auto pass = graph.addPass("readback", rhi::QueueType::Graphics,
                                  [this, offsets](rg::PassContext& c) {
                                      for (std::size_t i = 0; i < offsets.size(); ++i) {
                                          if (offsets.at(i) != kUnusedOffset) {
                                              c.commands().copyTextureToBuffer(
                                                  c.texture(ids.*kReadbackCopies.at(i).texture), 0,
                                                  c.buffer(ids.readback), offsets.at(i));
                                          }
                                      }
                                  });
        for (std::size_t i = 0; i < offsets.size(); ++i) {
            if (offsets.at(i) != kUnusedOffset) {
                pass.read(ids.*kReadbackCopies.at(i).texture, rg::Access::TransferSrc);
            }
        }
        ids.readback = pass.write(ids.readback, rg::Access::TransferDst);
    }
    graph.exportBuffer(ids.readback, rg::ResourceState{.access = rg::Access::HostRead});
    return layout;
}

Result<void> Renderer::Impl::prepareReadbacks(const FrameDesc& frame, platform::Extent extent) {
    if (isSolidView(frame.view) &&
        has(frameReadbacks, Readback::Denoiser | Readback::Accumulated)) {
        return makeError(ErrorCode::InvalidArgument,
                         "denoiser and accumulated readbacks are unavailable in solid view");
    }
    const auto* taau = std::get_if<Taau>(&frame.upscaling);
    const bool unscaled = taau == nullptr || (taau->renderScale == 1.0F && !taau->frameBudgetMs);
    const bool temporal = frame.accumulation == Accumulation::Temporal;
    if (has(frameReadbacks, Readback::Accumulated) && (temporal || !unscaled)) {
        return makeError(ErrorCode::InvalidArgument,
                         "the accumulated readback needs Mean or Converge frames at the output "
                         "extent");
    }
    if (!has(frameReadbacks, Readback::Denoiser)) {
        return {};
    }
    if (!temporal || !unscaled) {
        return makeError(ErrorCode::InvalidArgument,
                         "the denoiser readback needs Temporal frames at the output extent");
    }
    const std::uint64_t size = std::uint64_t{extent.width} * extent.height * kDenoiserPixelBytes;
    if (denoiserReadbackCapacity >= size) {
        return {};
    }
    auto buffer = device->createBuffer(rhi::BufferDesc{.size = size,
                                                       .usage = rhi::BufferUsage::TransferDst,
                                                       .location = rhi::MemoryLocation::Readback,
                                                       .category = rhi::MemoryCategory::Staging,
                                                       .debugName = "denoiser_readback"});
    if (!buffer) {
        return std::unexpected(buffer.error());
    }
    // A pending request may name the old buffer; it can no longer be read.
    if (readback.valid && has(readback.flags, Readback::Denoiser)) {
        readback.valid = false;
    }
    device->destroyBuffer(denoiserReadback);
    denoiserReadback = *buffer;
    denoiserReadbackCapacity = size;
    return {};
}

void Renderer::Impl::declareDenoiserReadback() {
    ids.denoiserReadback = graph.importBuffer(
        denoiserReadback,
        rg::ImportDesc{.state = rg::ResourceState{.access = rg::Access::TransferDst},
                       .name = "denoiser_readback"});
    // Callbacks resolve graph ids by resource, not by version.
    auto pass = graph.addPass("dn_readback", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
        const std::uint64_t pixels = std::uint64_t{nativeExtent.width} * nativeExtent.height;
        const auto textures = denoiserTextures(ids);
        std::uint64_t offset = 0;
        for (std::size_t i = 0; i < textures.size(); ++i) {
            c.commands().copyTextureToBuffer(c.texture(textures.at(i)), 0,
                                             c.buffer(ids.denoiserReadback), offset);
            offset += pixels * kDenoiserTexelBytes.at(i);
        }
    });
    for (const rg::TextureId t : denoiserTextures(ids)) {
        pass.read(t, rg::Access::TransferSrc);
    }
    ids.denoiserReadback = pass.write(ids.denoiserReadback, rg::Access::TransferDst);
}

void Renderer::Impl::declareFilteredReadback(std::size_t filtered) {
    auto pass = graph.addPass(
        "dn_readback_filtered", rhi::QueueType::Graphics, [this, filtered](rg::PassContext& c) {
            const std::uint64_t pixels = std::uint64_t{nativeExtent.width} * nativeExtent.height;
            std::uint64_t offset = pixels * kDenoiserInputPixelBytes;
            for (const rg::TextureId t : std::span(ids.dnScratch.at(filtered)).first(3)) {
                c.commands().copyTextureToBuffer(c.texture(t), 0, c.buffer(ids.denoiserReadback),
                                                 offset);
                offset += pixels * 8;
            }
        });
    for (const rg::TextureId t : std::span(ids.dnScratch.at(filtered)).first(3)) {
        pass.read(t, rg::Access::TransferSrc);
    }
    ids.denoiserReadback = pass.write(ids.denoiserReadback, rg::Access::TransferDst);
    graph.exportBuffer(ids.denoiserReadback, rg::ResourceState{.access = rg::Access::HostRead});
}

Result<FrameReadback> Renderer::Impl::takeReadback() {
    if (!readback.valid) {
        return makeError(ErrorCode::NotFound, "no frame requested readbacks");
    }
    if (readback.done.value != 0) {
        if (auto r = device->wait(readback.done); !r) {
            return std::unexpected(r.error());
        }
    }
    if (readback.denoiserDone.value != 0) {
        if (auto r = device->wait(readback.denoiserDone); !r) {
            return std::unexpected(r.error());
        }
    }
    const ReadbackRequest& req = readback;
    const std::span<const std::byte> bytes = req.layout.size > 0
                                                 ? device->mappedBytes(slots[req.slot].readback)
                                                 : std::span<const std::byte>{};
    const std::size_t pixels = std::size_t{req.extent.width} * req.extent.height;
    FrameReadback result;
    result.width = req.extent.width;
    result.height = req.extent.height;
    result.displayExtent = req.displayExtent;
    result.encoding = req.encoding;
    const auto copy = [&](auto& vector, std::uint64_t offset, std::size_t count) {
        vector.resize(count);
        std::memcpy(vector.data(), bytes.subspan(offset).data(), count * sizeof(vector[0]));
    };
    if (has(req.flags, Readback::Radiance)) {
        copy(result.radiance, req.layout.radiance, pixels * 4);
    }
    if (has(req.flags, Readback::Display)) {
        copy(result.display, req.layout.display,
             pixelsOf(req.displayExtent) * displayWords(req.encoding));
    }
    if (has(req.flags, Readback::Motion)) {
        copy(result.motion, req.layout.motion, pixels * 2);
    }
    if (has(req.flags, Readback::Visibility)) {
        copy(result.visibility, req.layout.visibility, pixels * 2);
    }
    if (has(req.flags, Readback::Depth)) {
        copy(result.depth, req.layout.depth, pixels);
    }
    if (has(req.flags, Readback::Accumulated)) {
        copy(result.accumulated, req.layout.accumulated, pixels * 4);
    }
    if (has(req.flags, Readback::Denoiser)) {
        const std::span<const std::byte> planes = device->mappedBytes(denoiserReadback);
        DenoiserReadback& d = result.denoiser;
        std::uint64_t offset = 0;
        std::size_t plane = 0;
        const auto next = [&](auto& vector, std::size_t channels) {
            vector.resize(pixels * channels);
            std::memcpy(vector.data(), planes.subspan(offset).data(),
                        vector.size() * sizeof(vector[0]));
            offset += pixels * kDenoiserTexelBytes.at(plane++);
        };
        next(d.position, 4);
        for (auto* half :
             {&d.diffuse, &d.specular, &d.diffuseAlbedo, &d.specularAlbedo, &d.emission, &d.normal,
              &d.temporalDiffuse, &d.temporalSpecular, &d.fast}) {
            next(*half, 4);
        }
        next(d.motion, 2);
        next(d.visibility, 2);
        next(d.direct, 4);
        next(d.temporalDirect, 4);
        next(d.filteredDiffuse, 4);
        next(d.filteredSpecular, 4);
        next(d.filteredDirect, 4);
    }
    if (has(req.flags, Readback::Pick)) {
        gpu::PickResult pick{};
        std::memcpy(&pick, bytes.subspan(req.layout.pick).data(), sizeof(pick));
        result.pick = PickHit{.hit = pick.hit != 0,
                              .entity = pick.entity,
                              .material = pick.material,
                              .position = Vec3d{req.origin.x + pick.position.x,
                                                req.origin.y + pick.position.y,
                                                req.origin.z + pick.position.z}};
    }
    if (req.hasProbe) {
        gpu::ProbeResult probe{};
        std::memcpy(&probe, bytes.subspan(req.layout.probe).data(), sizeof(probe));
        result.probeRadiance = Vec3{probe.radiance.x, probe.radiance.y, probe.radiance.z};
        result.probeNits = probe.luminance;
    }
    return result;
}

} // namespace kagami::renderer
