// SPDX-License-Identifier: Apache-2.0
// Fonts, font sets (docs/gameplay.md §9) and UI documents: what they cook into, and what fails.
#include "cook_font_set.hpp"
#include "cooker_fixtures.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/json.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/ui_fonts.hpp>

#include <doctest/doctest.h>

#include <filesystem>
#include <format>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>

namespace {

using namespace kagami;
using namespace kagami::test;

constexpr std::string_view kText = "00000000-0000-0009-0000-000000000001";
constexpr std::string_view kHebrew = "00000000-0000-0009-0000-000000000002";
constexpr std::string_view kSet = "00000000-0000-0009-0000-000000000003";

std::string source() {
    return std::format(R"({{"faces": {{"text": "{}", "hebrew": "{}"}},
        "fallback": ["text", "hebrew"], "locales": {{"he": ["hebrew", "text"]}}}})",
                       kText, kHebrew);
}

std::string errorOf(std::string_view text) {
    const auto doc = json::read(text);
    REQUIRE(doc.has_value());
    const auto set = cooker::parseFontSet(yyjson_doc_get_root(doc->get()));
    return set ? std::string{} : set.error().message;
}

} // namespace

TEST_CASE("a font set cooks with its fonts and loads") {
    const ScratchDir root("cooker-fonts");
    const std::filesystem::path from = root.path() / "source";
    writeText(from / "ui.fontset.json", source());
    writeText(from / "ui.fontset.json.meta.json", std::format(R"({{"guid": "{}"}})", kSet));
    writeText(from / "text.meta.json",
              std::format(R"({{"guid": "{}", "source": "NotoSans-Regular.ttf"}})", kText));
    writeText(from / "hebrew.meta.json",
              std::format(R"({{"guid": "{}", "source": "NotoSansHebrew-Regular.ttf"}})", kHebrew));
    auto cooker = cooker::Cooker::open(
        {.sourceRoot = from, .outDir = root.path() / "out", .searchPaths = {KAGAMI_FONT_DIR}});
    REQUIRE(cooker.has_value());
    const auto stats = cooker->cookAll();
    REQUIRE(stats.has_value());
    REQUIRE(stats->failed == 0);

    const auto assets = runtime::AssetLibrary::open(root.path() / "out");
    REQUIRE(assets.has_value());
    const Guid guid = parseGuid(kSet).value_or(Guid{});
    CHECK(assets->manifest().dependenciesOf(*assets->manifest().find(guid)).size() == 2);
    const auto fonts = runtime::UiFonts::load(*assets, guid);
    INFO((fonts ? std::string{} : fonts.error().message));
    REQUIRE(fonts.has_value());
    REQUIRE(fonts->face("text").has_value());
    CHECK(fonts->chain("en").front() == fonts->face("text"));
    CHECK(fonts->chain("he").front() == fonts->face("hebrew"));
    CHECK(fonts->chain("he").size() == 2);
    CHECK_FALSE(fonts->face("bold").has_value());
    CHECK_FALSE(runtime::UiFonts::load(*assets, parseGuid(kText).value_or(Guid{})).has_value());
}

TEST_CASE("a file that is not a font does not cook") {
    const ScratchDir root("cooker-bad-font");
    const std::filesystem::path from = root.path() / "source";
    writeText(from / "bad.ttf", "not a font");
    writeText(from / "bad.ttf.meta.json", std::format(R"({{"guid": "{}"}})", kText));
    CHECK(cook(from, root.path() / "out").failed == 1);
}

TEST_CASE("malformed font sets name what is wrong") {
    CHECK(errorOf(source()).empty());
    CHECK(errorOf("{}").contains("1 to 64 faces"));
    CHECK(errorOf(R"({"faces": {"text": "arial"}})").contains("faces.text"));
    CHECK(errorOf(R"({"faces": []})").contains("faces: expected an object"));
    const std::string faces = std::format(R"("faces": {{"text": "{}"}})", kText);
    CHECK(errorOf("{" + faces + "}").contains("fallback chain"));
    CHECK(errorOf("{" + faces + R"(, "fallback": ["text", "text"]})").contains("each once"));
    CHECK(errorOf("{" + faces + R"(, "fallback": ["bold"]})").contains("fallback[0]"));
    CHECK(errorOf("{" + faces + R"(, "fallback": ["text"], "locales": {"zh": [3]}})")
              .contains("locales.zh[0]"));
    CHECK(errorOf("{" + faces + R"(, "chain": []})").contains("unknown key 'chain'"));
}

TEST_CASE("a UI document cooks with its images as dependencies") {
    const ScratchDir root("cooker-ui");
    const std::filesystem::path from = root.path() / "source";
    const std::string document = R"({"root": {"kind": "box", "id": "menu", "children": [
        {"kind": "image", "id": "a", "image": "00000000-0000-0009-0000-000000000005"},
        {"kind": "image", "id": "b", "image": "00000000-0000-0009-0000-000000000005"}]}})";
    writeText(from / "menu.ui.json", document);
    writeText(from / "menu.ui.json.meta.json", std::format(R"({{"guid": "{}"}})", kSet));
    auto cooker = cooker::Cooker::open(
        {.sourceRoot = from, .outDir = root.path() / "out", .searchPaths = {}});
    REQUIRE(cooker.has_value());
    REQUIRE(cooker->cookAll().value_or(cooker::CookStats{.failed = 9}).failed == 0U);
    const auto assets = runtime::AssetLibrary::open(root.path() / "out");
    REQUIRE(assets.has_value());
    const auto* entry = assets->manifest().findByName("menu");
    REQUIRE(entry != nullptr);
    CHECK((entry->type == runtime::cooked::AssetType::UiDocument));
    const auto images = assets->manifest().dependenciesOf(*entry);
    REQUIRE(images.size() == 1);
    CHECK(toString(images.front()) == "00000000-0000-0009-0000-000000000005");
    const auto bytes = assets->read(entry->guid, runtime::cooked::AssetType::UiDocument);
    REQUIRE(bytes.has_value());
    CHECK(bytes->size() == document.size());

    writeText(from / "menu.ui.json", R"({"root": {"kind": "nothing", "id": "menu"}})");
    CHECK(cooker->cookAll().value_or(cooker::CookStats{}).failed == 1U);
}
