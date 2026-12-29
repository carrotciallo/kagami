// SPDX-License-Identifier: Apache-2.0
#include "asset_browser.hpp"
#include "doc_schema.hpp"
#include "json_document.hpp"
#include "json_text.hpp"

#include <kagami/platform/system.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <format>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace {
namespace ed = kagami::editor;
using ed::DocType;
using Kind = ed::DocType::Kind;

[[nodiscard]] std::string readText(const std::filesystem::path& path) {
    const auto bytes = kagami::platform::readFile(path);
    REQUIRE(bytes.has_value());
    std::string text(bytes->size(), '\0');
    std::ranges::transform(*bytes, text.begin(),
                           [](std::byte b) { return std::to_integer<char>(b); });
    return text;
}

struct Source {
    std::filesystem::path path;
    std::string kind;
    bool meta = false;
    [[nodiscard]] const DocType& type() const {
        return meta ? ed::metaType(kind) : *ed::documentType(kind);
    }
    [[nodiscard]] ed::JsonDocument::Check check() const {
        return meta ? ed::metaCheck() : ed::documentCheck(kind);
    }
};

/// Every document of the repository that the editor has a type for.
[[nodiscard]] std::vector<Source> sources() {
    constexpr std::string_view kMeta = ".meta.json";
    std::vector<Source> out;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(KAGAMI_ASSET_DIR)) {
        const std::string name = entry.path().string();
        if (name.ends_with(kMeta)) {
            out.push_back(
                {.path = entry.path(),
                 .kind = std::string(ed::assetKindOf(name.substr(0, name.size() - kMeta.size()))),
                 .meta = true});
        } else if (name.ends_with(".game.json")) {
            out.push_back({.path = entry.path(), .kind = "game"});
        } else if (const auto kind = ed::assetKindOf(entry.path());
                   ed::documentType(kind) != nullptr) {
            out.push_back({.path = entry.path(), .kind = std::string(kind)});
        }
    }
    return out;
}

/// Checks that the type knows everything in the value, and collects the places.
// NOLINTNEXTLINE(misc-no-recursion): the depth of the document
void walk(const DocType& root, const std::string& text, const std::string& place,
          std::vector<std::string>& places) {
    const DocType* type = ed::typeAt(root, place);
    REQUIRE_MESSAGE(type != nullptr, place);
    places.push_back(place);
    if (type->kind != Kind::Object && type->kind != Kind::List && type->kind != Kind::Map) {
        return;
    }
    const auto value = ed::jsonAt(text, place);
    REQUIRE(value.has_value());
    for (const std::string& name : ed::namesIn(value.value_or("{}"))) {
        walk(root, text, ed::json_place::within(place, name), places);
    }
}

TEST_CASE("JSON places: values, elements and names change, and all other bytes stay") {
    const std::string text = "{\n  \"a\" : [1.50, 2],\n  \"b/c\": {\"x\": \"\\u00e9\"}\n}\n";
    CHECK(ed::jsonAt("{\"a\": [1, {\"b\": 2}]}", "/a/1/b") == "2");
    CHECK_FALSE(ed::jsonAt("{\"a\": [1]}", "/a/1").has_value());
    CHECK(ed::json_place::within("", "b/c") == "/b~1c");
    CHECK(ed::json_place::nameOf("/x/b~1c") == "b/c");
    CHECK(ed::namesIn(R"({"\u00e9": 1})") == std::vector<std::string>{"é"});

    CHECK(ed::withValue(text, "/a/1", "7").value_or("") ==
          "{\n  \"a\" : [1.50, 7],\n  \"b/c\": {\"x\": \"\\u00e9\"}\n}\n");
    CHECK(ed::withValue(text, "/b~1c/y", "true").value_or("") ==
          "{\n  \"a\" : [1.50, 2],\n  \"b/c\": {\"x\": \"\\u00e9\", \"y\": true}\n}\n");
    CHECK(ed::withValue(text, "/d/e", "1").value_or("") ==
          "{\n  \"a\" : [1.50, 2],\n  \"b/c\": {\"x\": \"\\u00e9\"},\n  \"d\": {\"e\": 1}\n}\n");
    CHECK_FALSE(ed::withValue(text, "/a/5", "1").has_value());
    CHECK_FALSE(ed::withValue(text, "/a/1/z", "1").has_value());

    CHECK(ed::without(text, "/a").value_or("") == "{\n  \"b/c\": {\"x\": \"\\u00e9\"}\n}\n");
    CHECK(ed::without(text, "/a/0").value_or("").contains("[2]"));
    CHECK_FALSE(ed::without(text, "/q").has_value());

    CHECK(ed::withElement(text, "/a", 0, "0").value_or("").contains("[0, 1.50, 2]"));
    CHECK(ed::withElement(text, "/a", 9, "3").value_or("").contains("[1.50, 2, 3]"));
    CHECK(ed::withElement(text, "/n", 0, "3").value_or("").contains("\n  \"n\": [3]\n}"));
    CHECK(ed::withElement("{\"l\": [\n  1,\n  2\n]}", "/l", 0, "0").value_or("") ==
          "{\"l\": [\n  0,\n  1,\n  2\n]}");
    CHECK(ed::withMoved("[1, 2,\n 3]", "", 0, 2).value_or("") == "[2, 3,\n 1]");
    CHECK(ed::withMoved("[1, 2,\n 3]", "", 2, 0).value_or("") == "[3, 1,\n 2]");
    CHECK_FALSE(ed::withMoved("[1]", "", 0, 1).has_value());

    CHECK(ed::withName(text, "/b~1c", "n\"").value_or("").contains("\"n\\\"\": {\"x\""));
    CHECK_FALSE(ed::withName(text, "/b~1c", "a").has_value());
}

TEST_CASE("JSON document: a drag is one step, and a broken state is told and kept") {
    const std::string first = "{ \"metallic\": 0.50 }\n";
    auto document = ed::JsonDocument::open(first, ed::documentCheck("material"));
    REQUIRE(document.has_value());
    CHECK(document->problem().empty());
    const auto set = [&](std::string_view value, std::uint64_t group) {
        document->change({.name = "metallic", .group = group},
                         ed::withValue(document->text(), "/metallic", std::string(value))
                             .value_or(std::string{}));
    };
    set("0.6", 3);
    set("0.7", 3);
    set("5", 0);
    CHECK_FALSE(document->problem().empty());
    CHECK(document->modified());
    document->undo();
    CHECK(document->problem().empty());
    CHECK(document->text().contains("0.7"));
    document->setSaved();
    document->undo();
    CHECK(document->text() == first);
    CHECK(document->modified()); // The file has another text now.
    CHECK_FALSE(document->canUndo());
    document->redo();
    CHECK_FALSE(document->modified());
    CHECK_FALSE(ed::JsonDocument::open("[1]", ed::metaCheck()).has_value());
    CHECK_FALSE(ed::JsonDocument::open("{", ed::metaCheck()).has_value());
}

TEST_CASE("Document types: they know every member of the sources in the repository") {
    // The same edits in each run.
    std::mt19937 random(7); // NOLINT(cert-msc32-c,cert-msc51-cpp,bugprone-random-generator-seed)
    const auto all = sources();
    CHECK(all.size() > 60);
    for (const Source& source : all) {
        CAPTURE(source.path.string());
        const std::string text = readText(source.path);
        auto document = ed::JsonDocument::open(text, source.check());
        REQUIRE(document.has_value());
        CHECK(document->problem() == "");
        std::vector<std::string> places;
        walk(source.type(), text, "", places);
        // Any edits, undone completely, give the file back.
        for (int i = 0; i < 20 && places.size() > 1; ++i) {
            const std::string& place = places[1 + (random() % (places.size() - 1))];
            const std::string parent(ed::json_place::parentOf(place));
            const auto edited = random() % 2 == 0
                                    ? ed::without(document->text(), place)
                                    : ed::withValue(document->text(), parent + "/new", "[1, 2]");
            if (edited) { // The place may be gone.
                document->change({.name = "any"}, *edited);
            }
        }
        while (document->canUndo()) {
            document->undo();
        }
        CHECK(document->text() == text);
    }
}

/// Puts every member of an object into the document, with the value that it has without it, and
/// follows the lists. The readers must know all of them.
// NOLINTNEXTLINE(misc-no-recursion): the depth of the types
void fill(const DocType& root, const ed::JsonDocument::Check& check, const std::string& text,
          const std::string& place, int depth) {
    const DocType& type = *ed::typeAt(root, place);
    const std::string object = ed::jsonAt(text, place).value_or("{}");
    for (const ed::DocField& field : type.fields) {
        const std::string at = ed::json_place::within(place, field.key);
        CAPTURE(at);
        if (!ed::applies(field, object)) {
            continue;
        }
        if (!field.initial.empty() && field.initial != "null") {
            const auto edited = ed::withValue(text, at, std::string(field.initial));
            REQUIRE(edited.has_value());
            const auto checked = check(edited.value_or(""));
            const std::string problem = checked ? "" : checked.error().message;
            CHECK_FALSE(problem.contains("unknown key"));
            CHECK_FALSE(problem.contains("unknown field"));
            CHECK_FALSE(problem.contains("expected"));
        }
        if (field.type->kind == Kind::Object && depth < 4) {
            fill(root, check, text, at, depth + 1);
        }
        if (field.type->kind == Kind::Choice) {
            for (const std::string_view option : field.type->options) {
                const auto edited = ed::withValue(text, at, ed::toJsonString(option));
                const auto checked = check(edited.value_or(""));
                const std::string problem = checked ? "" : checked.error().message;
                CHECK_FALSE(problem.contains(std::format("'{}'", option)));
                CHECK_FALSE(problem.contains("unsupported value"));
            }
        }
    }
}

TEST_CASE("Document types: the readers take each member and each choice") {
    const std::string guid = "\"067fcf43-a288-53e1-a916-85391d0a3544\"";
    const auto check = [](std::string_view kind, const std::string& text,
                          std::vector<std::string> places) {
        CAPTURE(kind);
        const auto reader = ed::documentCheck(kind);
        const auto valid = reader(text);
        const std::string problem = valid ? "" : valid.error().message;
        REQUIRE(problem == "");
        places.emplace_back();
        for (const std::string& place : places) {
            fill(*ed::documentType(kind), reader, text, place, 0);
        }
    };
    check("material", "{}", {});
    check("material", R"({"toon": {"model": "hair"}})", {});
    for (const std::string_view shape :
         ed::typeAt(*ed::documentType("procmesh"), "/shape")->options) {
        check("procmesh", std::format(R"({{"shape": "{}", "material": {{}}}})", shape), {});
    }
    check("physics_material", "{}", {});
    check("sound_cue", R"({"variants": [{"sound": )" + guid + "}]}", {"/variants/0"});
    check("music", R"({"states": [{"name": "a", "sound": )" + guid + "}]}", {"/states/0"});
    check("sequence",
          R"({"duration": 1, "cameras": [{"time": 0, "camera": "a"}], "tracks": [{"entity": "a",
              "transform": [{"time": 0, "position": [0, 0, 0]}], "lens": [{"time": 0, "ev100": 1}],
              "sound": [{"time": 0, "sound": )" +
              guid + R"(}], "message": [{"time": 0, "name": "a"}]}]})",
          {"/cameras/0", "/tracks/0", "/tracks/0/transform/0", "/tracks/0/lens/0",
           "/tracks/0/sound/0", "/tracks/0/message/0"});
    check("animgraph", R"({"parameters": ["p"], "states": [{"name": "a", "clip": "c"}],
                           "transitions": [{"from": "*", "to": "a", "when": [{"ended": true}]}]})",
          {"/states/0", "/transitions/0"});
    for (const std::string_view kind : ed::typeAt(*ed::documentType("ui"), "/root/kind")->options) {
        check("ui",
              std::format(R"({{"root": {{"kind": "{}", "id": "a"}}, "defaultLocale": "en",
                                     "locales": {{"en": {{}}}}}})",
                          kind),
              {});
    }
    check("game", R"({"id": "a", "title": "a", "program": "a", "version": "1", "roots": ["a"],
                      "actions": [{"name": "a"}]})",
          {"/actions/0"});
}

TEST_CASE("Document types: names, fresh elements and members of another shape") {
    const std::string graph = R"({"parameters": ["speed"], "states": [{"name": "state1"}]})";
    const DocType& type = *ed::documentType("animgraph");
    CHECK(ed::namesFor(DocType::Names::StatesOrAny, graph) ==
          std::vector<std::string>{"*", "state1"});
    CHECK(ed::namesFor(DocType::Names::Parameters, graph) == std::vector<std::string>{"speed"});
    CHECK(ed::freshElement(*ed::typeAt(type, "/states"), graph, "/states").contains("\"state2\""));
    const std::string interface =
        R"({"root": {"id": "a", "children": [{"id": "b", "children": [{"id": "node1"}]}]}})";
    CHECK(ed::namesFor(DocType::Names::Nodes, interface) ==
          std::vector<std::string>{"a", "b", "node1"});
    CHECK(ed::freshElement(*ed::typeAt(*ed::documentType("ui"), "/root/children"), interface,
                           "/root/children")
              .contains("\"node2\""));
    CHECK(ed::withoutUseless(*ed::documentType("procmesh"),
                             R"({"shape": "plane", "radius": 2, "material": {}})",
                             "") == R"({"shape": "plane", "material": {}})");
}

} // namespace
