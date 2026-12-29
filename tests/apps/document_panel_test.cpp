// SPDX-License-Identifier: Apache-2.0
#include "document_view.hpp"
#include "json_text.hpp"
#include "shell.hpp"
#include "shell_fixture.hpp"

#include <kagami/core/hash.hpp>
#include <kagami/platform/system.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {
namespace p = kagami::platform;
namespace ed = kagami::editor;
namespace w = kagami::widgets;

[[nodiscard]] const w::Property* find(const std::vector<w::PropertySection>& sections,
                                      std::string_view id) {
    for (const w::PropertySection& section : sections) {
        const auto found = std::ranges::find(section.properties, id, &w::Property::id);
        if (found != section.properties.end()) {
            return &*found;
        }
    }
    return nullptr;
}

[[nodiscard]] std::string after(const ed::DocumentView& view, const w::PropertyEdit& change) {
    const auto text = view.edited(change);
    return text ? *text : "error: " + text.error().message;
}

TEST_CASE("Document view: a material as properties, and what they write") {
    const kagami::Guid guid{.high = 7, .low = 1};
    const std::vector<ed::SourceAsset> sources{
        {.relativePath = "wood.png", .kind = "texture", .guid = guid},
        {.relativePath = "door.glb", .kind = "model", .guid = {.high = 7, .low = 2}}};
    const std::string text = R"({"baseColor": [0.5, 0.25, 1, 0.75], "roughness": 0.4})";
    const ed::DocumentView view(*ed::documentType("material"), text, sources,
                                ed::Language::English);
    const auto rows = view.rows("oak");
    REQUIRE(rows.size() == 1);
    const auto sections = view.sections("");
    const auto* roughness = find(sections, "/roughness");
    REQUIRE(roughness != nullptr);
    CHECK(roughness->changed);
    CHECK(std::get<w::Numbers>(roughness->value).values == std::vector{0.4});
    CHECK_FALSE(find(sections, "/metallic")->changed);
    CHECK(std::get<w::Color>(find(sections, "/baseColor")->value) == w::Color{0.5, 0.25, 1});
    CHECK(std::get<w::Numbers>(find(sections, "/baseColor/opacity")->value).values ==
          std::vector{0.75});
    CHECK(find(sections, "/alphaCutoff") == nullptr); // Only of a mask.
    CHECK(std::get<bool>(find(sections, "/toon")->value) == false);

    CHECK(after(view, {.id = "/roughness"}) == R"({"baseColor": [0.5, 0.25, 1, 0.75]})");
    CHECK(after(view, {.id = "/roughness", .value = w::Numbers{.values = {0.1 + 0.2}}}) ==
          R"({"baseColor": [0.5, 0.25, 1, 0.75], "roughness": 0.3})");
    CHECK(after(view, {.id = "/baseColor", .value = w::Color{1, 0, 0}}) ==
          R"({"baseColor": [1, 0, 0, 0.75], "roughness": 0.4})");
    CHECK(after(view, {.id = "/baseColor/opacity", .value = w::Numbers{.values = {0.5}}}) ==
          R"({"baseColor": [0.5, 0.25, 1, 0.5], "roughness": 0.4})");
    CHECK(after(view, {.id = "/toon", .value = true}).contains(R"("toon": {)"));
    CHECK(after(view, {.id = "/alphaMode", .value = w::Option{.selected = 1}})
              .contains(R"("alphaMode": "mask")"));

    const auto choices = view.choices("/baseColorTexture");
    REQUIRE(choices.size() == 2); // None, and no model.
    const auto chosen = view.chosen("/baseColorTexture", choices[1].id);
    REQUIRE(chosen.has_value());
    CHECK(chosen->contains(toString(guid)));
}

TEST_CASE("Document view: trees, lists and values that may be missing") {
    const std::string interface = R"({"defaultLocale": "en",
        "root": {"kind": "box", "id": "top", "children": [
            {"kind": "text", "id": "title", "textKey": "hello", "textColor": "#FF000080"}]},
        "locales": {"en": {"hello": "Hello"}}})";
    const ed::DocumentView view(*ed::documentType("ui"), interface, {}, ed::Language::English);
    const auto rows = view.rows("hud");
    const auto row = std::ranges::find(rows, "/root/children/0", &ed::DocumentRow::place);
    REQUIRE(row != rows.end());
    CHECK(row->title.starts_with("title"));
    CHECK(row->level == 2); // Below its parent, without a row for "children".
    CHECK(std::ranges::contains(rows, "/locales/en", &ed::DocumentRow::place));
    const auto node = view.sections("/root/children/0");
    CHECK(std::get<w::Numbers>(find(node, "/root/children/0/textColor/opacity")->value)
              .values.front() == doctest::Approx(128.0 / 255.0));
    CHECK(std::get<bool>(find(node, "/root/children/0/textSize")->value) == false);
    CHECK(after(view, {.id = "/root/children/0/textSize", .value = true})
              .contains(R"("textSize": 1)"));
    CHECK(find(node, "/root/children/0/style/padding") != nullptr); // Also without a style.
    CHECK(after(view, {.id = "/root/children/0/style/padding", .value = w::Numbers{.values = {8}}})
              .contains(R"("style": {"padding": 8})"));
    const auto words = view.sections("/locales/en");
    CHECK(std::get<std::string>(find(words, "/locales/en/hello")->value) == "Hello");
    CHECK_FALSE(after(view, {.id = "/locales/en/hello"}).contains("Hello"));

    const std::string timeline = R"({"duration": 2, "cameras": [{"time": 1.5, "camera": "a"}],
        "tracks": [{"entity": "cam", "transform": [{"time": 0, "rotation": [0, 0, 0, 1]}]}]})";
    const ed::DocumentView sequence(*ed::documentType("sequence"), timeline, {},
                                    ed::Language::English);
    const auto parts = sequence.rows("s");
    CHECK(std::ranges::contains(parts, "1.50 s  a", &ed::DocumentRow::title));
    const std::string turn = "/tracks/0/transform/0/rotation";
    const auto turned =
        sequence.edited({.id = turn, .value = w::Numbers{.values = {0, 90, 0}}, .part = 1});
    REQUIRE(turned.has_value());
    CHECK(ed::jsonAt(*turned, turn) == "[0, 0.707107, 0, 0.707107]");
}

constexpr std::string_view kGraph = R"({
    "parameters": ["speed"],
    "states": [
        {"name": "idle", "clip": "Idle"},
        {"name": "run", "clip": "Run"}
    ],
    "transitions": [{"from": "idle", "to": "run", "when": [{"parameter": "speed", "above": 1}]}]
})";

struct Fixture : kagami::test::ShellFixture {
    ed::OpenDocuments documents;
    std::filesystem::path file;

    explicit Fixture(std::string_view kind = "animgraph", std::string_view text = kGraph)
        : file(std::filesystem::temp_directory_path() /
               std::format("kagami-document-panel.{}.json", kind)) {
        REQUIRE(p::writeFileAtomic(file, std::as_bytes(std::span(text))).has_value());
        auto open = ed::SourceDocument::open({.path = file, .kind = std::string(kind)});
        REQUIRE_MESSAGE(open.has_value(), (open ? "" : open.error().message));
        documents.all.push_back(std::move(*open));
        viewport = {1920, 1080, 1.25};
        shell.documents().setDocuments(documents);
        shell.openPanel("document");
        settle();
    }
    ~Fixture() {
        std::error_code error;
        std::filesystem::remove(file, error);
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;
    Fixture(Fixture&&) = delete;
    Fixture& operator=(Fixture&&) = delete;

    [[nodiscard]] static std::string part(std::string_view place) {
        return std::format("part-{}", kagami::hash64(std::as_bytes(std::span(place))));
    }
    [[nodiscard]] ed::JsonDocument& document() { return documents.all.front().document(); }
    bool control(p::KeyCode code) {
        shell.route(p::KeyEvent{.key = p::KeyCode::LeftControl, .pressed = true});
        const bool used = key(code);
        shell.route(p::KeyEvent{.key = p::KeyCode::LeftControl, .pressed = false});
        return used;
    }
    /// As the owner of the documents does.
    void apply() {
        for (const ed::Action& action : shell.takeActions()) {
            if (const auto* edit = std::get_if<ed::DocumentEdit>(&action)) {
                auto text = edit->change(document().text());
                REQUIRE_MESSAGE(text.has_value(), (text ? "" : text.error().message));
                document().change(edit->info, std::move(*text));
                shell.documents().reload(edit->select);
            }
        }
        settle();
    }
};

TEST_CASE("Document panel: parts are added, moved, edited and removed") {
    Fixture f;
    CHECK(f.shell.editsDocument() == false);
    REQUIRE(f.shown(Fixture::part("/states")));
    f.click(Fixture::part("/states"));
    CHECK(f.shell.editsDocument());
    f.click("document-add");
    f.apply();
    CHECK(ed::jsonAt(f.document().text(), "/states/2/name") == "\"state1\"");
    CHECK(f.text("member-/states/2/name") == "state1"); // It is selected.
    f.click("document-up");
    f.apply();
    CHECK(ed::jsonAt(f.document().text(), "/states/1/name") == "\"state1\"");
    CHECK(f.text("member-/states/1/name") == "state1");

    f.click("member-/states/1/name");
    f.control(p::KeyCode::A);
    f.type("run");
    REQUIRE(f.key(p::KeyCode::Enter));
    f.apply();
    CHECK(f.shown("document-problem")); // Two states have the name.
    CHECK_FALSE(f.shell.tree().enabled(f.shell.tree().find("document-save")));
    f.document().undo();
    f.shell.documents().reload();
    f.settle();
    CHECK_FALSE(f.shown("document-problem"));

    f.click("document-save");
    auto actions = f.shell.takeActions();
    REQUIRE(actions.size() == 1);
    REQUIRE(std::holds_alternative<ed::Save>(actions.front()));
    CHECK(std::get<ed::Save>(actions.front()).document);

    f.click("document-remove");
    f.apply();
    CHECK(ed::namesIn(ed::jsonAt(f.document().text(), "/states").value_or("")).size() == 2);
    while (f.document().canUndo()) {
        f.document().undo();
    }
    CHECK_FALSE(f.document().modified());
}

TEST_CASE("Document panel: undo belongs to where the user worked last") {
    Fixture f;
    f.shell.show({.canUndo = true});
    f.click(Fixture::part("/states"));
    f.settle();
    REQUIRE(f.control(p::KeyCode::Z));
    auto actions = f.shell.takeActions();
    REQUIRE(actions.size() == 1);
    CHECK(std::holds_alternative<ed::DocumentAction>(actions.front()));
    f.click(Fixture::row(f.lamp));
    CHECK_FALSE(f.shell.editsDocument());
    REQUIRE(f.control(p::KeyCode::Z));
    actions = f.shell.takeActions();
    REQUIRE(actions.size() == 1);
    CHECK(std::holds_alternative<ed::Undo>(actions.front()));
}

TEST_CASE("Document panel: the time line of a sequence") {
    Fixture f("sequence", R"({"duration": 4, "tracks": [{"entity": "door", "transform": [
        {"time": 1, "position": [0, 0, 0]}, {"time": 3, "position": [0, 2, 0]}]}]})");
    const std::string keys = "/tracks/0/transform";
    REQUIRE(f.shown("sequence-key" + keys + "/0"));
    CHECK_FALSE(f.shown("document-view")); // That shows the picture of other documents.

    // The middle of the ruler is two seconds.
    f.click("sequence-ruler");
    auto actions = f.shell.takeActions();
    REQUIRE(actions.size() == 1);
    CHECK(std::get<ed::Rehearse>(actions.front()).time == doctest::Approx(2.0).epsilon(0.01));
    CHECK_FALSE(std::get<ed::Rehearse>(actions.front()).run);

    // A key that is added there is as the one before.
    f.click("sequence-label" + keys);
    f.settle();
    f.click("document-add");
    f.apply();
    CHECK(ed::namesIn(ed::jsonAt(f.document().text(), keys).value_or("")).size() == 3);
    CHECK(ed::jsonAt(f.document().text(), keys + "/1/time") == "2");
    CHECK(ed::jsonAt(f.document().text(), keys + "/1/position") == "[0, 0, 0]");

    // One that is dragged stays between its neighbors.
    const auto from = f.rect("sequence-key" + keys + "/1");
    const double y = from.y + (from.height * 0.5);
    f.press("sequence-key" + keys + "/1");
    const float second = f.rect("sequence-ruler").width / 4.0F;
    f.shell.route(p::MouseMoveEvent{from.x + (from.width * 0.5) + (second * 0.5), y});
    f.settle();
    f.apply();
    CHECK(std::stod(ed::jsonAt(f.document().text(), keys + "/1/time").value_or("0")) ==
          doctest::Approx(2.5).epsilon(0.02));
    f.shell.route(p::MouseMoveEvent{from.x + (second * 1.9), y});
    f.settle();
    f.apply();
    CHECK(ed::jsonAt(f.document().text(), keys + "/1/time") == "2.99");
    f.release();
    f.apply();
    f.document().undo(); // The whole drag.
    CHECK(ed::jsonAt(f.document().text(), keys + "/1/time") == "2");

    f.shell.documents().showTime(4.0, false);
    f.click("sequence-play");
    actions = f.shell.takeActions();
    REQUIRE(actions.size() == 1);
    CHECK(std::get<ed::Rehearse>(actions.front()).time == 0.0); // From the end: once more.
    CHECK(std::get<ed::Rehearse>(actions.front()).run);
}

TEST_CASE("Graph view: states stand by their distance from the first one") {
    const ed::GraphPicture graph = ed::graphOf(R"({"states": [{"name": "a", "clip": "A"},
        {"name": "b", "blend": {"clips": [{"clip": "B"}, {"clip": "C"}]}},
        {"name": "c", "clip": "C"}, {"name": "d", "clip": "D"}], "transitions": [
        {"from": "b", "to": "c"}, {"from": "a", "to": "b"}, {"from": "*", "to": "d"},
        {"from": "c", "to": "gone"}]})");
    REQUIRE(graph.states.size() == 4);
    CHECK(graph.states[1].clips == "B, C");
    REQUIRE(graph.transitions.size() == 4);
    CHECK(graph.transitions[2].value_or(ed::GraphArrow{.from = 0}).from == std::nullopt);
    CHECK_FALSE(graph.transitions[3].has_value());
    CHECK(ed::columnsOf(graph, 5) == std::vector<std::size_t>{0, 1, 2, 0});
    CHECK(ed::columnsOf(graph, 2) == std::vector<std::size_t>{0, 1, 1, 0});
}

TEST_CASE("Document panel: transitions are drawn between the states of a graph") {
    Fixture f;
    f.click("graph-arrow-0");
    CHECK(f.shown("member-/transitions/0/seconds")); // It is selected.
    f.press("graph-state-1");
    const auto idle = f.rect("graph-state-0");
    f.shell.route(p::MouseMoveEvent{idle.x + 10.0, idle.y + 10.0});
    f.release();
    f.apply();
    CHECK(ed::jsonAt(f.document().text(), "/transitions/1/from") == "\"run\"");
    CHECK(ed::jsonAt(f.document().text(), "/transitions/1/to") == "\"idle\"");
    CHECK(f.shown("graph-arrow-1"));
    CHECK_FALSE(f.shown("document-problem"));
}

} // namespace
