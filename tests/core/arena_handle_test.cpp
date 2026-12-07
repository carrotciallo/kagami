// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/arena.hpp>
#include <kagami/core/handle.hpp>

#include <doctest/doctest.h>

#include <cstdint>
#include <string>
#include <unordered_set>

namespace {

struct alignas(32) Wide {
    std::uint64_t value = 0;
};

struct TextureTag {};

} // namespace

TEST_CASE("LinearArena honours alignment, capacity and rewind") {
    kagami::LinearArena arena(256);
    CHECK(arena.capacity() == 256);

    auto* byte = arena.allocateArray<std::uint8_t>(1);
    REQUIRE(byte != nullptr);
    auto* wide = arena.create<Wide>(Wide{42});
    REQUIRE(wide != nullptr);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): verify pointer alignment
    CHECK(reinterpret_cast<std::uintptr_t>(wide) % alignof(Wide) == 0);
    CHECK(wide->value == 42);
    CHECK(arena.used() == 32 + sizeof(Wide));

    const auto marker = arena.mark();
    CHECK(arena.allocate(150, 1) != nullptr);
    CHECK(arena.allocate(64, 1) == nullptr); // exhausted
    arena.rewind(marker);
    CHECK(arena.used() == marker.offset);
    CHECK(arena.allocate(64, 1) != nullptr);

    arena.reset();
    CHECK(arena.used() == 0);
    CHECK(arena.allocateArray<std::uint64_t>(SIZE_MAX / 4) == nullptr); // overflow guard
}

TEST_CASE("LinearArena move transfers ownership") {
    kagami::LinearArena a(128);
    CHECK(a.allocate(16, 16) != nullptr);
    const kagami::LinearArena b(std::move(a));
    CHECK(b.capacity() == 128);
    CHECK(b.used() == 16);
}

TEST_CASE("HandlePool detects stale handles and reuses slots") {
    kagami::HandlePool<std::string, TextureTag> pool(2);
    const auto first = pool.emplace("albedo");
    REQUIRE(first.has_value());
    const auto second = pool.emplace("normal");
    REQUIRE(second.has_value());
    CHECK(pool.size() == 2);

    const auto full = pool.emplace("roughness");
    REQUIRE_FALSE(full.has_value());
    CHECK((full.error().code == kagami::ErrorCode::OutOfMemory));

    REQUIRE(pool.get(*first) != nullptr);
    CHECK(*pool.get(*first) == "albedo");
    CHECK(pool.remove(*first));
    CHECK_FALSE(pool.remove(*first));
    CHECK(pool.get(*first) == nullptr);

    const auto reused = pool.emplace("height");
    REQUIRE(reused.has_value());
    CHECK(reused->index() == first->index());
    CHECK(reused->generation() != first->generation());
    CHECK(pool.get(*first) == nullptr); // the old handle must not alias the new value
    CHECK(*pool.get(*reused) == "height");

    CHECK_FALSE(pool.contains(kagami::Handle<TextureTag>{}));
    CHECK_FALSE(pool.contains(kagami::Handle<TextureTag>::fromParts(7, 1)));

    const std::unordered_set<kagami::Handle<TextureTag>> set{*reused, *second};
    CHECK(set.size() == 2);
}
