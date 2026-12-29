// SPDX-License-Identifier: Apache-2.0
#include "entity_edits.hpp"
#include "scene_document.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
namespace ed = kagami::editor;
namespace rt = kagami::runtime;

constexpr std::string_view kScene = R"({"schema_version": 33, "entities": [
  {"id": 1, "components": {"Name": {"value": "floor"}, "Transform": {}, "RigidBody": {}}},
  {"id": 2, "components": {"Name": {"value": "crate 1"}, "Transform": {"position": [0, 3, 0]},
    "RigidBody": {"motion": "Dynamic"}, "Persistent": {"key": 7},
    "Joint": {"a": 2, "b": 1, "kind": "Distance", "limitMin": 1, "limitMax": 5}}},
  {"id": 3, "components": {"Name": {"value": "crate 2"}, "Transform": {},
    "CameraRig": {"target": 2}}}
]})";

struct Scene {
    ed::SceneDocument document;
    rt::World world;

    explicit Scene(std::string_view text) : document(read(text)), world(load(document)) {}
    static ed::SceneDocument read(std::string_view text) {
        auto opened = ed::SceneDocument::open(std::string(text));
        REQUIRE(opened.has_value());
        return std::move(*opened);
    }
    static rt::World load(const ed::SceneDocument& document) {
        auto world = rt::World::create(document.scene());
        REQUIRE(world.has_value());
        return std::move(*world);
    }
    [[nodiscard]] rt::Entity at(std::uint64_t id) const { return document.ids().entities.at(id); }
    [[nodiscard]] std::string_view name(std::uint64_t id) const {
        return rt::nameOf(world.registry(), at(id));
    }
    template <typename T>
    [[nodiscard]] const T& get(std::uint64_t id) const {
        const T* value = world.registry().get<T>(at(id));
        REQUIRE(value != nullptr);
        return *value;
    }
    void apply(const rt::EditScene& edit) {
        const auto applied = document.apply(world, {.name = "edit"}, edit);
        REQUIRE_MESSAGE(applied.has_value(), (applied ? "" : applied.error().message));
    }
};

TEST_CASE("Entity edits: copies name each other, and have names and keys of their own") {
    Scene scene(kScene);
    const std::array both{scene.at(2), scene.at(3)};
    scene.apply(ed::duplicateEntities(scene.world.registry(), both));
    REQUIRE(scene.document.ids().entities.size() == 5);
    CHECK(scene.name(4) == "crate 3");
    CHECK(scene.name(5) == "crate 4");
    CHECK(scene.get<rt::Persistent>(4).key == 8);
    CHECK(scene.get<rt::Joint>(4).a == scene.at(4));
    CHECK(scene.get<rt::Joint>(4).b == scene.at(1)); // It was not copied.
    CHECK(scene.get<rt::CameraRig>(5).target == scene.at(4));
    CHECK(scene.get<rt::CameraRig>(3).target == scene.at(2));
    REQUIRE(scene.document.undo(scene.world).has_value());
    CHECK(scene.document.text() == kScene);
}

TEST_CASE("Entity edits: the clipboard goes to another scene") {
    const Scene from(kScene);
    const std::array both{from.at(2), from.at(3)};
    const std::string text = ed::copyEntities(from.world.registry(), both);
    Scene to(R"({"schema_version": 33, "entities": [{"id": 9}]})");
    for (const std::uint64_t first : {10U, 12U}) {
        const auto edit = ed::pasteEntities(to.world.registry(), text);
        REQUIRE_MESSAGE(edit.has_value(), (edit ? "" : edit.error().message));
        to.apply(*edit);
        CHECK(to.get<rt::CameraRig>(first + 1).target == to.at(first));
        CHECK(to.get<rt::Joint>(first).b == rt::Entity{});
        CHECK(to.get<rt::Transform>(first).position.y == 3.0);
    }
    CHECK(to.name(10) == "crate 1");
    CHECK(to.name(12) == "crate 3");
    CHECK(to.get<rt::Persistent>(12).key == 8);
    CHECK_FALSE(ed::pasteEntities(to.world.registry(), "a note").has_value());
    CHECK_FALSE(ed::pasteEntities(to.world.registry(), R"({"a": 1})").has_value());
}

TEST_CASE("Entity edits: new entities stand where they should, and lights shine down") {
    Scene scene(kScene);
    for (const auto kind : {ed::NewEntity::Empty, ed::NewEntity::Spot, ed::NewEntity::Rect,
                            ed::NewEntity::Sun, ed::NewEntity::Spot}) {
        scene.apply(ed::createEntity(scene.world.registry(), kind, {1, 2, 3}));
    }
    CHECK(scene.name(4) == "Empty");
    CHECK(scene.name(5) == "Spot light");
    CHECK(scene.name(8) == "Spot light 2");
    const auto& lamp = scene.get<rt::Transform>(5);
    CHECK(lamp.position.z == 3.0);
    CHECK(kagami::rotate(lamp.rotation, kagami::Vec3{0, 0, -1}).y == doctest::Approx(-1.0));
    // A world has one sun.
    CHECK_FALSE(scene.document
                    .apply(scene.world, {.name = "second"},
                           ed::createEntity(scene.world.registry(), ed::NewEntity::Sun, {}))
                    .has_value());
}

} // namespace
