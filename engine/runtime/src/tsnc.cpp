// SPDX-License-Identifier: Apache-2.0
// .ktsnc binary container codec and renderer upload bridge for TSNC neural texture sets.

#include <kagami/core/binary_io.hpp>
#include <kagami/runtime/tsnc.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::runtime {
namespace {

constexpr std::uint32_t kFlagSrgb = 1U << 0U;
constexpr std::uint32_t kFlagReconstructNormalZ = 1U << 1U;
constexpr std::uint32_t kFlagLinearToSrgb = 1U << 2U;

[[nodiscard]] constexpr bool validExtent(std::uint32_t w, std::uint32_t h) noexcept {
    return w > 0 && h > 0 && (w % 4U) == 0 && (h % 4U) == 0;
}

[[nodiscard]] Result<void> validateMaps(std::span<const TsncMapDesc> maps,
                                        std::uint32_t channelCount) {
    if (maps.size() > gpu::kTsncMaxMaps) {
        return makeError(ErrorCode::InvalidArgument, "TSNC map count exceeds kTsncMaxMaps");
    }
    for (const TsncMapDesc& map : maps) {
        if (map.channelCount == 0 || map.channelCount > 4U ||
            map.channelOffset + map.channelCount > channelCount) {
            return makeError(ErrorCode::InvalidArgument,
                             "TSNC map channel range exceeds channelCount");
        }
        if (map.reconstructNormalZ && map.channelCount < 2U) {
            return makeError(ErrorCode::InvalidArgument,
                             "TSNC reconstructNormalZ requires at least 2 channels");
        }
    }
    return {};
}

[[nodiscard]] Result<void> validateSet(const TsncTextureSet& set) {
    if (!validExtent(set.width, set.height)) {
        return makeError(ErrorCode::InvalidArgument,
                         "TSNC asset extent must be non-zero multiples of 4");
    }
    if (set.channelCount == 0 || set.channelCount > kTsncOutputDim) {
        return makeError(ErrorCode::InvalidArgument, "TSNC channelCount must be in [1, 16]");
    }
    if (set.latents.empty() || set.latents.size() > gpu::kTsncMaxLatents) {
        return makeError(ErrorCode::InvalidArgument, "TSNC latent count must be in [1, 5]");
    }
    for (const TsncLatentPlane& plane : set.latents) {
        if (!validExtent(plane.width, plane.height)) {
            return makeError(ErrorCode::InvalidArgument,
                             "TSNC latent extent must be non-zero multiples of 4");
        }
        if (plane.bc1Bytes.size() != tsncPlaneBytes(plane.width, plane.height)) {
            return makeError(ErrorCode::InvalidArgument, "TSNC BC1 plane byte size mismatch");
        }
    }
    return validateMaps(set.maps, set.channelCount);
}

[[nodiscard]] Result<std::vector<TsncMapDesc>> readMapTable(BinaryReader& in,
                                                            std::uint32_t channelCount) {
    const std::uint32_t mapCount = in.u32();
    if (!in.ok() || mapCount > gpu::kTsncMaxMaps) {
        return makeError(ErrorCode::InvalidArgument, "invalid TSNC map table header");
    }
    std::vector<TsncMapDesc> maps;
    maps.reserve(mapCount);
    for (std::uint32_t i = 0; i < mapCount; ++i) {
        const std::uint32_t chOff = in.u32();
        const std::uint32_t chCnt = in.u32();
        const std::uint32_t flags = in.u32();
        if (!in.ok()) {
            return makeError(ErrorCode::InvalidArgument, "truncated TSNC map entry");
        }
        maps.push_back(TsncMapDesc{.channelOffset = chOff,
                                   .channelCount = chCnt,
                                   .srgb = (flags & kFlagSrgb) != 0U,
                                   .reconstructNormalZ = (flags & kFlagReconstructNormalZ) != 0U,
                                   .linearToSrgb = (flags & kFlagLinearToSrgb) != 0U});
    }
    if (auto valid = validateMaps(maps, channelCount); !valid) {
        return std::unexpected(valid.error());
    }
    return maps;
}

[[nodiscard]] Result<std::vector<TsncLatentPlane>> readLatentPlanes(BinaryReader& in,
                                                                    std::uint32_t latentCount) {
    std::vector<TsncLatentPlane> latents;
    latents.reserve(latentCount);
    for (std::uint32_t i = 0; i < latentCount; ++i) {
        const std::uint32_t pw = in.u32();
        const std::uint32_t ph = in.u32();
        const std::uint32_t byteSize = in.u32();
        if (!in.ok() || !validExtent(pw, ph)) {
            return makeError(ErrorCode::InvalidArgument, "invalid TSNC plane header");
        }
        const std::size_t expected = tsncPlaneBytes(pw, ph);
        if (byteSize != expected) {
            return makeError(ErrorCode::InvalidArgument, "TSNC plane byte size mismatch");
        }
        const std::span<const std::byte> data = in.bytes(expected);
        if (!in.ok()) {
            return makeError(ErrorCode::InvalidArgument, "truncated TSNC plane data");
        }
        TsncLatentPlane plane{.width = pw, .height = ph};
        plane.bc1Bytes.assign(data.begin(), data.end());
        latents.push_back(std::move(plane));
    }
    return latents;
}

} // namespace

Result<std::vector<std::byte>> writeTsnc(const TsncTextureSet& set) {
    if (auto valid = validateSet(set); !valid) {
        return std::unexpected(valid.error());
    }
    const bool hasMaps = !set.maps.empty();
    BinaryWriter out;
    out.u32(kTsncMagic);
    out.u32(hasMaps ? kTsncVersion2 : kTsncVersion1);
    out.u32(set.width);
    out.u32(set.height);
    out.u32(set.channelCount);
    out.u32(static_cast<std::uint32_t>(set.latents.size()));
    if (hasMaps) {
        out.u32(static_cast<std::uint32_t>(set.maps.size()));
        for (const TsncMapDesc& map : set.maps) {
            const std::uint32_t flags = (map.srgb ? kFlagSrgb : 0U) |
                                        (map.reconstructNormalZ ? kFlagReconstructNormalZ : 0U) |
                                        (map.linearToSrgb ? kFlagLinearToSrgb : 0U);
            out.u32(map.channelOffset);
            out.u32(map.channelCount);
            out.u32(flags);
        }
    }
    for (const TsncLatentPlane& plane : set.latents) {
        out.u32(plane.width);
        out.u32(plane.height);
        out.u32(static_cast<std::uint32_t>(plane.bc1Bytes.size()));
        out.bytes(plane.bc1Bytes);
    }
    out.bytes(std::as_bytes(std::span<const std::uint16_t>(set.weightsFp16)));
    return out.take();
}

Result<TsncTextureSet> readTsnc(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    const std::uint32_t magic = in.u32();
    const std::uint32_t version = in.u32();
    const std::uint32_t width = in.u32();
    const std::uint32_t height = in.u32();
    const std::uint32_t channelCount = in.u32();
    const std::uint32_t latentCount = in.u32();
    if (!in.ok()) {
        return makeError(ErrorCode::InvalidArgument, "truncated TSNC header");
    }
    if (magic != kTsncMagic || (version != kTsncVersion1 && version != kTsncVersion2)) {
        return makeError(ErrorCode::InvalidArgument, "invalid TSNC magic or version");
    }
    if (!validExtent(width, height) || channelCount == 0 || channelCount > kTsncOutputDim ||
        latentCount == 0 || latentCount > gpu::kTsncMaxLatents) {
        return makeError(ErrorCode::InvalidArgument, "invalid TSNC header dimensions");
    }

    TsncTextureSet set{.width = width, .height = height, .channelCount = channelCount};
    if (version == kTsncVersion2) {
        auto maps = readMapTable(in, channelCount);
        if (!maps) {
            return std::unexpected(maps.error());
        }
        set.maps = std::move(*maps);
    }

    auto latents = readLatentPlanes(in, latentCount);
    if (!latents) {
        return std::unexpected(latents.error());
    }
    set.latents = std::move(*latents);

    const std::size_t weightBytes = set.weightsFp16.size() * sizeof(std::uint16_t);
    if (in.remaining() != weightBytes) {
        return makeError(ErrorCode::InvalidArgument, "TSNC weight section size mismatch");
    }
    const std::span<const std::byte> weightSpan = in.bytes(weightBytes);
    std::memcpy(set.weightsFp16.data(), weightSpan.data(), weightBytes);
    return set;
}

Result<std::vector<renderer::ImageId>>
uploadTsncTextureSet(renderer::Renderer& renderer, const TsncTextureSet& set,
                     std::span<const TsncMapDesc> overrideMaps, std::string_view name) {
    const std::span<const TsncMapDesc> activeMaps =
        overrideMaps.empty() ? std::span<const TsncMapDesc>(set.maps) : overrideMaps;
    if (activeMaps.empty()) {
        return makeError(ErrorCode::InvalidArgument,
                         "uploadTsncTextureSet requires at least one map descriptor");
    }

    std::vector<renderer::NeuralLatentPlane> latents;
    latents.reserve(set.latents.size());
    for (const TsncLatentPlane& plane : set.latents) {
        latents.push_back(renderer::NeuralLatentPlane{
            .width = plane.width, .height = plane.height, .bc1Bytes = plane.bc1Bytes});
    }

    std::vector<renderer::NeuralTextureMapDesc> maps;
    maps.reserve(activeMaps.size());
    for (const TsncMapDesc& map : activeMaps) {
        maps.push_back(renderer::NeuralTextureMapDesc{.channelOffset = map.channelOffset,
                                                      .channelCount = map.channelCount,
                                                      .format = map.srgb ? rhi::Format::Rgba8Srgb
                                                                         : rhi::Format::Rgba8Unorm,
                                                      .reconstructNormalZ = map.reconstructNormalZ,
                                                      .linearToSrgb = map.linearToSrgb,
                                                      .name = name});
    }

    return renderer.addNeuralTextureSet(
        renderer::NeuralTextureSetDesc{.width = set.width,
                                       .height = set.height,
                                       .channelCount = set.channelCount,
                                       .latents = latents,
                                       .weightsFp16 = set.weightsFp16,
                                       .maps = maps,
                                       .name = name});
}

} // namespace kagami::runtime
