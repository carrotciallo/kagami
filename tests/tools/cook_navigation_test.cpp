// SPDX-License-Identifier: Apache-2.0
// Navigation tiles of cooked scenes (docs/gameplay.md §9.1).
#include "cooker_fixtures.hpp"
#include "scratch_dir.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/runtime/nav_tiles.hpp>
#include <kagami/runtime/simulation_library.hpp>
#include <kagami/runtime/world.hpp>

#include <format>

namespace kagami::test {
namespace {

std::string room(double wall) {
    return std::format(
        R"({{"schema_version":{},
             "resources":{{"Navigation":{{"active":1,"boundsMin":[-8,-1,-8],"boundsMax":[8,3,8]}}}},
             "entities":[
               {{"id":1,"components":{{"Transform":{{"position":[0,-0.5,0]}},
                 "RigidBody":{{"motion":"Static","halfExtents":[8,0.5,8]}}}}}},
               {{"id":2,"components":{{"Transform":{{"position":[{},1,0]}},
                 "RigidBody":{{"motion":"Static","halfExtents":[0.1,1,2]}}}}}}]}})",
        runtime::kSchemaVersion, wall);
}

runtime::NavTiles cookedTiles(const std::filesystem::path& out) {
    const auto bytes = platform::readFile(out / runtime::kNavTilesFile);
    REQUIRE(bytes.has_value());
    auto tiles = runtime::readNavTiles(*bytes);
    REQUIRE(tiles.has_value());
    return std::move(*tiles);
}

} // namespace

TEST_CASE("the tiles of a cooked scene are those of its world, and change with it") {
    const ScratchDir root("cook-navigation");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    const Guid guid = deriveGuid(Guid{}, "room");
    writeText(source / "room.scene.json", room(5.0));
    writeText(source / "room.scene.json.meta.json",
              std::format(R"({{"guid":"{}"}})", toString(guid)));
    const auto built = [&] {
        auto library = runtime::SimulationLibrary::open(out);
        REQUIRE(library.has_value());
        const auto scene = library->prefab(guid);
        REQUIRE(scene.has_value());
        const auto world = runtime::World::create(**scene);
        REQUIRE(world.has_value());
        return world->navTiles();
    };
    CHECK(cook(source, out).failed == 0);
    const runtime::NavTiles first = cookedTiles(out);
    CHECK(first.size() == 4);
    CHECK(first == built());

    writeText(source / "room.scene.json", room(6.0));
    CHECK(cook(source, out).failed == 0);
    const runtime::NavTiles second = cookedTiles(out);
    CHECK(second == built());
    CHECK(second != first);

    // The file comes back when it is gone, although nothing else changed.
    std::filesystem::remove(out / runtime::kNavTilesFile);
    CHECK(cook(source, out).misses == 0);
    CHECK(cookedTiles(out) == second);

    // A failed navigation cook must not advance cookdb.bin; the next run retries and updates it.
    writeText(source / "room.scene.json", room(4.0));
    std::filesystem::remove(out / runtime::kNavTilesFile);
    std::filesystem::create_directory(out / runtime::kNavTilesFile);
    {
        auto cooker = cooker::Cooker::open({.sourceRoot = source, .outDir = out});
        REQUIRE(cooker.has_value());
        CHECK_FALSE(cooker->cookAll().has_value());
    }
    std::filesystem::remove(out / runtime::kNavTilesFile);
    REQUIRE(platform::writeFileAtomic(out / runtime::kNavTilesFile, runtime::writeNavTiles(second))
                .has_value());
    CHECK(cook(source, out).failed == 0);
    const runtime::NavTiles third = cookedTiles(out);
    CHECK(third == built());
    CHECK(third != second);
}

} // namespace kagami::test
