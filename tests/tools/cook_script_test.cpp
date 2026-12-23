// SPDX-License-Identifier: Apache-2.0
// Script and prefab cooking (docs/gameplay.md §2, §4).
#include "cooker_fixtures.hpp"
#include "scratch_dir.hpp"

#include <kagami/runtime/simulation_library.hpp>

#include <format>

namespace kagami::test {

TEST_CASE("a prefab depends on the script its entity names, which must compile") {
    const ScratchDir root("cook-script");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    const Guid script = deriveGuid(Guid{}, "door-script");
    const Guid door = deriveGuid(Guid{}, "door");
    const std::string code = "function event(self, event) end\n";
    writeText(source / "door.luau", code);
    writeText(source / "door.luau.meta.json", std::format(R"({{"guid":"{}"}})", toString(script)));
    // The other script is loaded by a command, so it is not a dependency.
    writeText(source / "door.scene.json", std::format(R"({{"schema_version":{},"entities":[
                  {{"id":1,"components":{{"Script":{{"name":"{}"}}}}}},
                  {{"id":2,"components":{{"Script":{{"name":"by-command"}}}}}}]}})",
                                                      runtime::kSchemaVersion, toString(script)));
    writeText(source / "door.scene.json.meta.json",
              std::format(R"({{"guid":"{}"}})", toString(door)));
    CHECK(cook(source, out).failed == 0);

    const runtime::Manifest manifest = readManifestAt(out);
    const runtime::cooked::ManifestEntry* entry = manifest.find(door);
    REQUIRE(entry != nullptr);
    CHECK(std::ranges::equal(manifest.dependenciesOf(*entry), std::array{script}));
    auto library = runtime::SimulationLibrary::open(out);
    REQUIRE(library.has_value());
    const auto prefab = library->prefab(door);
    REQUIRE(prefab.has_value());
    CHECK((*prefab)->size() == 2);
    const auto loaded = library->script(script);
    REQUIRE(loaded.has_value());
    CHECK(**loaded == code);

    // What its scripts spawn is in the meta.
    const Guid sound = deriveGuid(Guid{}, "creak");
    writeText(source / "door.scene.json.meta.json",
              std::format(R"({{"guid":"{}","preload":["{}"]}})", toString(door), toString(sound)));
    CHECK(cook(source, out).failed == 0);
    const runtime::Manifest named = readManifestAt(out);
    CHECK(std::ranges::contains(named.dependenciesOf(*named.find(door)), sound));
    writeText(source / "door.scene.json.meta.json",
              std::format(R"({{"guid":"{}","preload":["creak"]}})", toString(door)));
    CHECK(cook(source, out).failed == 1);

    writeText(source / "door.scene.json.meta.json",
              std::format(R"({{"guid":"{}"}})", toString(door)));
    writeText(source / "door.luau", "function event(");
    CHECK(cook(source, out).failed == 1);
}

} // namespace kagami::test
