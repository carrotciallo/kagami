// SPDX-License-Identifier: Apache-2.0
// GPU decoding and mip-chain generation for TSNC neural texture sets. Each added set uploads its
// BC1 latent planes and 4.16 KiB FP16 MLP weights, decodes mip 0 and downsamples the full mip
// chain inside a transient device-local buffer, and copies all levels into standard ImageResources.

#include "renderer_impl.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kagami::renderer {
namespace {

constexpr std::uint64_t kSectionAlignment = 16;
constexpr std::uint32_t kMipTexelAlign = 4; // 16-byte aligned RGBA8 mip starts.
constexpr std::uint32_t kMaxChannelCount = 16;
constexpr std::uint32_t kDecodeTile = 8;
constexpr std::uint64_t kWeightBytes = std::uint64_t{gpu::kTsncWeightCount} * sizeof(std::uint16_t);

[[nodiscard]] constexpr std::uint32_t divUp(std::uint32_t n, std::uint32_t d) noexcept {
    return (n + d - 1U) / d;
}

[[nodiscard]] constexpr bool validExtent(std::uint32_t w, std::uint32_t h) noexcept {
    return w > 0 && h > 0 && (w % 4U) == 0 && (h % 4U) == 0;
}

[[nodiscard]] Result<void> validateLatents(std::span<const NeuralLatentPlane> latents) {
    if (latents.empty() || latents.size() > gpu::kTsncMaxLatents) {
        return makeError(ErrorCode::InvalidArgument,
                         "neural texture set latent count must be in [1, 5]");
    }
    for (const NeuralLatentPlane& plane : latents) {
        if (!validExtent(plane.width, plane.height)) {
            return makeError(ErrorCode::InvalidArgument,
                             "neural latent plane extent must be non-zero multiples of 4");
        }
        const std::size_t expected =
            (std::size_t{plane.width} / 4U) * (std::size_t{plane.height} / 4U) * 8U;
        if (plane.bc1Bytes.size() != expected) {
            return makeError(ErrorCode::InvalidArgument,
                             "neural latent plane BC1 byte size mismatch");
        }
    }
    return {};
}

[[nodiscard]] Result<void> validateMaps(std::span<const NeuralTextureMapDesc> maps,
                                        std::uint32_t channelCount) {
    if (maps.empty() || maps.size() > gpu::kTsncMaxMaps) {
        return makeError(ErrorCode::InvalidArgument,
                         "neural texture set map count must be in [1, 4]");
    }
    for (const NeuralTextureMapDesc& map : maps) {
        if (map.format != rhi::Format::Rgba8Unorm && map.format != rhi::Format::Rgba8Srgb) {
            return makeError(ErrorCode::InvalidArgument,
                             "neural texture map format must be Rgba8Unorm or Rgba8Srgb");
        }
        if (map.channelCount == 0 || map.channelCount > 4U ||
            map.channelOffset + map.channelCount > channelCount) {
            return makeError(ErrorCode::InvalidArgument,
                             "neural texture map channel range exceeds channelCount");
        }
        if (map.reconstructNormalZ && map.channelCount < 2U) {
            return makeError(ErrorCode::InvalidArgument,
                             "neural texture reconstructNormalZ requires at least 2 channels");
        }
    }
    return {};
}

[[nodiscard]] Result<void> validateNeuralSet(const NeuralTextureSetDesc& set) {
    if (!validExtent(set.width, set.height)) {
        return makeError(ErrorCode::InvalidArgument,
                         "neural texture set extent must be non-zero multiples of 4");
    }
    const auto mipLevels =
        static_cast<std::uint32_t>(std::bit_width(std::max(set.width, set.height)));
    if (mipLevels > kMaxImageMips) {
        return makeError(ErrorCode::InvalidArgument, "neural texture set exceeds kMaxImageMips");
    }
    if (set.channelCount == 0 || set.channelCount > kMaxChannelCount) {
        return makeError(ErrorCode::InvalidArgument,
                         "neural texture set channelCount must be in [1, 16]");
    }
    if (set.weightsFp16.size() != gpu::kTsncWeightCount) {
        return makeError(ErrorCode::InvalidArgument,
                         "neural texture set weight count does not match kTsncWeightCount");
    }
    if (auto ok = validateLatents(set.latents); !ok) {
        return ok;
    }
    return validateMaps(set.maps, set.channelCount);
}

[[nodiscard]] std::uint32_t mapFlagsOf(const NeuralTextureMapDesc& map) noexcept {
    std::uint32_t flags = 0;
    if (map.format == rhi::Format::Rgba8Srgb) {
        flags |= gpu::kTsncMapSrgb;
    }
    if (map.reconstructNormalZ) {
        flags |= gpu::kTsncMapReconstructNormalZ;
    }
    if (map.linearToSrgb) {
        flags |= gpu::kTsncMapLinearToSrgb;
    }
    return flags;
}

[[nodiscard]] std::uint32_t packMapDescriptor(const PendingNeuralSet::MapTarget& map) noexcept {
    return (map.channelOffset & 0xFFU) | ((map.channelCount & 0xFFU) << 8U) | (map.flags << 16U);
}

[[nodiscard]] bool hasActiveTarget(const PendingNeuralSet& set) noexcept {
    return std::ranges::any_of(
        set.maps, [](const PendingNeuralSet::MapTarget& m) { return m.texture.isValid(); });
}

[[nodiscard]] Result<std::uint64_t> planLayout(const NeuralTextureSetDesc& set,
                                               PendingNeuralSet& pending) {
    std::uint64_t stagingBytes = 0;
    for (const NeuralLatentPlane& plane : set.latents) {
        pending.latents.push_back(PendingNeuralSet::LatentPlane{.stagingOffset = stagingBytes});
        stagingBytes = alignUp(stagingBytes + plane.bc1Bytes.size(), kSectionAlignment);
    }
    pending.weightsStagingOffset = stagingBytes;
    stagingBytes = alignUp(stagingBytes + kWeightBytes, kSectionAlignment);

    std::uint64_t scratchTexels = 0;
    pending.maps.reserve(set.maps.size());
    for (const NeuralTextureMapDesc& map : set.maps) {
        PendingNeuralSet::MapTarget target{.channelOffset = map.channelOffset,
                                           .channelCount = map.channelCount,
                                           .flags = mapFlagsOf(map),
                                           .mipLevels = pending.mipLevels};
        for (std::uint32_t mip = 0; mip < pending.mipLevels; ++mip) {
            if (scratchTexels > std::numeric_limits<std::uint32_t>::max()) {
                return makeError(ErrorCode::InvalidArgument,
                                 "neural texture set scratch buffer exceeds uint32 texel range");
            }
            target.mipTexelOffsets.at(mip) = static_cast<std::uint32_t>(scratchTexels);
            const std::uint64_t w = std::max(set.width >> mip, 1U);
            const std::uint64_t h = std::max(set.height >> mip, 1U);
            scratchTexels = alignUp(scratchTexels + (w * h), std::uint64_t{kMipTexelAlign});
        }
        pending.maps.push_back(target);
    }
    pending.totalScratchBytes = scratchTexels * 4U;
    return stagingBytes;
}

void declareUploadPass(Renderer::Impl& r, std::size_t setIndex) {
    PendingNeuralSet& set = r.pendingNeuralSets[setIndex];
    set.stagingGraphId = r.graph.importBuffer(set.staging, rg::ImportDesc{.name = "tsnc_stage"});
    set.weightsGraphId = r.graph.importBuffer(set.weights, rg::ImportDesc{.name = "tsnc_weights"});
    for (PendingNeuralSet::LatentPlane& plane : set.latents) {
        plane.graphId = r.graph.importTexture(plane.texture, rg::ImportDesc{.name = "tsnc_latent"});
    }
    auto pass = r.graph.addPass(
        "tsnc_upload", rhi::QueueType::Graphics, [&r, setIndex](rg::PassContext& c) {
            const PendingNeuralSet& s = r.pendingNeuralSets[setIndex];
            const rhi::BufferHandle src = c.buffer(s.stagingGraphId);
            c.commands().copyBuffer(src, s.weightsStagingOffset, c.buffer(s.weightsGraphId), 0,
                                    kWeightBytes);
            for (const PendingNeuralSet::LatentPlane& plane : s.latents) {
                c.commands().copyBufferToTexture(src, plane.stagingOffset, c.texture(plane.graphId),
                                                 0);
            }
        });
    pass.read(set.stagingGraphId, rg::Access::TransferSrc);
    set.weightsGraphId = pass.write(set.weightsGraphId, rg::Access::TransferDst);
    for (PendingNeuralSet::LatentPlane& plane : set.latents) {
        plane.graphId = pass.write(plane.graphId, rg::Access::TransferDst);
    }
}

void declareDecodePass(Renderer::Impl& r, std::size_t setIndex) {
    constexpr auto kCompute = rg::ShaderStages::Compute;
    PendingNeuralSet& set = r.pendingNeuralSets[setIndex];
    set.scratchGraphId = r.graph.createBuffer(
        rhi::BufferDesc{.size = set.totalScratchBytes,
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferSrc,
                        .location = rhi::MemoryLocation::Device,
                        .category = rhi::MemoryCategory::TransientTargets,
                        .debugName = "tsnc_decode_scratch"});
    auto pass = r.graph.addPass(
        "tsnc_decode", rhi::QueueType::Graphics, [&r, setIndex](rg::PassContext& c) {
            const PendingNeuralSet& s = r.pendingNeuralSets[setIndex];
            gpu::TsncDecodeParams params{
                .weightsFp16 = r.device->bufferAddress(c.buffer(s.weightsGraphId)),
                .outputBuffer = r.device->bufferAddress(c.buffer(s.scratchGraphId)),
                .samplerSlot = r.device->samplerIndex(r.clampSampler),
                .width = s.width,
                .height = s.height,
                .latentCount = static_cast<std::uint32_t>(s.latents.size()),
                .mapCount = static_cast<std::uint32_t>(s.maps.size())};
            for (std::size_t k = 0; k < s.latents.size(); ++k) {
                params.latentTextures.at(k) =
                    r.device->sampledIndex(c.texture(s.latents[k].graphId));
            }
            for (std::size_t m = 0; m < s.maps.size(); ++m) {
                params.mapBaseOffset.at(m) = s.maps[m].mipTexelOffsets.at(0);
                params.mapPacked.at(m) = packMapDescriptor(s.maps[m]);
            }
            c.commands().bindPipeline(r.pipelines.tsncDecode);
            c.commands().pushConstants(params);
            c.commands().dispatch(divUp(s.width, kDecodeTile), divUp(s.height, kDecodeTile), 1);
        });
    pass.read(set.weightsGraphId, rg::Access::StorageRead, kCompute);
    for (const PendingNeuralSet::LatentPlane& plane : set.latents) {
        pass.read(plane.graphId, rg::Access::SampledRead, kCompute);
    }
    set.scratchGraphId = pass.write(set.scratchGraphId, rg::Access::StorageWrite, kCompute);
}

void declareMipGenPasses(Renderer::Impl& r, std::size_t setIndex) {
    constexpr auto kCompute = rg::ShaderStages::Compute;
    PendingNeuralSet& set = r.pendingNeuralSets[setIndex];
    for (std::uint32_t mip = 1; mip < set.mipLevels; ++mip) {
        auto pass = r.graph.addPass(
            "tsnc_mipgen", rhi::QueueType::Graphics, [&r, setIndex, mip](rg::PassContext& c) {
                const PendingNeuralSet& s = r.pendingNeuralSets[setIndex];
                const std::uint64_t baseAddr = r.device->bufferAddress(c.buffer(s.scratchGraphId));
                const std::uint32_t srcW = std::max(s.width >> (mip - 1U), 1U);
                const std::uint32_t srcH = std::max(s.height >> (mip - 1U), 1U);
                const std::uint32_t dstW = std::max(s.width >> mip, 1U);
                const std::uint32_t dstH = std::max(s.height >> mip, 1U);
                c.commands().bindPipeline(r.pipelines.tsncMipDownsample);
                for (const PendingNeuralSet::MapTarget& map : s.maps) {
                    if (!map.texture.isValid()) {
                        continue;
                    }
                    const gpu::TsncMipParams params{
                        .src = baseAddr + (std::uint64_t{map.mipTexelOffsets.at(mip - 1U)} * 4U),
                        .dst = baseAddr + (std::uint64_t{map.mipTexelOffsets.at(mip)} * 4U),
                        .srcWidth = srcW,
                        .srcHeight = srcH,
                        .dstWidth = dstW,
                        .dstHeight = dstH,
                        .flags = map.flags};
                    c.commands().pushConstants(params);
                    c.commands().dispatch(divUp(dstW, kDecodeTile), divUp(dstH, kDecodeTile), 1);
                }
            });
        set.scratchGraphId = pass.write(set.scratchGraphId, rg::Access::StorageWrite, kCompute);
    }
}

void declareCopyMipsPass(Renderer::Impl& r, std::size_t setIndex,
                         std::vector<rg::TextureId>& publishedTextures) {
    PendingNeuralSet& set = r.pendingNeuralSets[setIndex];
    for (PendingNeuralSet::MapTarget& map : set.maps) {
        if (map.texture.isValid()) {
            map.graphId = r.graph.importTexture(map.texture, rg::ImportDesc{.name = "tsnc_map"});
        }
    }
    auto pass = r.graph.addPass(
        "tsnc_copy_mips", rhi::QueueType::Graphics, [&r, setIndex](rg::PassContext& c) {
            const PendingNeuralSet& s = r.pendingNeuralSets[setIndex];
            const rhi::BufferHandle src = c.buffer(s.scratchGraphId);
            for (const PendingNeuralSet::MapTarget& map : s.maps) {
                if (!map.texture.isValid()) {
                    continue;
                }
                const rhi::TextureHandle dst = c.texture(map.graphId);
                for (std::uint32_t mip = 0; mip < map.mipLevels; ++mip) {
                    c.commands().copyBufferToTexture(
                        src, std::uint64_t{map.mipTexelOffsets.at(mip)} * 4U, dst, mip);
                }
            }
        });
    pass.sideEffect();
    pass.read(set.scratchGraphId, rg::Access::TransferSrc);
    for (PendingNeuralSet::MapTarget& map : set.maps) {
        if (map.texture.isValid()) {
            map.graphId = pass.write(map.graphId, rg::Access::TransferDst);
            publishedTextures.push_back(map.graphId);
        }
    }
}

} // namespace

Result<std::vector<ImageId>> Renderer::Impl::addNeuralTextureSet(const NeuralTextureSetDesc& set) {
    if (auto valid = validateNeuralSet(set); !valid) {
        return std::unexpected(valid.error());
    }
    const auto mipLevels =
        static_cast<std::uint32_t>(std::bit_width(std::max(set.width, set.height)));
    PendingNeuralSet pending{.width = set.width, .height = set.height, .mipLevels = mipLevels};
    const auto stagingBytes = planLayout(set, pending);
    if (!stagingBytes) {
        return std::unexpected(stagingBytes.error());
    }

    std::vector<ImageId> createdIds;
    createdIds.reserve(set.maps.size());
    const auto cleanup = [&] {
        device->destroyBuffer(pending.staging);
        device->destroyBuffer(pending.weights);
        for (const PendingNeuralSet::LatentPlane& plane : pending.latents) {
            device->destroyTexture(plane.texture);
        }
        for (const ImageId id : createdIds) {
            if (const ImageResource* img = images.get(id)) {
                device->destroyTexture(img->texture);
            }
            images.remove(id);
        }
    };

    auto staging = createStaging(*stagingBytes, "tsnc_staging");
    if (!staging) {
        return std::unexpected(staging.error());
    }
    pending.staging = *staging;

    auto weights = device->createBuffer(
        rhi::BufferDesc{.size = kWeightBytes,
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst,
                        .location = rhi::MemoryLocation::Device,
                        .category = rhi::MemoryCategory::Textures,
                        .debugName = "tsnc_weights"});
    if (!weights) {
        cleanup();
        return std::unexpected(weights.error());
    }
    pending.weights = *weights;

    const std::span<std::byte> mapped = device->mappedBytes(pending.staging);
    for (std::size_t i = 0; i < set.latents.size(); ++i) {
        const NeuralLatentPlane& plane = set.latents[i];
        auto tex = device->createTexture(
            rhi::TextureDesc{.width = plane.width,
                             .height = plane.height,
                             .mipLevels = 1,
                             .format = rhi::Format::Bc1RgbUnorm,
                             .usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::TransferDst,
                             .category = rhi::MemoryCategory::Textures,
                             .debugName = "tsnc_latent"});
        if (!tex) {
            cleanup();
            return std::unexpected(tex.error());
        }
        pending.latents[i].texture = *tex;
        std::memcpy(mapped.subspan(pending.latents[i].stagingOffset).data(), plane.bc1Bytes.data(),
                    plane.bc1Bytes.size());
    }
    std::memcpy(mapped.subspan(pending.weightsStagingOffset).data(), set.weightsFp16.data(),
                kWeightBytes);

    for (std::size_t i = 0; i < set.maps.size(); ++i) {
        const NeuralTextureMapDesc& map = set.maps[i];
        const std::string_view label = map.name.empty() ? set.name : map.name;
        ImageResource resource{.mipLevels = mipLevels,
                               .width = set.width,
                               .height = set.height,
                               .format = map.format,
                               .name = std::string(label)};
        auto tex = device->createTexture(
            rhi::TextureDesc{.width = set.width,
                             .height = set.height,
                             .mipLevels = mipLevels,
                             .format = map.format,
                             .usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::TransferDst,
                             .category = rhi::MemoryCategory::Textures,
                             .debugName = resource.name,
                             .concurrent = true});
        if (!tex) {
            cleanup();
            return std::unexpected(tex.error());
        }
        resource.texture = *tex;
        resource.sampled = device->sampledIndex(*tex);
        resource.uploadPending = true;
        auto id = images.emplace(std::move(resource));
        if (!id) {
            device->destroyTexture(*tex);
            cleanup();
            return std::unexpected(id.error());
        }
        createdIds.push_back(*id);
        pending.maps[i].image = *id;
        pending.maps[i].texture = *tex;
    }

    pendingNeuralSets.push_back(std::move(pending));
    return createdIds;
}

void Renderer::Impl::releasePendingNeuralSet(const PendingNeuralSet& pending) {
    device->destroyBuffer(pending.staging);
    device->destroyBuffer(pending.weights);
    for (const PendingNeuralSet::LatentPlane& plane : pending.latents) {
        device->destroyTexture(plane.texture);
    }
    for (const PendingNeuralSet::MapTarget& map : pending.maps) {
        if (map.image.isValid()) {
            if (ImageResource* image = images.get(map.image)) {
                image->uploadPending = false;
            }
        }
    }
}

void Renderer::Impl::cancelPendingNeuralImage(ImageId id) {
    std::erase_if(pendingNeuralSets, [this, id](PendingNeuralSet& set) {
        for (PendingNeuralSet::MapTarget& map : set.maps) {
            if (map.image == id) {
                map.image = {};
                map.texture = {};
            }
        }
        if (!hasActiveTarget(set)) {
            releasePendingNeuralSet(set);
            return true;
        }
        return false;
    });
}

void Renderer::Impl::declareNeuralDecodes(std::vector<rg::TextureId>& publishedTextures) {
    for (std::size_t setIndex = 0; setIndex < pendingNeuralSets.size(); ++setIndex) {
        if (!hasActiveTarget(pendingNeuralSets[setIndex])) {
            continue;
        }
        declareUploadPass(*this, setIndex);
        declareDecodePass(*this, setIndex);
        declareMipGenPasses(*this, setIndex);
        declareCopyMipsPass(*this, setIndex, publishedTextures);
    }
}

} // namespace kagami::renderer
