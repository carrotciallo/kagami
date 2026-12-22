// SPDX-License-Identifier: Apache-2.0
// KTX 2.0 (Khronos KTX File Format Specification 2.0): header, level index, a basic Data Format
// Descriptor, then mip levels stored smallest first, each 16-byte aligned (lcm of the 16-byte
// block size and 4).

#include <kagami/core/binary_io.hpp>
#include <kagami/runtime/ktx2.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <format>

namespace kagami::runtime {
namespace {

constexpr std::array<std::uint8_t, 12> kIdentifier{0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32,
                                                   0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};
constexpr std::uint32_t kHeaderBytes = 80;       // identifier + 9 u32 + 4 u32 + 2 u64 index
constexpr std::uint32_t kLevelEntryBytes = 24;   // byteOffset, byteLength, uncompressedByteLength
constexpr std::uint32_t kDfdBytes = 4 + 24 + 16; // total size + basic block with one sample
constexpr std::uint64_t kLevelAlignment = 16;
constexpr std::uint32_t kBlockBytes = 16;

// VkFormat values (the runtime cannot include Vulkan headers, AGENTS.md §1.3).
constexpr std::uint32_t kVkBc6hUfloat = 143;
constexpr std::uint32_t kVkBc7Unorm = 145;
constexpr std::uint32_t kVkBc7Srgb = 146;

// Khronos Data Format Specification 1.3 basic descriptor values.
constexpr std::uint8_t kModelBc6h = 131;
constexpr std::uint8_t kModelBc7 = 134;
constexpr std::uint8_t kPrimariesBt709 = 1;
constexpr std::uint8_t kTransferLinear = 1;
constexpr std::uint8_t kTransferSrgb = 2;
constexpr std::uint8_t kSampleFloat = 0x80;

struct FormatInfo {
    std::uint32_t vkFormat;
    std::uint8_t model;
    std::uint8_t primaries;
    std::uint8_t transfer;
    std::uint8_t channelFlags;
    std::uint32_t sampleUpper;
};

FormatInfo formatInfo(TextureFormat format) {
    switch (format) {
    case TextureFormat::Bc7Unorm:
        return {kVkBc7Unorm, kModelBc7, 0, kTransferLinear, 0, 0xFFFFFFFFU};
    case TextureFormat::Bc7Srgb:
        return {kVkBc7Srgb, kModelBc7, kPrimariesBt709, kTransferSrgb, 0, 0xFFFFFFFFU};
    case TextureFormat::Bc6hUfloat:
        return {kVkBc6hUfloat,   kModelBc6h,   0,
                kTransferLinear, kSampleFloat, std::bit_cast<std::uint32_t>(1.0F)};
    }
    return {};
}

std::optional<TextureFormat> fromVkFormat(std::uint32_t vkFormat) {
    for (const TextureFormat format :
         {TextureFormat::Bc7Unorm, TextureFormat::Bc7Srgb, TextureFormat::Bc6hUfloat}) {
        if (formatInfo(format).vkFormat == vkFormat) {
            return format;
        }
    }
    return std::nullopt;
}

std::uint64_t alignUp(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

void writeDfd(BinaryWriter& out, const FormatInfo& info) {
    out.u32(kDfdBytes);
    out.u32(0);                              // vendorId 0 (Khronos), descriptorType 0 (basic)
    out.u32(2U | ((kDfdBytes - 4U) << 16U)); // versionNumber 2, descriptorBlockSize
    out.u32(info.model | (std::uint32_t{info.primaries} << 8U) |
            (std::uint32_t{info.transfer} << 16U)); // flags 0: straight alpha
    out.u32(3U | (3U << 8U));                       // texelBlockDimension 4x4x1x1 (value - 1)
    out.u32(kBlockBytes);                           // bytesPlane0..3
    out.u32(0);                                     // bytesPlane4..7
    out.u32((127U << 16U) | (std::uint32_t{info.channelFlags} << 24U)); // bitOffset 0, 128 bits
    out.u32(0);                                                         // samplePosition0..3
    out.u32(0);                                                         // sampleLower
    out.u32(info.sampleUpper);
}

} // namespace

std::size_t ktx2LevelBytes(std::uint32_t width, std::uint32_t height,
                           std::uint32_t level) noexcept {
    const std::uint32_t w = std::max(width >> level, 1U);
    const std::uint32_t h = std::max(height >> level, 1U);
    return ((std::size_t{w} + 3) / 4) * ((std::size_t{h} + 3) / 4) * kBlockBytes;
}

std::vector<std::byte> writeKtx2(const Ktx2Image& image) {
    const FormatInfo info = formatInfo(image.format);
    const auto levelCount = static_cast<std::uint32_t>(image.levels.size());
    const std::uint32_t dfdOffset = kHeaderBytes + (levelCount * kLevelEntryBytes);

    // Levels are stored smallest first.
    std::vector<std::uint64_t> offsets(levelCount);
    std::uint64_t cursor = dfdOffset + kDfdBytes;
    for (std::uint32_t i = levelCount; i-- > 0;) {
        cursor = alignUp(cursor, kLevelAlignment);
        offsets[i] = cursor;
        cursor += image.levels[i].size();
    }

    BinaryWriter out;
    out.bytes(std::as_bytes(std::span(kIdentifier)));
    out.u32(info.vkFormat);
    out.u32(1); // typeSize for block-compressed formats
    out.u32(image.width);
    out.u32(image.height);
    out.u32(0); // pixelDepth
    out.u32(0); // layerCount
    out.u32(1); // faceCount
    out.u32(levelCount);
    out.u32(0); // supercompressionScheme
    out.u32(dfdOffset);
    out.u32(kDfdBytes);
    out.u32(0); // kvdByteOffset
    out.u32(0); // kvdByteLength
    out.u64(0); // sgdByteOffset
    out.u64(0); // sgdByteLength
    for (std::uint32_t i = 0; i < levelCount; ++i) {
        out.u64(offsets[i]);
        out.u64(image.levels[i].size());
        out.u64(image.levels[i].size());
    }
    writeDfd(out, info);
    for (std::uint32_t i = levelCount; i-- > 0;) {
        while (out.size() < offsets[i]) {
            out.u8(0);
        }
        out.bytes(image.levels[i]);
    }
    return out.take();
}

Result<Ktx2Layout> readKtx2Layout(std::span<const std::byte> header, std::uint64_t fileSize) {
    const auto invalid = [](std::string_view what) {
        return makeError(ErrorCode::InvalidArgument, std::format("KTX2: {}", what));
    };
    BinaryReader in(header);
    const std::span<const std::byte> identifier = in.bytes(kIdentifier.size());
    if (!in.ok() || !std::ranges::equal(identifier, std::as_bytes(std::span(kIdentifier)))) {
        return invalid("not a KTX 2.0 file");
    }
    const std::uint32_t vkFormat = in.u32();
    (void)in.u32(); // typeSize
    Ktx2Layout layout;
    layout.width = in.u32();
    layout.height = in.u32();
    const std::uint32_t depth = in.u32();
    const std::uint32_t layers = in.u32();
    const std::uint32_t faces = in.u32();
    const std::uint32_t levelCount = in.u32();
    const std::uint32_t supercompression = in.u32();
    for (int i = 0; i < 4; ++i) {
        (void)in.u32(); // DFD and KVD ranges
    }
    (void)in.u64(); // SGD range
    (void)in.u64();
    const std::optional<TextureFormat> format = fromVkFormat(vkFormat);
    if (!in.ok() || !format) {
        return invalid("unsupported vkFormat");
    }
    layout.format = *format;
    const auto maxLevels =
        static_cast<std::uint32_t>(std::bit_width(std::max(layout.width, layout.height)));
    if (layout.width == 0 || layout.height == 0 || depth != 0 || layers != 0 || faces != 1 ||
        supercompression != 0 || levelCount == 0 || levelCount > maxLevels) {
        return invalid("only 2D, single-face, uncompressed mip chains are supported");
    }
    for (std::uint32_t level = 0; level < levelCount; ++level) {
        const std::uint64_t offset = in.u64();
        const std::uint64_t length = in.u64();
        (void)in.u64();
        if (!in.ok() || length != ktx2LevelBytes(layout.width, layout.height, level) ||
            offset > fileSize || length > fileSize - offset) {
            return invalid(std::format("level {} is out of bounds or mis-sized", level));
        }
        layout.levels.push_back(Ktx2Level{.offset = offset, .length = length});
    }
    return layout;
}

Result<Ktx2Image> readKtx2(std::span<const std::byte> bytes) {
    auto layout = readKtx2Layout(bytes, bytes.size());
    if (!layout) {
        return std::unexpected(layout.error());
    }
    Ktx2Image image{.format = layout->format, .width = layout->width, .height = layout->height};
    for (const Ktx2Level& level : layout->levels) {
        const auto data = bytes.subspan(level.offset, level.length);
        image.levels.emplace_back(data.begin(), data.end());
    }
    return image;
}

} // namespace kagami::runtime
