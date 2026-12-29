// SPDX-License-Identifier: Apache-2.0
// Prefab instances, groups and the edits of agents in a scene document (RFC 0006 §2 F6 and F10).
#include "prefab_edits.hpp"
#include "scene_document.hpp"

#include <kagami/core/guid.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
namespace ed = kagami::editor;
namespace rt = kagami::runtime;

constexpr std::string_view kGuid = "11111111-2222-4333-8444-555555555555";

// A lamp of a post and a light that names it.
constexpr std::string_view kLamp = R"({
  "schema_version": 33,
  "entities": [
    {"id": 1, "components": {"Name": {"value": "post"}, "Transform": {"position": [1, 0, 0]}}},
    {"id": 2, "components": {"Transform": {"position": [0, 2, 0]}, "Light": {"intensity": 5},
      "IkTarget": {"model": 1}}}
  ]
})";

constexpr std::string_view kScene = R"({
  "schema_version": 33,
  "entities": [
    {"id": 1, "components": {"Name": {"value": "floor"}, "Transform": {}}},
    {"id": 2, "components": {"Transform": {}}}
  ],
  "groups": [{"id": 5, "name": "Props", "members": [1, 2]}],
  "prefabs": [
    {"id": 9, "prefab": "11111111-2222-4333-8444-555555555555",
     "position": [10, 0, 0], "rotation": [0, 0.70710678, 0, 0.70710678], "scale": [2, 2, 2]}
  ]
})";

template <typename T>
[[nodiscard]] rt::ComponentEdit put(rt::Entity entity, const T& value) {
    const auto bytes = std::as_bytes(std::span(&value, 1));
    return {
        .entity = entity, .component = rt::kComponentId<T>, .value = {bytes.begin(), bytes.end()}};
}

struct Fixture {
    std::string lamp{kLamp};
    ed::SceneDocument document =
        ed::SceneDocument::open(std::string(kScene),
                                [this](const kagami::Guid& guid) -> kagami::Result<std::string> {
                                    CHECK(guid == kagami::parseGuid(kGuid).value());
                                    return lamp;
                                })
            .value();
    rt::World world = rt::World::create(document.scene()).value();

    [[nodiscard]] rt::Entity member(std::uint64_t id, std::uint64_t instance = 9) const {
        for (const rt::Entity entity : document.entitiesOf(instance)) {
            if (const auto member = document.memberOf(entity); member && member->id == id) {
                return entity;
            }
        }
        FAIL("no such member");
        return {};
    }
    [[nodiscard]] const rt::Transform& place(rt::Entity entity) const {
        return *world.registry().get<rt::Transform>(entity);
    }
    /// The world is the one that the text would open as.
    void checkText() const {
        const auto again = ed::SceneDocument::open(document.text(), [this](const kagami::Guid&) {
            return kagami::Result<std::string>(lamp);
        });
        REQUIRE(again.has_value());
        CHECK(again->scene().size() == world.registry().size());
        for (const auto& [id, entity] : again->ids().entities) {
            CHECK(document.ids().entities.contains(id));
        }
        for (const auto& instance : again->metadata().prefabs) {
            const auto now = document.entitiesOf(instance.id);
            const auto then = again->entitiesOf(instance.id);
            REQUIRE(now.size() == then.size());
            for (std::size_t i = 0; i < now.size(); ++i) {
                const auto& a = *world.registry().get<rt::Transform>(now[i]);
                const auto& b = *again->scene().get<rt::Transform>(then[i]);
                CHECK(std::abs(a.position.x - b.position.x) < 1e-4);
                CHECK(std::abs(a.position.y - b.position.y) < 1e-4);
                CHECK(std::abs(a.position.z - b.position.z) < 1e-4);
                CHECK(a.scale.x == doctest::Approx(b.scale.x));
            }
        }
    }
};

TEST_CASE("Scene prefabs: the world has the entities of an instance, the file only the instance") {
    const Fixture f;
    CHECK(f.world.registry().size() == 4);
    CHECK(f.document.ids().entities.size() == 2);
    CHECK(f.document.entitiesOf(9).size() == 2);
    CHECK_FALSE(f.document.memberOf(f.document.ids().entities.at(1)).has_value());
    CHECK(f.world.registry().get<rt::IkTarget>(f.member(2))->model == f.member(1));
    CHECK(f.place(f.member(2)).position.y == doctest::Approx(4.0));
    CHECK(f.document.text() == kScene);
}

TEST_CASE("Scene prefabs: an edit of a member becomes an override in the space of the prefab") {
    Fixture f;
    const rt::Entity light = f.member(2);
    rt::Transform moved = f.place(light);
    moved.position.y += 2.0;
    rt::Light bright = *f.world.registry().get<rt::Light>(light);
    bright.intensity = 7.0F;
    REQUIRE(f.document
                .apply(f.world, {.name = "Move"},
                       {.components = {put(light, moved), put(light, bright)}})
                .has_value());
    CHECK(f.place(light).position.y == doctest::Approx(6.0));
    CHECK(f.world.registry().get<rt::Light>(light)->intensity == 7.0F);
    const auto& overrides = f.document.metadata().prefabs.front().overridesJson;
    CHECK(overrides.at(2).contains("intensity"));
    CHECK_FALSE(overrides.at(2).contains("color"));
    f.checkText();

    REQUIRE(f.document.undo(f.world).has_value());
    CHECK(f.document.text() == kScene);
    CHECK(f.document.entitiesOf(9)[1] == light); // The same one, so a selection holds.
    CHECK(f.place(light).position.y == doctest::Approx(4.0));
    REQUIRE(f.document.redo(f.world).has_value());
    CHECK(f.place(light).position.y == doctest::Approx(6.0));
}

TEST_CASE("Scene prefabs: a part stays, the whole instance can go and come back") {
    Fixture f;
    CHECK_FALSE(f.document.apply(f.world, {.name = "Delete"}, {.removed = {f.member(2)}}));
    CHECK(f.document.text() == kScene);

    REQUIRE(f.document
                .apply(f.world, {.name = "Delete"},
                       {.removed = {f.member(1), f.member(2), f.document.ids().entities.at(2)}})
                .has_value());
    CHECK(f.world.registry().size() == 1);
    CHECK(f.document.metadata().prefabs.empty());
    CHECK(f.document.metadata().groups.front().members == std::vector<std::uint64_t>{1});
    f.checkText();
    REQUIRE(f.document.undo(f.world).has_value());
    CHECK(f.document.text() == kScene);
    CHECK(f.world.registry().size() == 4);
    CHECK(f.world.registry().get<rt::IkTarget>(f.member(2))->model == f.member(1));
}

TEST_CASE("Scene prefabs: placing, adding and regrouping are edits of the text") {
    Fixture f;
    const rt::Entity post = f.member(1);
    const auto placed = ed::placePrefabInstance(f.document.text(), 9, {0.0, 1.0, 0.0},
                                                kagami::Quat{}, {1.0F, 1.0F, 1.0F});
    REQUIRE(placed.has_value());
    REQUIRE(f.document.applyText(f.world, {.name = "Place"}, *placed).has_value());
    CHECK(f.member(1) == post);
    CHECK(f.place(post).position.x == doctest::Approx(1.0));
    CHECK(f.place(post).position.y == doctest::Approx(1.0));

    const auto added = ed::addPrefabInstance(
        f.document.text(),
        {.prefab = kagami::parseGuid(kGuid).value_or(kagami::Guid{}), .position = {5.0, 0.0, 0.0}});
    REQUIRE(added.has_value());
    REQUIRE(f.document.applyText(f.world, {.name = "Add"}, *added).has_value());
    CHECK(f.world.registry().size() == 6);
    const auto grouped = ed::setPrefabGroup(f.document.text(), 9, 5);
    REQUIRE(grouped.has_value());
    REQUIRE(f.document.applyText(f.world, {.name = "Group"}, *grouped).has_value());
    CHECK(f.document.metadata().prefabs.front().group == 5);
    f.checkText();
    for (int i = 0; i < 3; ++i) {
        REQUIRE(f.document.undo(f.world).has_value());
    }
    CHECK(f.document.text() == kScene);
    CHECK(f.world.registry().size() == 4);
}

TEST_CASE("Scene prefabs: a changed prefab changes its instances, without an edit") {
    Fixture f;
    const std::size_t at = f.lamp.find("\"intensity\": 5");
    f.lamp.replace(at, 14, "\"intensity\": 8");
    REQUIRE(f.document.refreshPrefabs(f.world).has_value());
    CHECK(f.world.registry().get<rt::Light>(f.member(2))->intensity == 8.0F);
    CHECK_FALSE(f.document.canUndo());

    const std::string good = std::exchange(f.lamp, "{");
    CHECK_FALSE(f.document.refreshPrefabs(f.world).has_value());
    CHECK(f.document.entitiesOf(9).size() == 2);
    f.lamp = good;
    CHECK(f.document.refreshPrefabs(f.world).has_value());
}

TEST_CASE("Scene prefabs: what an agent did to the world is one edit") {
    Fixture f;
    const rt::Registry before = f.world.registry();
    const rt::Entity floor = f.document.ids().entities.at(1);
    const rt::Entity made = before.upcoming(0);
    rt::Transform moved = f.place(floor);
    moved.position.x = 3.0;
    rt::Transform lifted = f.place(f.member(1));
    lifted.position.y = 1.0;
    REQUIRE(f.world
                .apply(rt::EditScene{
                    .created = 1,
                    .components = {put(floor, moved), put(made, moved), put(f.member(1), lifted)},
                    .removed = {f.document.ids().entities.at(2)}})
                .has_value());
    REQUIRE(f.document.adopt(before, f.world.registry(), {.name = "Agent"}).has_value());
    CHECK(f.document.ids().entities.at(3) == made);
    CHECK_FALSE(f.document.ids().entities.contains(2));
    f.checkText();
    REQUIRE(f.document.undo(f.world).has_value());
    CHECK(f.document.text() == kScene);
    CHECK(f.place(floor).position.x == 0.0);
    CHECK(f.world.registry().size() == 4);
    CHECK_FALSE(f.document.canUndo());
    REQUIRE(f.document.redo(f.world).has_value());
    f.checkText();
}

} // namespace
