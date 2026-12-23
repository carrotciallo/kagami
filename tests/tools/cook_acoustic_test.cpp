// SPDX-License-Identifier: Apache-2.0
// Acoustic presets (docs/audio.md §7): a model meta's "acoustic" for all or for named glTF
// materials, or the "acoustic" of a procmesh recipe's material.

#include "cooker_fixtures.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/guid.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <doctest/doctest.h>

#include <filesystem>
#include <format>
#include <string_view>
#include <utility>

namespace {

using namespace kagami;
using namespace kagami::test;

[[nodiscard]] gpu::Acoustic firstAcoustic(const std::filesystem::path& out, const Guid& model) {
    return static_cast<gpu::Acoustic>(cookedModel(out, model).materials.front().acoustic);
}

} // namespace

TEST_CASE("a model meta sets acoustic presets") {
    const ScratchDir root("cooker-acoustic");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    const Guid model = deriveGuid(Guid{}, "acoustic-model");
    std::filesystem::create_directories(source);
    REQUIRE(platform::writeFileAtomic(source / "wall.glb", triangleGlb(R"({"name":"Wall"})", ""))
                .has_value());
    const auto cookWith = [&](std::string_view members) {
        writeText(source / "wall.glb.meta.json",
                  std::format(R"({{"guid": "{}"{}}})", toString(model), members));
        return cook(source, out);
    };

    REQUIRE(cookWith("").failed == 0);
    CHECK(firstAcoustic(out, model) == gpu::Acoustic::Auto);
    REQUIRE(cookWith(R"(, "acoustic": "brick")").failed == 0);
    CHECK(firstAcoustic(out, model) == gpu::Acoustic::Brick);
    REQUIRE(cookWith(R"(, "acoustic": {"Wall": "carpet"})").failed == 0);
    CHECK(firstAcoustic(out, model) == gpu::Acoustic::Carpet);

    CHECK(cookWith(R"(, "acoustic": "Brick")").failed == 1);
    CHECK(cookWith(R"(, "acoustic": 2)").failed == 1);
    CHECK(cookWith(R"(, "acoustic": {"Wal": "brick"})").failed == 1);
    CHECK(cookWith(R"(, "acoustic": {"Wall": "cheese"})").failed == 1);
}

TEST_CASE("a procmesh recipe names the acoustic preset of its material") {
    const ScratchDir root("cooker-acoustic-procmesh");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    const Guid door = deriveGuid(Guid{}, "acoustic-door");
    std::filesystem::create_directories(source);
    writeText(source / "door.procmesh.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(door)));
    const auto cookWith = [&](std::string_view preset) {
        writeText(source / "door.procmesh.json",
                  std::format(R"({{"shape": "box", "material": {{"acoustic": {}}}}})", preset));
        return cook(source, out);
    };

    REQUIRE(cookWith(R"("wood")").failed == 0);
    CHECK(firstAcoustic(out, door) == gpu::Acoustic::Wood);
    CHECK(cookWith(R"("cheese")").failed == 1);
}
