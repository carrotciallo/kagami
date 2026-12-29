// SPDX-License-Identifier: Apache-2.0
// Packages of games (docs/shipping.md §7): what goes in, and what stops the export.
#include "cooker.hpp"
#include "cooker_fixtures.hpp"
#include "json_members.hpp"
#include "package.hpp"
#include "scratch_dir.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>

#include <doctest/doctest.h>

#include <cstddef>
#include <filesystem>
#include <map>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace kagami;
using namespace kagami::test;

/// Every file below `root` with its bytes, by relative path.
std::map<std::string, std::vector<std::byte>> filesIn(const std::filesystem::path& root) {
    std::map<std::string, std::vector<std::byte>> files;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        if (entry.is_regular_file()) {
            const auto bytes = platform::readFile(entry.path());
            REQUIRE(bytes.has_value());
            files.emplace(entry.path().lexically_relative(root).generic_string(), *bytes);
        }
    }
    return files;
}

/// A cue that plays one of two tones, and the inputs of a package of it.
struct SmallGame {
    SmallGame() {
        const auto source = root.path() / "source";
        writeText(source / "bell.sound.json",
                  R"({"variants": [{"sound": "00000000-0000-0010-0000-000000000001"}]})");
        writeText(source / "bell.sound.json.meta.json",
                  R"({"guid": "00000000-0000-0010-0000-000000000002"})");
        for (const std::string name : {"used", "unused"}) {
            writeText(source / (name + ".luau"), "return {} -- " + name);
            writeText(source / (name + ".luau.meta.json"),
                      R"({"guid": "00000000-0000-0010-0000-00000000000)" +
                          std::string(name == "used" ? "1" : "3") + R"("})");
        }
        auto cooker = cooker::Cooker::open(
            {.sourceRoot = source, .outDir = root.path() / "assets", .searchPaths = {}});
        REQUIRE(cooker.has_value());
        REQUIRE(cooker->cookAll().has_value());
        writeText(root.path() / "shaders" / "a.spv", "shader");
        writeText(root.path() / "shaders" / "a.d", "not a shader");
        writeText(root.path() / "program", "\x7f"
                                           "ELF GLIBC_2.4 GLIBC_2.38 GLIBC_2.9");
        writeText(root.path() / "voice.khrtf", "hrtf");
        writeText(root.path() / "LICENSE", "license");
        writeText(root.path() / "NOTICES", "notices");
        writeText(root.path() / "licenses.json",
                  R"({"licenses": {"MIT": "https://example.org/mit"}, "assets": [
                      {"title": "Scripts", "author": "Somebody", "source": "here",
                       "license": "MIT", "changes": "shorter", "text": "LICENSE",
                       "paths": ["source/*.luau"]},
                      {"title": "Cues", "author": "Another", "source": "there",
                       "license": "MIT", "paths": ["source/bell.*", "voice.khrtf"]},
                      {"title": "Not in it", "author": "Nobody", "source": "nowhere",
                       "license": "MIT", "paths": ["source/none"]}]})");
    }

    [[nodiscard]] exporter::PackageInputs inputs() const {
        return {.game = {.id = "org.example.bell",
                         .title = "Bell",
                         .program = "bell",
                         .version = "1.0",
                         .roots = {"bell"}},
                .platform = exporter::Platform::Linux,
                .program = root.path() / "program",
                .assets = root.path() / "assets",
                .shaders = root.path() / "shaders",
                .hrtf = root.path() / "voice.khrtf",
                .license = root.path() / "LICENSE",
                .notices = root.path() / "NOTICES",
                .assetLicenses = {root.path() / "licenses.json"},
                .vendor = {}};
    }

    ScratchDir root{"export"};
};

} // namespace

TEST_CASE("a package has what the roots reach, and the same input gives the same files") {
    const SmallGame game;
    const auto first = game.root.path() / "first";
    const auto written = exporter::writePackage(game.inputs(), first);
    INFO((written ? std::string{} : written.error().message));
    REQUIRE(written.has_value());

    const auto assets = runtime::AssetLibrary::open(first / "data" / "assets");
    REQUIRE(assets.has_value());
    CHECK(assets->manifest().entries.size() == 2);
    CHECK(assets->manifest().findByName("used") != nullptr);
    CHECK(assets->manifest().findByName("unused") == nullptr);
    const auto* cue = assets->manifest().findByName("bell");
    REQUIRE(cue != nullptr);
    CHECK(assets->manifest().dependenciesOf(*cue).size() == 1);
    CHECK(assets->read(cue->guid, cue->type).has_value());

    const auto files = filesIn(first);
    // Program, its description, README, three texts of licenses, HRTF, shader, manifest, walkable
    // ground, two assets.
    CHECK(files.size() == 12);
    CHECK(files.contains("bell"));
    CHECK(files.contains("data/shaders/a.spv"));
    const auto readme = files.find("README.txt");
    REQUIRE(readme != files.end());
    const std::string text(cooker::asText(readme->second));
    CHECK(text.contains("glibc 2.38"));
    CHECK(text.contains("~/.config/org.example.bell"));
    const auto description = files.find("data/game.json");
    REQUIRE(description != files.end());
    CHECK((exporter::parseGame(cooker::asText(description->second)) == game.inputs().game));
    const auto credits = files.find("licenses/CREDITS.txt");
    REQUIRE(credits != files.end());
    const std::string works(cooker::asText(credits->second));
    CHECK(works.contains("Scripts\n    by Somebody\n    here\n"
                         "    License: MIT, https://example.org/mit\n    Changes: shorter\n"));
    CHECK(works.contains("Cues\n"));
    CHECK_FALSE(works.contains("Not in it"));
    CHECK(works.ends_with("\n\nlicense"));

    REQUIRE(exporter::writePackage(game.inputs(), game.root.path() / "second").has_value());
    CHECK((filesIn(game.root.path() / "second") == files));
    // Not over something else.
    CHECK_FALSE(exporter::writePackage(game.inputs(), first).has_value());
}

TEST_CASE("vendor files ship where they are, and never replace a file of the package") {
    const SmallGame game;
    const auto vendor = game.root.path() / "vendor";
    writeText(vendor / "upscaler.so", "runtime");
    writeText(vendor / "licenses" / "Upscaler.txt", "terms");
    auto inputs = game.inputs();
    inputs.vendor = vendor;
    REQUIRE(exporter::writePackage(inputs, game.root.path() / "with").has_value());
    const auto files = filesIn(game.root.path() / "with");
    CHECK(files.size() == 14);
    CHECK(files.contains("upscaler.so"));
    CHECK(files.contains("licenses/Upscaler.txt"));

    writeText(vendor / "bell", "not the program");
    CHECK_FALSE(exporter::writePackage(inputs, game.root.path() / "replaced").has_value());
}

TEST_CASE("an export stops for an asset without a permitted license") {
    const SmallGame game;
    const auto stops = [&](const std::string& licenses, std::string_view reason) {
        writeText(game.root.path() / "licenses.json", licenses);
        const auto written = exporter::writePackage(game.inputs(), game.root.path() / "out");
        return !written.has_value() && written.error().message.contains(reason);
    };
    const std::string others = R"({"title": "All else", "author": "A", "source": "S",
        "license": "MIT", "paths": ["source/bell.*", "voice.khrtf"]})";
    CHECK(stops(R"({"licenses": {"MIT": "x"}, "assets": [)" + others + "]}", "source/used.luau"));
    CHECK(stops(R"({"licenses": {"MIT": "x"}, "assets": [)" + others +
                    R"(, {"title": "T", "author": "A", "source": "S", "license": "GPL-3.0-only",
                         "paths": ["source/*.luau"]}]})",
                "no permitted license"));

    // Of a project whose authors made all assets that no list has.
    auto inputs = game.inputs();
    writeText(game.root.path() / "licenses.json",
              R"({"licenses": {"MIT": "x"}, "assets": [{"title": "Voice", "author": "A",
                  "source": "S", "license": "MIT", "paths": ["voice.khrtf"]}]})");
    inputs.ownAssets = game.root.path() / "source";
    inputs.license.clear();
    REQUIRE(exporter::writePackage(inputs, game.root.path() / "own").has_value());
    const auto files = filesIn(game.root.path() / "own");
    CHECK_FALSE(files.contains("licenses/LICENSE"));
    const auto credits = files.find("licenses/CREDITS.txt");
    REQUIRE(credits != files.end());
    CHECK(cooker::asText(credits->second).contains("by the authors of the game"));
}

TEST_CASE("an export stops for a root that is no asset and for a damaged one") {
    const SmallGame game;
    auto inputs = game.inputs();
    inputs.game.menu = "nothing";
    const auto unknown = exporter::writePackage(inputs, game.root.path() / "out");
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().message.contains("nothing"));

    const auto assets = runtime::AssetLibrary::open(game.root.path() / "assets");
    REQUIRE(assets.has_value());
    const auto* used = assets->manifest().findByName("used");
    REQUIRE(used != nullptr);
    writeText(game.root.path() / "assets" / runtime::Manifest::pathOf(*used), "return {} -- USED");
    CHECK_FALSE(exporter::writePackage(game.inputs(), game.root.path() / "damaged").has_value());
}

TEST_CASE("a description of a game needs names that are paths on every system") {
    const auto parse = [](std::string_view program, std::string_view version) {
        return exporter::parseGame(std::string(R"({"id": "a.b", "title": "A", "roots": ["x"], )") +
                                   R"("program": ")" + std::string(program) + R"(", "version": ")" +
                                   std::string(version) + R"("})")
            .has_value();
    };
    CHECK(parse("a-game", "1.0"));
    CHECK_FALSE(parse("a/game", "1.0"));
    CHECK_FALSE(parse("..", "1.0"));
    CHECK_FALSE(parse("game", ""));
    CHECK_FALSE(exporter::parseGame(R"({"id": "a.b", "title": "A", "program": "a",
        "version": "1", "roots": []})")
                    .has_value());
}
