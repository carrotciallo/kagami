// SPDX-License-Identifier: Apache-2.0
// XXH3 content hashes, GUID text/derivation, and the little-endian binary streams.

#include <kagami/core/binary_io.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/hash.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <ostream>
#include <span>
#include <string>

using kagami::BinaryReader;
using kagami::BinaryWriter;
using kagami::Guid;

TEST_CASE("XXH3 hashes match the reference vectors") {
    // xxHash's published values for the empty input with seed 0.
    CHECK(kagami::hash64({}) == 0x2D06800538D394C2ULL);
    const kagami::Hash128 empty = kagami::hash128(std::span<const std::byte>{});
    CHECK(empty.high == 0x99AA06D3014798D8ULL);
    CHECK(empty.low == 0x6001C324468D497FULL);
    CHECK(kagami::toHex(empty) == "99aa06d3014798d86001c324468d497f");
    CHECK(kagami::hash128("kagami") != kagami::hash128("kagamj"));
    CHECK(kagami::hash128("kagami", 1) != kagami::hash128("kagami", 2));
}

TEST_CASE("XXH3 segmented hashing matches a contiguous stream") {
    std::array<std::byte, 1297> bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<std::byte>((i * 17U) % 251U);
    }
    for (const std::size_t size : {0U, 16U, 240U, 241U, 1297U}) {
        const auto stream = std::span<const std::byte>(bytes).first(size);
        const auto split = size / 3;
        const std::array parts{stream.first(split), std::span<const std::byte>{},
                               stream.subspan(split, split), stream.subspan(2 * split)};
        for (const std::uint64_t seed : {0U, 42U}) {
            CAPTURE(size);
            CAPTURE(seed);
            CHECK(kagami::hash128(parts, seed) == kagami::hash128(stream, seed));
        }
    }
}

TEST_CASE("GUIDs round-trip through canonical text and reject malformed input") {
    const Guid guid{.high = 0x0123456789ABCDEFULL, .low = 0xFEDCBA9876543210ULL};
    const std::string text = kagami::toString(guid);
    CHECK(text == "01234567-89ab-cdef-fedc-ba9876543210");
    CHECK(kagami::parseGuid(text) == guid);
    CHECK(kagami::parseGuid("01234567-89AB-CDEF-FEDC-BA9876543210") == guid);
    CHECK_FALSE(kagami::parseGuid("01234567-89ab-cdef-fedc-ba987654321").has_value());
    CHECK_FALSE(kagami::parseGuid("01234567_89ab-cdef-fedc-ba9876543210").has_value());
    CHECK_FALSE(kagami::parseGuid("0123456g-89ab-cdef-fedc-ba9876543210").has_value());
    CHECK(Guid{}.isNull());
}

TEST_CASE("derived GUIDs are stable UUIDv8 values; random GUIDs are UUIDv4") {
    const Guid parent = kagami::randomGuid();
    CHECK(((parent.high >> 12U) & 0xFU) == 4);
    CHECK((parent.low >> 62U) == 2); // RFC 9562 variant 10xx
    const Guid child = kagami::deriveGuid(parent, "mesh/0");
    CHECK(child == kagami::deriveGuid(parent, "mesh/0"));
    CHECK(child != kagami::deriveGuid(parent, "mesh/1"));
    CHECK(((child.high >> 12U) & 0xFU) == 8);
    CHECK((child.low >> 62U) == 2);
    CHECK(parent != kagami::randomGuid());
}

TEST_CASE("binary streams round-trip scalars and fail sticky on overrun") {
    BinaryWriter out;
    out.u8(7);
    out.u32(0xDEADBEEFU);
    out.u64(0x0102030405060708ULL);
    out.i32(-5);
    out.f32(1.5F);
    out.f64(-2.25);
    out.string("hi");
    CHECK(out.size() == 1 + 4 + 8 + 4 + 4 + 8 + 4 + 2);
    CHECK(out.view()[1] == std::byte{0xEF}); // little-endian

    BinaryReader in(out.view());
    CHECK(in.u8() == 7);
    CHECK(in.u32() == 0xDEADBEEFU);
    CHECK(in.u64() == 0x0102030405060708ULL);
    CHECK(in.i32() == -5);
    CHECK(in.f32() == 1.5F);
    CHECK(in.f64() == -2.25);
    CHECK(in.string() == "hi");
    CHECK(in.ok());
    CHECK(in.remaining() == 0);
    CHECK(in.u32() == 0);
    CHECK_FALSE(in.ok());
    CHECK(in.u8() == 0); // stays failed

    const std::array<std::byte, 2> shortInput{};
    BinaryReader truncated(shortInput);
    CHECK(truncated.bytes(3).empty());
    CHECK_FALSE(truncated.ok());
}

TEST_CASE("binary writer can reuse storage without retaining previous bytes") {
    BinaryWriter out;
    out.string("previous record");
    out.u64(0x0123456789ABCDEFULL);
    out.clear();
    CHECK(out.size() == 0);
    CHECK(out.view().empty());
    out.u32(0xDEADBEEFU);
    out.f64(-2.25);
    BinaryWriter expected;
    expected.u32(0xDEADBEEFU);
    expected.f64(-2.25);
    CHECK(std::ranges::equal(out.view(), expected.view()));
}

TEST_CASE("binary streams round-trip GUIDs, hashes and vectors") {
    const Guid guid{.high = 0x0123456789ABCDEFULL, .low = 0xFEDCBA9876543210ULL};
    const kagami::Hash128 hash{.high = 0x1122334455667788ULL, .low = 0x99AABBCCDDEEFF00ULL};
    const kagami::Vec3 v3{.x = 1.25F, .y = -2.5F, .z = 3.75F};
    const kagami::Vec3d v3d{.x = -4.5, .y = 5.25, .z = -6.125};

    BinaryWriter out;
    out.guid(guid);
    out.hash128(hash);
    out.vec3(v3);
    out.vec3d(v3d);
    CHECK(out.size() == 16 + 16 + 12 + 24);

    BinaryReader in(out.view());
    CHECK(in.guid() == guid);
    CHECK(in.hash128() == hash);
    const kagami::Vec3 rv3 = in.vec3();
    CHECK(rv3.x == v3.x);
    CHECK(rv3.y == v3.y);
    CHECK(rv3.z == v3.z);
    const kagami::Vec3d rv3d = in.vec3d();
    CHECK(rv3d.x == v3d.x);
    CHECK(rv3d.y == v3d.y);
    CHECK(rv3d.z == v3d.z);
    CHECK(in.ok());
    CHECK(in.remaining() == 0);

    BinaryReader shortGuid(out.view().first(12));
    CHECK(shortGuid.guid().isNull());
    CHECK_FALSE(shortGuid.ok());
}
