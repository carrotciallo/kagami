// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/binary_io.hpp>
#include <kagami/runtime/nav_tiles.hpp>

#include <cstdint>
#include <utility>

namespace kagami::runtime {
namespace {

constexpr std::uint32_t kMagic = 0x56414E4BU; // "KNAV"
constexpr std::uint32_t kVersion = 1;
constexpr std::size_t kHashBytes = 16;

void writeHash(BinaryWriter& out, const Hash128& hash) {
    out.u64(hash.high);
    out.u64(hash.low);
}

[[nodiscard]] Hash128 readHash(BinaryReader& in) {
    const std::uint64_t high = in.u64();
    return {.high = high, .low = in.u64()};
}

} // namespace

std::vector<std::byte> writeNavTiles(const NavTiles& tiles) {
    BinaryWriter out;
    out.u32(kMagic);
    out.u32(kVersion);
    out.u32(static_cast<std::uint32_t>(tiles.size()));
    for (const auto& [key, data] : tiles) {
        writeHash(out, key);
        out.u32(static_cast<std::uint32_t>(data.size()));
        out.bytes(data);
    }
    writeHash(out, hash128(out.view()));
    return out.take();
}

Result<NavTiles> readNavTiles(std::span<const std::byte> bytes) {
    const auto damaged = [] {
        return makeError(ErrorCode::InvalidArgument, "the navigation tiles are damaged");
    };
    if (bytes.size() < kHashBytes) {
        return damaged();
    }
    // Detour trusts its tiles, so the hash comes first.
    const std::span<const std::byte> content = bytes.first(bytes.size() - kHashBytes);
    BinaryReader end(bytes.last(kHashBytes));
    if (readHash(end) != hash128(content)) {
        return damaged();
    }
    BinaryReader in(content);
    if (in.u32() != kMagic || in.u32() != kVersion) {
        return makeError(ErrorCode::InvalidArgument, "the navigation tiles have another version");
    }
    NavTiles tiles;
    const std::uint32_t count = in.u32();
    for (std::uint32_t i = 0; i < count && in.ok(); ++i) {
        const Hash128 key = readHash(in);
        const std::span<const std::byte> data = in.bytes(in.u32());
        tiles.emplace(key, std::vector<std::byte>(data.begin(), data.end()));
    }
    return in.ok() && in.remaining() == 0 ? Result<NavTiles>(std::move(tiles)) : damaged();
}

} // namespace kagami::runtime
