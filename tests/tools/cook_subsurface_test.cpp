// SPDX-License-Identifier: Apache-2.0
// The subsurface mean free path (docs/rendering.md §14): a model meta's "subsurface" override per
// glTF material name, given explicitly or derived from KHR_materials_volume, or a procmesh recipe's
// "subsurfaceRadius".

#include "cooker_fixtures.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/guid.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <doctest/doctest.h>

#include <filesystem>
#include <format>
#include <string>
#include <string_view>

namespace {

using namespace kagami;
using namespace kagami::test;

constexpr std::string_view kVolumeUsed = R"("extensionsUsed":["KHR_materials_volume"],)";

} // namespace

TEST_CASE("meta subsurface overrides set the mean free path per glTF material name") {
    const ScratchDir root("cooker-subsurface");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    const Guid model = deriveGuid(Guid{}, "subsurface-model");
    std::filesystem::create_directories(source);
    // A volume material: attenuationDistance 0.01 m, attenuationColor (1, 0.5, 0.25).
    const std::string skin =
        R"({"name":"Skin","extensions":{"KHR_materials_volume":)"
        R"({"thicknessFactor":0.02,"attenuationDistance":0.01,"attenuationColor":[1,0.5,0.25]}}})";
    REQUIRE(
        platform::writeFileAtomic(source / "head.glb", triangleGlb(skin, kVolumeUsed)).has_value());
    const auto cookWith = [&](std::string_view subsurface) {
        writeText(
            source / "head.glb.meta.json",
            std::format(R"({{"guid": "{}", "subsurface": {}}})", toString(model), subsurface));
        return cook(source, out);
    };

    // Without "meanFreePath": attenuationDistance * attenuationColor.
    REQUIRE(cookWith(R"({"Skin": {}})").failed == 0);
    const Vec3 derived = cookedModel(out, model).materials.front().subsurfaceRadius;
    CHECK(derived.x == doctest::Approx(0.01F));
    CHECK(derived.y == doctest::Approx(0.005F));
    CHECK(derived.z == doctest::Approx(0.0025F));

    REQUIRE(cookWith(R"({"Skin": {"meanFreePath": [0.004, 0.002, 0.001]}})").failed == 0);
    const Vec3 given = cookedModel(out, model).materials.front().subsurfaceRadius;
    CHECK(given.x == doctest::Approx(0.004F));
    CHECK(given.z == doctest::Approx(0.001F));

    // An unknown material name or key, a negative or all-zero path, and a non-glTF meta fail.
    CHECK(cookWith(R"({"Skn": {}})").failed == 1);
    CHECK(cookWith(R"({"Skin": {"radius": [1, 1, 1]}})").failed == 1);
    CHECK(cookWith(R"({"Skin": {"meanFreePath": [-1, 0, 0]}})").failed == 1);
    CHECK(cookWith(R"({"Skin": {"meanFreePath": [0, 0, 0]}})").failed == 1);
    REQUIRE(platform::writeFileAtomic(source / "plain.png", pngOf(4)).has_value());
    writeText(source / "plain.png.meta.json",
              std::format(R"({{"guid": "{}", "role": "data", "subsurface": {{}}}})",
                          toString(deriveGuid(Guid{}, "subsurface-png"))));
    CHECK(cookWith(R"({"Skin": {}})").failed == 1);
}

TEST_CASE("a procmesh recipe sets the mean free path with subsurfaceRadius") {
    const ScratchDir root("cooker-subsurface-procmesh");
    const std::filesystem::path source = root.path() / "source";
    const std::filesystem::path out = root.path() / "out";
    const Guid candle = deriveGuid(Guid{}, "subsurface-candle");
    std::filesystem::create_directories(source);
    writeText(source / "candle.procmesh.json.meta.json",
              std::format(R"({{"guid": "{}"}})", toString(candle)));
    const auto cookWith = [&](std::string_view radius) {
        writeText(
            source / "candle.procmesh.json",
            std::format(R"({{"shape": "box", "material": {{"subsurfaceRadius": {}}}}})", radius));
        return cook(source, out);
    };

    REQUIRE(cookWith("[0.004, 0.002, 0.001]").failed == 0);
    const Vec3 radius = cookedModel(out, candle).materials.front().subsurfaceRadius;
    CHECK(radius.x == doctest::Approx(0.004F));
    CHECK(radius.y == doctest::Approx(0.002F));
    CHECK(radius.z == doctest::Approx(0.001F));

    CHECK(cookWith("[-0.001, 0, 0]").failed == 1);
}
