// SPDX-License-Identifier: Apache-2.0
// Pick pass and readback copies of a frame, and their host-side decoding.

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <tuple>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;

[[nodiscard]] ReadbackLayout readbackLayout(platform::Extent extent) {
    const std::uint64_t pixels = std::uint64_t{extent.width} * extent.height;
    ReadbackLayout l;
    l.radiance = 0;
    l.display = l.radiance + (pixels * 16);
    // RG32 copies need 8-byte texel alignment even when width * height is odd.
    l.motion = (l.display + (pixels * 4) + 7) & ~std::uint64_t{7};
    l.visibility = l.motion + (pixels * 8);
    l.depth = l.visibility + (pixels * 8);
    l.pick = l.depth + (pixels * 4);
    l.size = l.pick + sizeof(gpu::PickResult);
    return l;
}

} // namespace

Result<ReadbackLayout> Renderer::Impl::declareReadbacks(const FrameTarget& target,
                                                        FrameSlot& slot) {
    const Readback flags = target.readbacks;
    const ReadbackLayout layout = readbackLayout(frameExtent);
    if (slot.readbackCapacity < layout.size) {
        device->destroyBuffer(slot.readback);
        auto buffer = device->createBuffer(
            rhi::BufferDesc{.size = layout.size,
                            .usage = rhi::BufferUsage::TransferDst | rhi::BufferUsage::Storage,
                            .location = rhi::MemoryLocation::Readback,
                            .category = rhi::MemoryCategory::Staging,
                            .debugName = "readback"});
        if (!buffer) {
            slot.readbackCapacity = 0;
            return std::unexpected(buffer.error());
        }
        slot.readback = *buffer;
        slot.readbackCapacity = layout.size;
    }
    ids.readback = graph.importBuffer(slot.readback, rg::ImportDesc{.name = "readback"});

    if (has(flags, Readback::Pick)) {
        pickPixel = {std::min(target.pickPixel[0], frameExtent.width - 1),
                     std::min(target.pickPixel[1], frameExtent.height - 1)};
        const std::uint64_t result = device->bufferAddress(slot.readback) + layout.pick;
        auto pass =
            graph.addPass("pick", rhi::QueueType::Graphics, [this, result](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.pick);
                c.commands().pushConstants(
                    gpu::PickParams{.frame = frameAddress,
                                    .result = result,
                                    .visibility = storageSlot(c, ids.visibility),
                                    .position = storageSlot(c, ids.gbuffer[0]),
                                    .pixel = {pickPixel[0], pickPixel[1]}});
                c.commands().dispatch(1, 1, 1);
            });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        pass.read(ids.visibility, rg::Access::StorageRead, kCompute);
        pass.read(ids.gbuffer[0], rg::Access::StorageRead, kCompute);
        ids.readback = pass.write(ids.readback, rg::Access::StorageWrite, kCompute);
    }

    struct Copy {
        Readback flag;
        rg::TextureId texture;
    };
    const std::array copies{Copy{Readback::Radiance, ids.radiance},
                            Copy{Readback::Display, ids.target}, Copy{Readback::Motion, ids.motion},
                            Copy{Readback::Visibility, ids.visibility},
                            Copy{Readback::Depth, ids.depth}};
    if (std::ranges::any_of(copies, [&](const Copy& c) { return has(flags, c.flag); })) {
        auto pass =
            graph.addPass("readback", rhi::QueueType::Graphics, [this, flags](rg::PassContext& c) {
                const ReadbackLayout offsets = readbackLayout(frameExtent);
                const std::array sources{
                    std::tuple{Readback::Radiance, ids.radiance, offsets.radiance},
                    std::tuple{Readback::Display, ids.target, offsets.display},
                    std::tuple{Readback::Motion, ids.motion, offsets.motion},
                    std::tuple{Readback::Visibility, ids.visibility, offsets.visibility},
                    std::tuple{Readback::Depth, ids.depth, offsets.depth}};
                for (const auto& [flag, texture, offset] : sources) {
                    if (has(flags, flag)) {
                        c.commands().copyTextureToBuffer(c.texture(texture), 0,
                                                         c.buffer(ids.readback), offset);
                    }
                }
            });
        for (const Copy& copy : copies) {
            if (has(flags, copy.flag)) {
                pass.read(copy.texture, rg::Access::TransferSrc);
            }
        }
        ids.readback = pass.write(ids.readback, rg::Access::TransferDst);
    }
    graph.exportBuffer(ids.readback, rg::ResourceState{.access = rg::Access::HostRead});
    return layout;
}

Result<FrameReadback> Renderer::Impl::takeReadback() {
    if (!readback.valid) {
        return makeError(ErrorCode::NotFound, "no frame requested readbacks");
    }
    if (auto r = device->wait(readback.done); !r) {
        return std::unexpected(r.error());
    }
    const ReadbackRequest& req = readback;
    const std::span<const std::byte> bytes = device->mappedBytes(slots[req.slot].readback);
    const std::size_t pixels = std::size_t{req.extent.width} * req.extent.height;
    FrameReadback result;
    result.width = req.extent.width;
    result.height = req.extent.height;
    result.encoding = req.encoding;
    const auto copy = [&](auto& vector, std::uint64_t offset, std::size_t count) {
        vector.resize(count);
        std::memcpy(vector.data(), bytes.subspan(offset).data(), count * sizeof(vector[0]));
    };
    if (has(req.flags, Readback::Radiance)) {
        copy(result.radiance, req.layout.radiance, pixels * 4);
    }
    if (has(req.flags, Readback::Display)) {
        copy(result.display, req.layout.display, pixels);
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
    return result;
}

} // namespace kagami::renderer
