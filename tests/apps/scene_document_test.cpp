// SPDX-License-Identifier: Apache-2.0
// Scene documents of the editor (RFC 0006 §§3.3 and 7).
#include "json_text.hpp"
#include "scene_document.hpp"

#include <kagami/core/random.hpp>
#include <kagami/platform/system.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
namespace rt = kagami::runtime;
using kagami::editor::SceneDocument;

// Spaced by hand, with every reference between entities, and numbers that no writer would choose.
constexpr std::string_view kScene = R"(
{
  "schema_version": 32,
  "resources": {
    "Camera": {"position": [9, 13.50, 18]},
    "Fog": { "density" : 1e-2 }
  },
  "entities": [
    {
      "id": 3,
      "components": {
        "Name": {"value": "floor"},
        "Transform": {},
        "RigidBody": {"halfExtents": [4.0, 0.5, 4]}
      }
    },
    { "id": 10, "components": { "Name": {"value": "lamp"}, "Transform": {"position": [1.0,2,3]},
        "Light": {"kind": "Spot", "intensity": 1.0E2}, "Persistent": {"key": 4} } },
    {
      "id": 4,
      "components": {
        "Transform": {"position": [0, 3, 0]},
        "RigidBody": {"motion": "Dynamic"},
        "Joint": {"a": 4, "b": 3, "kind": "Distance", "limitMin": 1, "limitMax": 5}
      }
    } ,
    {"id": 7, "components": {"Transform": {}, "CameraRig": {"target": 10}, "IkTarget": {"model": 4}}},
    {"id": 8}
  ]
}
)";

template <typename T>
[[nodiscard]] rt::ComponentEdit put(rt::Entity entity, const T& value) {
    const auto bytes = std::as_bytes(std::span(&value, 1));
    return {
        .entity = entity, .component = rt::kComponentId<T>, .value = {bytes.begin(), bytes.end()}};
}
template <typename T>
[[nodiscard]] rt::ComponentEdit drop(rt::Entity entity) {
    return {.entity = entity, .component = rt::kComponentId<T>};
}

/// What a scene says, whatever handles its entities have: by the ids and in the order of the file.
[[nodiscard]] std::string contentOf(const rt::Registry& scene, const rt::SceneIds& ids) {
    std::string content;
    // The camera is what the world is seen through, which a rig moves.
    for (std::uint32_t type = 0; type < rt::kResourceCount; ++type) {
        if (type != rt::kResourceId<rt::Camera> && type != rt::kResourceId<rt::PreviousCamera> &&
            type != rt::kResourceId<rt::CameraView>) {
            const auto& info = *rt::kResources[type].info;
            content += rt::writeStructJson(
                info, {static_cast<const std::byte*>(scene.resource(type)), info.size});
        }
    }
    for (const auto& [id, entity] : ids.entities) {
        content += '\n' + std::to_string(id);
        for (std::uint32_t type = 0; type < rt::kComponentCount; ++type) {
            const void* value = scene.component(entity, type);
            // Those a rig moves too, and how often something was placed anew.
            const bool moves = scene.get<rt::CameraRig>(entity) != nullptr &&
                               (type == rt::kComponentId<rt::Transform> ||
                                type == rt::kComponentId<rt::CameraRig>);
            if (value != nullptr && !moves && type != rt::kComponentId<rt::PreviousTransform>) {
                const auto& info = *rt::kComponents[type].info;
                content += info.name;
                content += rt::writeStructJson(
                    info, {static_cast<const std::byte*>(value), info.size}, ids);
            }
        }
    }
    return content;
}

struct Open {
    SceneDocument document;
    rt::World world;

    explicit Open(std::string_view text) : document(read(text)), world(load(document)) {}

    static SceneDocument read(std::string_view text) {
        auto opened = SceneDocument::open(std::string(text));
        REQUIRE_MESSAGE(opened.has_value(), (opened ? "" : opened.error().message));
        return std::move(*opened);
    }
    static rt::World load(const SceneDocument& document) {
        auto world = rt::World::create(document.scene());
        REQUIRE_MESSAGE(world.has_value(), (world ? "" : world.error().message));
        return std::move(*world);
    }
    [[nodiscard]] rt::Entity at(std::uint64_t id) const { return document.ids().entities.at(id); }
    void apply(const rt::EditScene& edit, std::uint64_t group = 0) {
        const auto applied = document.apply(world, {.name = "edit", .group = group}, edit);
        REQUIRE_MESSAGE(applied.has_value(), (applied ? "" : applied.error().message));
    }
    [[nodiscard]] std::string content() const {
        return contentOf(world.registry(), document.ids());
    }
    /// The world is the one that the text gives.
    void check() const {
        const Open again(document.text());
        CHECK(content() == again.content());
    }
};

/// `text` with one piece in place of another.
[[nodiscard]] std::string with(std::string_view text, std::string_view old, std::string_view now) {
    std::string out(text);
    REQUIRE(out.contains(old));
    return out.replace(out.find(old), old.size(), now);
}

TEST_CASE("Json text: what is split joins to the same bytes") {
    using kagami::editor::join;
    using kagami::editor::split;
    for (const std::string_view text : {"{}", "[ ]", R"({ "a" : 1 ,"b":[1, {"c": "}\"]"}] })",
                                        "[1,2 , 3\n]", "{\"a\": {\n}, \"b\": -1.5e3}"}) {
        CHECK(join(split(text)) == text);
    }
    auto list = split(R"({"a":  1, "b": [2,3]})");
    list.set("b", "4");
    list.set("c", "5");
    list.erase("a");
    CHECK(join(list) == R"({ "b": 4, "c": 5})");
    CHECK(kagami::editor::spaced(R"({"a":[1,2],"b,:":"\",:"})") ==
          R"({"a": [1, 2], "b,:": "\",:"})");
}

TEST_CASE("Scene documents: every scene of the repository keeps its bytes") {
    std::size_t scenes = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(KAGAMI_ASSET_DIR)) {
        if (!entry.path().string().ends_with(".scene.json")) {
            continue;
        }
        ++scenes;
        const std::string name = entry.path().filename().string();
        CAPTURE(name);
        const auto bytes = kagami::platform::readFile(entry.path());
        REQUIRE(bytes.has_value());
        std::string text(bytes->size(), '\0');
        std::ranges::transform(*bytes, text.begin(),
                               [](std::byte b) { return static_cast<char>(b); });
        const SceneDocument document = Open::read(text);
        CHECK(document.text() == text);
        CHECK_FALSE(document.modified());
    }
    CHECK(scenes >= 5);
}

TEST_CASE("Scene documents: an edit writes the fields that it changes") {
    Open open(kScene);
    const auto text = [&] { return open.document.text(); };
    rt::Transform moved = *open.world.registry().get<rt::Transform>(open.at(10));
    moved.position.x = -1.25;
    open.apply({.components = {put(open.at(10), moved)}});
    std::string expected = with(kScene, "[1.0,2,3]", "[-1.25, 2.0, 3.0]");
    CHECK(text() == expected);
    CHECK(open.document.modified());

    moved.scale = {2.0F, 2.0F, 0.1F};
    open.apply({.components = {put(open.at(10), moved)}});
    expected = with(expected, "[-1.25, 2.0, 3.0]", "[-1.25, 2.0, 3.0], \"scale\": [2.0, 2.0, 0.1]");
    CHECK(text() == expected);

    rt::Fog fog = open.world.registry().resource<rt::Fog>();
    fog.density = 0.5F;
    const auto fogBytes = std::as_bytes(std::span(&fog, 1));
    open.apply({.resources = {{.resource = rt::kResourceId<rt::Fog>,
                               .value = {fogBytes.begin(), fogBytes.end()}}}});
    expected = with(expected, "1e-2", "0.5");
    CHECK(text() == expected);

    // New components, of a new entity too, state what is not the default.
    open.apply({.components = {put(open.at(3), rt::Persistent{.key = 9}),
                               drop<rt::Persistent>(open.at(10))}});
    expected =
        with(expected, "4.0, 0.5, 4]}", "4.0, 0.5, 4]},\n        \"Persistent\": {\"key\": 9}");
    expected = with(expected, R"(, "Persistent": {"key": 4})", "");
    CHECK(text() == expected);
    const rt::Entity next = open.world.registry().upcoming(0);
    open.apply({.created = 1,
                .components = {put(next, rt::Transform{.position = {0, 1, 0}}),
                               put(next, rt::IkTarget{.model = next})}});
    expected = with(expected, "{\"id\": 8}", R"({"id": 8},
    {
      "id": 11,
      "components": {
        "Transform": {"position": [0.0, 1.0, 0.0]},
        "IkTarget": {"model": 11}
      }
    })");
    CHECK(text() == expected);
    open.check();

    // Nothing changes, so nothing is there to undo.
    std::size_t edits = 0;
    open.apply({.components = {put(open.at(10), moved)}});
    for (; open.document.canUndo(); ++edits) {
        REQUIRE(open.document.undo(open.world).has_value());
    }
    CHECK(edits == 5);
    CHECK(text() == kScene);
    CHECK_FALSE(open.document.modified());
}

TEST_CASE("Scene documents: what names a removed entity names none, until it is back") {
    Open open(kScene);
    const std::string before = open.content();
    open.apply({.removed = {open.at(4), open.at(10)}});
    const std::string text = open.document.text();
    CHECK(text.contains(R"("CameraRig": {"target": 0}, "IkTarget": {"model": 0})"));
    CHECK_FALSE(text.contains("lamp"));
    open.check();
    REQUIRE(open.document.undo(open.world).has_value());
    CHECK(open.document.text() == kScene);
    CHECK(open.content() == before);
    CHECK(open.world.registry().get<rt::CameraRig>(open.at(7))->target == open.at(10));
    REQUIRE(open.document.redo(open.world).has_value());
    CHECK(open.document.text() == text);
    open.apply({.removed = {open.at(3), open.at(7), open.at(8)}});
    CHECK(open.document.ids().entities.empty());
    open.check();
    open.apply({.created = 1}); // Its id is new, too.
    CHECK(open.document.ids().entities.begin()->first == 11);
    open.check();
}

TEST_CASE("Scene documents: a refused edit changes neither the text nor the world") {
    Open open(kScene);
    const std::uint64_t hash = open.world.stateHash();
    const rt::Entity next = open.world.registry().upcoming(0);
    const auto refused = [&](const rt::EditScene& edit) {
        const bool failed = !open.document.apply(open.world, {.name = "bad"}, edit).has_value();
        return failed && open.document.text() == kScene && open.world.stateHash() == hash &&
               !open.document.canUndo() && open.document.ids().entities.size() == 5;
    };
    CHECK(refused({.created = 1, .components = {put(next, rt::Persistent{.key = 4})}}));
    CHECK(refused({.components = {put(open.at(3), rt::Transform{.scale = {0, 1, 1}})}}));
    CHECK(refused({.components = {put(next, rt::Transform{})}}));
    CHECK(refused({.removed = {open.at(3), open.at(3)}}));
}

TEST_CASE("Scene documents: a drag is one edit, and a save ends it") {
    Open open(kScene);
    const auto drag = [&](double x, std::uint64_t group) {
        open.apply({.components = {put(open.at(3), rt::Transform{.position = {x, 0, 0}})}}, group);
    };
    drag(1, 1);
    drag(2, 1);
    drag(3, 2);
    REQUIRE(open.document.undo(open.world).has_value());
    CHECK(open.world.registry().get<rt::Transform>(open.at(3))->position.x == 2.0);
    open.document.setSaved();
    CHECK_FALSE(open.document.modified());
    drag(4, 1); // In the group of the last edit, which is in the file by now.
    CHECK(open.document.modified());
    REQUIRE(open.document.undo(open.world).has_value());
    CHECK_FALSE(open.document.modified());
    REQUIRE(open.document.undo(open.world).has_value());
    CHECK(open.document.text() == kScene);
    CHECK(open.document.modified()); // The file has x = 2.
    drag(5, 3);                      // The way to the saved state is gone.
    CHECK(open.document.modified());
    CHECK_FALSE(open.document.canRedo());
}

TEST_CASE("Scene documents: an older scene gets the current version with its first edit") {
    // Only the version differs since v3.
    const std::string old = with(kScene, "\"schema_version\": 32", "\"schema_version\": 28");
    Open open(old);
    CHECK(open.document.text() == old);
    open.apply({.components = {put(open.at(8), rt::Transform{})}});
    CHECK(open.document.text() ==
          with(kScene, "{\"id\": 8}", "{\"id\": 8, \"components\": {\"Transform\": {}}}"));
    REQUIRE(open.document.undo(open.world).has_value());
    CHECK(open.document.text() == old);

    // The entities of v1 look different.
    Open first(R"({"schema_version": 1, "entities": [{"id": 5, "name": "a",
        "transform": {"position": [1, 2, 3]}}]})");
    first.apply({.components = {put(first.at(5), rt::Transform{})}});
    first.check();
}

/// Edits that mostly fit the scene.
class RandomEdits {
public:
    [[nodiscard]] std::size_t below(std::size_t count) {
        return random_.nextBounded(static_cast<std::uint32_t>(count));
    }
    [[nodiscard]] rt::EditScene next(const Open& open) {
        const rt::Entity entity = pick(open);
        switch (entity.isValid() ? below(10) : 0) {
        case 0:
            return creation(open);
        case 1: {
            const rt::Entity other = pick(open);
            return {.removed = other == entity ? std::vector{entity} : std::vector{entity, other}};
        }
        case 2:
            return {.components = {drop<rt::RigidBody>(entity), drop<rt::Joint>(entity)}};
        case 3:
            return {.components = {put(entity, rt::CameraRig{.target = pick(open)}),
                                   drop<rt::RigidBody>(entity), put(entity, rt::Transform{})}};
        case 4: {
            rt::Fog fog;
            fog.density = static_cast<float>(number());
            const auto bytes = std::as_bytes(std::span(&fog, 1));
            return {.resources = {{.resource = rt::kResourceId<rt::Fog>,
                                   .value = {bytes.begin(), bytes.end()}}}};
        }
        default:
            return {.components = {
                        put(entity, rt::Transform{.position = {number(), number(), number()},
                                                  .rotation = kagami::quatFromAxisAngle(
                                                      {0, 1, 0}, static_cast<float>(number()))})}};
        }
    }

private:
    [[nodiscard]] double number() { return static_cast<double>(below(2000)) / 7.0; }
    [[nodiscard]] rt::Entity pick(const Open& open) {
        const auto& entities = open.document.ids().entities;
        if (entities.empty()) {
            return {};
        }
        const auto place = static_cast<std::ptrdiff_t>(below(entities.size()));
        return std::next(entities.begin(), place)->second;
    }
    [[nodiscard]] rt::EditScene creation(const Open& open) {
        rt::EditScene edit{.created = static_cast<std::uint32_t>(1 + below(3))};
        for (std::uint32_t i = 0; i < edit.created; ++i) {
            const rt::Entity made = open.world.registry().upcoming(i);
            edit.components.push_back(put(made, rt::Persistent{.key = ++key_}));
            edit.components.push_back(put(made, rt::Transform{.position = {number(), 0, 0}}));
            edit.components.push_back(put(made, rt::RigidBody{}));
            edit.components.push_back(put(made, rt::IkTarget{.model = pick(open)}));
        }
        return edit;
    }

    kagami::Pcg32 random_;
    std::uint32_t key_ = 100;
};

TEST_CASE("Scene documents: random edits, undone completely, give the first state bit for bit") {
    RandomEdits random;
    Open open(kScene);
    const std::string content = open.content();
    std::vector<std::string> texts{open.document.text()};
    std::size_t refused = 0;
    std::size_t redone = 0;
    const auto undoTo = [&](std::size_t count) {
        while (texts.size() > count) {
            texts.pop_back();
            const auto undone = open.document.undo(open.world);
            REQUIRE_MESSAGE(undone.has_value(), (undone ? "" : undone.error().message));
            REQUIRE(open.document.text() == texts.back());
        }
    };
    const auto wander = [&] {
        const std::vector<std::string> whole = texts;
        undoTo(texts.size() - random.below(5));
        while (texts.size() < whole.size() && random.below(4) != 0) {
            REQUIRE(open.document.redo(open.world).has_value());
            texts.push_back(whole[texts.size()]);
            REQUIRE(open.document.text() == texts.back());
            ++redone;
        }
    };
    for (int step = 0; step < 400; ++step) {
        if (random.below(8) == 0 && texts.size() > 5) {
            wander();
            open.check();
        }
        if (!open.document.apply(open.world, {.name = "random"}, random.next(open))) {
            ++refused;
            REQUIRE(open.document.text() == texts.back());
        } else if (open.document.text() != texts.back()) {
            texts.push_back(open.document.text());
        }
    }
    CHECK(refused < 100);
    CHECK(redone > 10);
    open.check();
    undoTo(1);
    CHECK_FALSE(open.document.canUndo());
    CHECK(open.document.text() == kScene);
    CHECK(open.content() == content);
}

} // namespace
