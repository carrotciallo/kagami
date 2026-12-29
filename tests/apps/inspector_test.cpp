// SPDX-License-Identifier: Apache-2.0
#include "field_values.hpp"
#include "inspector.hpp"
#include "shell_fixture.hpp"

#include <kagami/render_2d/text.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace ed = kagami::editor;
namespace rt = kagami::runtime;
namespace w = kagami::widgets;
using kagami::Guid;

/// A world that takes the edits of an inspector, as the editor does.
struct Fixture {
    rt::World world = *rt::World::create(rt::Registry{});
    ed::Inspector inspector{world.registry(), ed::Language::English};

    [[nodiscard]] kagami::Result<void> apply(const rt::EditScene& edit) {
        return world.apply(edit).transform([](const rt::CommandResult&) {});
    }
    rt::Entity create(const char* name) {
        const rt::Entity entity = world.registry().upcoming(0);
        rt::Name value;
        std::ranges::copy(std::string_view(name), value.value.begin());
        const auto bytes = std::as_bytes(std::span(&value, 1));
        REQUIRE(apply({.created = 1,
                       .components = {{.entity = entity,
                                       .component = rt::kComponentId<rt::Name>,
                                       .value = {bytes.begin(), bytes.end()}}}}));
        return entity;
    }
    [[nodiscard]] bool shows(std::span<const rt::Entity> entities, std::string_view id) const {
        return std::ranges::any_of(inspector.sections(entities), [&](const auto& section) {
            return std::ranges::contains(section.properties, id, &w::Property::id);
        });
    }
    [[nodiscard]] w::Property find(std::span<const rt::Entity> entities,
                                   std::string_view id) const {
        for (const w::PropertySection& section : inspector.sections(entities)) {
            const auto found = std::ranges::find(section.properties, id, &w::Property::id);
            if (found != section.properties.end()) {
                return *found;
            }
        }
        FAIL("no property ", std::string(id));
        return {};
    }
    [[nodiscard]] kagami::Result<void> edit(std::span<const rt::Entity> entities,
                                            const w::PropertyEdit& change) {
        const auto edit = inspector.edit(entities, change);
        return edit ? apply(edit->edit) : std::unexpected(edit.error());
    }
    /// Sets number `part` of a property that is there.
    [[nodiscard]] kagami::Result<void> set(std::span<const rt::Entity> entities,
                                           std::string_view id, std::size_t part, double number) {
        auto numbers = std::get<w::Numbers>(find(entities, id).value);
        numbers.values.at(part) = number;
        return edit(entities, {.id = std::string(id), .value = std::move(numbers), .part = part});
    }
};

std::string errorOf(const kagami::Result<void>& result) {
    return result ? std::string{} : result.error().message;
}

/// Their limits hang on other fields too; there the world says what is wrong.
constexpr std::array<std::string_view, 3> kBoundTogether{
    "Joint.frequency", "Navigation.agentHeight", "Navigation.cellSize"};

/// Sets every number of `sections` to both ends of its range, one at a time.
void checkRanges(Fixture& f, std::span<const rt::Entity> entities,
                 const std::vector<w::PropertySection>& sections, std::string_view id) {
    for (const w::PropertySection& section : sections) {
        if (section.id != id) {
            continue;
        }
        for (const w::Property& property : section.properties) {
            const auto* numbers = std::get_if<w::Numbers>(&property.value);
            for (std::size_t i = 0; numbers != nullptr && i < numbers->values.size(); ++i) {
                for (const double end : {numbers->least, numbers->most}) {
                    if (std::abs(end) > 1e8 || std::ranges::contains(kBoundTogether, property.id)) {
                        continue; // The schema gives no limit.
                    }
                    const auto done = f.set(entities, property.id, i, end);
                    CHECK_MESSAGE(done.has_value(), property.id, " = ", end, ": ", errorOf(done));
                    REQUIRE(f.set(entities, property.id, i, numbers->values[i]));
                }
            }
        }
    }
}

TEST_CASE("ED1: the inspector shows every component, and the world takes what its fields allow") {
    const Fixture all;
    for (const w::MenuItem& component : all.inspector.components()) {
        CAPTURE(component.id);
        if (component.id == "Sequence" || component.id == "AnimationGraph") {
            continue; // They need cooked assets.
        }
        Fixture f;
        const std::array one{f.create("one")};
        const std::string choice =
            ed::Inspector::neededBy(component.id) ? "00000000-0000-4000-8000-000000000001" : "";
        if (component.id != "Transform") {
            REQUIRE(f.apply(f.inspector.add(one, "Transform").edit));
        }
        CHECK(f.inspector.canAdd(one, component.id));
        const auto added = f.apply(f.inspector.add(one, component.id, choice).edit);
        REQUIRE_MESSAGE(added.has_value(), errorOf(added));
        CHECK_FALSE(f.inspector.canAdd(one, component.id));
        checkRanges(f, one, f.inspector.sections(one), component.id);
        // Other fields come with other values of the enums.
        for (const w::PropertySection& section : f.inspector.sections(one)) {
            for (const w::Property& property : section.properties) {
                const auto* option = std::get_if<w::Option>(&property.value);
                for (std::size_t i = 0; option != nullptr && i < option->options.size(); ++i) {
                    w::Option next = *option;
                    next.selected = i;
                    CAPTURE(property.id);
                    CAPTURE(next.options[i]);
                    const auto done = f.edit(one, {.id = property.id, .value = next});
                    if (property.id == "RigidBody.shape" && next.options[i] == "Collider") {
                        CHECK_FALSE(done); // Choosing a collider does it.
                        continue;
                    }
                    REQUIRE_MESSAGE(done.has_value(), errorOf(done));
                    checkRanges(f, one, f.inspector.sections(one), component.id);
                }
            }
        }
        REQUIRE(f.edit(one, {.id = component.id}));
        CHECK(f.inspector.canAdd(one, component.id));
    }
    Fixture f;
    const auto scene = f.inspector.sections({});
    CHECK(scene.size() == 6);
    for (const w::PropertySection& section : scene) {
        CHECK_FALSE(section.removable);
        checkRanges(f, {}, scene, section.id);
    }
}

TEST_CASE("ED1: every name that the inspector shows has one in Chinese") {
    const auto check = [](std::string_view name) {
        CHECK_MESSAGE(ed::labelOf(name, ed::Language::Chinese) !=
                          ed::labelOf(name, ed::Language::English),
                      "apps/editor/labels.cpp needs a Chinese name for ", std::string(name));
    };
    const auto checkType = [&](const kagami::reflect::TypeInfo& type) {
        check(type.name);
        for (const auto& field : type.fields) {
            using Kind = kagami::reflect::FieldKind;
            if (field.kind == Kind::Padding ||
                field.hints.use == kagami::reflect::FieldUse::State) {
                continue;
            }
            check(field.name);
            for (std::size_t i = 0; field.enumInfo != nullptr && i < field.enumInfo->values.size();
                 ++i) {
                check(field.enumInfo->values[i].name);
            }
        }
    };
    for (std::uint32_t id = 0; id < rt::kComponentCount; ++id) {
        if (!rt::derivedComponent(id)) {
            checkType(*rt::kComponents.at(id).info);
        }
    }
    for (std::uint32_t id = 0; id < rt::kResourceCount; ++id) {
        if (!rt::derivedResource(id)) {
            checkType(*rt::kResources.at(id).info);
        }
    }
    CHECK(ed::labelOf("halfExtents", ed::Language::English) == "Half extents");
}

std::string bytesOf(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

/// The characters of UTF-8 `text` beyond ASCII.
std::u32string beyondAscii(std::string_view text) {
    std::u32string found;
    for (const char c : text) {
        const std::uint32_t byte = static_cast<unsigned char>(c);
        if (byte >= 0xC0U) { // The first byte: as many ones as the character has bytes.
            found += static_cast<char32_t>(byte & (0x7FU >> static_cast<unsigned>(std::countl_one(
                                                                static_cast<std::uint8_t>(byte)))));
        } else if (byte >= 0x80U) {
            found.back() = (found.back() << 6U) | (byte & 0x3FU);
        }
    }
    return found;
}

/// What the literals of a source file write beyond ASCII; its comments are left out.
std::u32string writtenBy(const std::filesystem::path& path) {
    std::u32string written;
    std::istringstream source(bytesOf(path));
    for (std::string line; std::getline(source, line);) {
        written += beyondAscii(std::string_view(line).substr(0, line.find("//")));
    }
    return written;
}

TEST_CASE("The font of the tools has every character that the editor writes") {
    // It is a part of Noto Sans SC, and draws nothing for what it does not have.
    kagami::render_2d::FontLibrary fonts;
    const std::string font = bytesOf(KAGAMI_EDITOR_FONT);
    const auto tool = fonts.addFont(std::as_bytes(std::span(font)));
    REQUIRE(tool.has_value());

    std::size_t checked = 0;
    for (const char* folder : {"apps/editor", "apps/common"}) {
        const auto root = std::filesystem::path(KAGAMI_SOURCE_ROOT) / folder;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
            if (!entry.is_regular_file()) {
                continue;
            }
            for (const char32_t character : writtenBy(entry.path())) {
                ++checked;
                // The light meter writes cd/m\u00B2 in the font of the numbers.
                CHECK_MESSAGE((character == U'\u00B2' || fonts.hasGlyph(*tool, character)),
                              entry.path().filename().string(), ": U+",
                              std::format("{:04X}", static_cast<std::uint32_t>(character)));
            }
        }
    }
    CHECK(checked > 1000);
}

TEST_CASE("ED1: several entities show where they differ, take a typed number, and move together") {
    Fixture f;
    const std::array both{f.create("one"), f.create("two")};
    REQUIRE(f.apply(f.inspector.add(both, "Transform").edit));
    REQUIRE(f.apply(f.inspector.add(std::span(both).first(1), "Light").edit));
    CHECK_FALSE(f.shows(both, "Light.kind")); // Only one has it.
    REQUIRE(f.set(std::span(both).last(1), "Transform.position", 1, 2.0));

    constexpr std::string_view kPosition = "Transform.position";
    const auto position = [&](std::size_t i) {
        return f.world.registry().get<rt::Transform>(both.at(i))->position;
    };
    const auto shown = f.find(both, kPosition);
    CHECK(shown.mixed == 0b010U);
    CHECK(shown.changed);
    CHECK(std::get<w::Numbers>(shown.value).values[1] == 2.0); // Of the last one.
    REQUIRE(f.edit(both,
                   {.id = std::string(kPosition), .value = shown.value, .part = 1, .moved = 0.5}));
    CHECK(position(0).y == 0.5);
    CHECK(position(1).y == 2.5);
    REQUIRE(f.set(both, kPosition, 0, 7.0));
    CHECK(position(0).x == 7.0);
    CHECK(position(0).y == 0.5); // Only the number that was typed.
    REQUIRE(f.set(both, kPosition, 1, 1.0));
    CHECK(f.find(both, kPosition).mixed == 0U);
    REQUIRE(f.edit(both, {.id = std::string(kPosition)}));
    CHECK(position(1) == kagami::Vec3d{});
    CHECK_FALSE(f.find(both, kPosition).changed);
    CHECK(f.find(both, "Name.value").mixed == 1U);
}

TEST_CASE("ED1: a rotation keeps the angles that were typed") {
    Fixture f;
    const std::array one{f.create("one")};
    REQUIRE(f.apply(f.inspector.add(one, "Transform").edit));
    const std::array typed{120.0, 30.0, -200.0}; // Others would be a shorter way to say it.
    for (std::size_t i = 0; i < typed.size(); ++i) {
        REQUIRE(f.set(one, "Transform.rotation", i, typed.at(i)));
    }
    const auto shown = std::get<w::Numbers>(f.find(one, "Transform.rotation").value).values;
    CHECK(std::ranges::equal(shown, typed));
}

TEST_CASE("ED1: names, sets of bits and colors go to the scene and back") {
    Fixture f;
    const std::array one{f.create("one")};
    const auto text = [&](std::string id, std::string value) {
        return f.edit(one, {.id = std::move(id), .value = std::move(value)});
    };
    REQUIRE(text("Name.value", "灯"));
    CHECK(rt::nameOf(f.world.registry(), one[0]) == "灯");
    CHECK_FALSE(text("Name.value", std::string(64, 'x')));
    REQUIRE(text("Name.value", ""));
    CHECK(f.world.registry().get<rt::Name>(one[0]) == nullptr);
    CHECK(f.shows(one, "Name.value"));

    REQUIRE(f.apply(f.inspector.add(one, "Transform").edit));
    REQUIRE(f.apply(f.inspector.add(one, "Character").edit));
    CHECK(std::get<std::string>(f.find(one, "Character.collidesWith").value) == "0-14");
    REQUIRE(text("Character.collidesWith", "1-3, 7"));
    CHECK(f.world.registry().get<rt::Character>(one[0])->collidesWith == 0b10001110U);
    CHECK_FALSE(text("Character.collidesWith", "15"));
    CHECK_FALSE(text("Character.collidesWith", "one"));

    REQUIRE(f.apply(f.inspector.add(one, "Light").edit));
    const w::Color red{1.0, 0.0, 0.0};
    REQUIRE(f.edit(one, {.id = "Light.color", .value = red}));
    CHECK(f.world.registry().get<rt::Light>(one[0])->color.x == doctest::Approx(0.6274F));
    const auto shown = std::get<w::Color>(f.find(one, "Light.color").value);
    for (std::size_t i = 0; i < red.size(); ++i) {
        CHECK(shown.at(i) == doctest::Approx(red.at(i)).epsilon(1e-5));
    }
}

TEST_CASE("ED1: fields name assets and entities by choice") {
    using rt::cooked::AssetType;
    Fixture f;
    const std::array one{f.create("one")};
    const Guid model{1, 2};
    f.inspector.setAssets({{.guid = model, .type = AssetType::Model, .name = "vase"},
                           {.guid = {1, 3}, .type = AssetType::Texture, .name = "wood"},
                           {.guid = {1, 4}, .type = AssetType::Script, .name = "door"}});
    const auto needed = ed::Inspector::neededBy("Model");
    REQUIRE(needed == "Model.asset");
    const auto choices = f.inspector.choices("Model.asset");
    REQUIRE(choices.size() == 2);
    CHECK(choices[1].title == "vase");
    REQUIRE(f.apply(f.inspector.add(one, "Model", choices[1].id).edit));
    CHECK(f.world.registry().get<rt::Model>(one[0])->asset == model);
    CHECK(std::get<w::Reference>(f.find(one, "Model.asset").value).name == "vase");
    REQUIRE(f.apply(f.inspector.choose(one, "Model.asset", choices[0].id).edit));
    CHECK(std::get<w::Reference>(f.find(one, "Model.asset").value).name == "None");

    REQUIRE(f.apply(f.inspector.add(one, "Script", f.inspector.choices("Script.name")[1].id).edit));
    CHECK(std::get<w::Reference>(f.find(one, "Script.name").value).name == "door");

    const auto other = f.create("other");
    REQUIRE(f.apply(f.inspector.add(one, "Transform").edit));
    REQUIRE(f.apply(f.inspector.add(one, "CameraRig").edit));
    const auto entities = f.inspector.choices("CameraRig.target");
    const auto found = std::ranges::find(entities, "other", &w::MenuItem::title);
    REQUIRE(found != entities.end());
    REQUIRE(f.apply(f.inspector.choose(one, "CameraRig.target", found->id).edit));
    CHECK(f.world.registry().get<rt::CameraRig>(one[0])->target == other);
}

TEST_CASE("ED1: the panel changes all that is selected, and adds, renames and removes") {
    namespace p = kagami::platform;
    kagami::test::ShellFixture f;
    f.settle();
    const auto edit = [&] {
        const auto actions = f.shell.takeActions();
        REQUIRE(actions.size() == 1);
        return std::get<ed::SceneEdit>(actions[0]);
    };
    const auto enter = [&](const char* text) {
        f.type(text);
        REQUIRE(f.key(p::KeyCode::Enter));
        f.settle();
    };
    f.shell.select({f.box, f.lamp});
    f.settle();
    CHECK(f.text("field-Transform.position-x-value") == w::kMixed);
    CHECK(f.text("field-Transform.position-y-value") == "0.000");
    CHECK_FALSE(f.shown("field-Light.intensity"));
    f.click("field-Transform.position-x");
    enter("2");
    CHECK(edit().edit.components.size() == 2);
    CHECK(f.text("field-Transform.position-x-value") == "2.000");

    f.shell.select({f.lamp});
    f.settle();
    REQUIRE(f.key(p::KeyCode::F2));
    f.settle();
    enter("Lamp"); // Over the old name.
    CHECK(edit().edit.components.size() == 1);
    CHECK(f.text("field-Name.value") == "Lamp");

    f.click("add");
    REQUIRE(f.shown("add-component-list"));
    f.type("spin");
    f.settle();
    REQUIRE(f.key(p::KeyCode::Enter));
    f.settle();
    CHECK(edit().edit.components.at(0).component == rt::kComponentId<rt::Spin>);
    REQUIRE(f.shown("field-Spin.radiansPerSecond"));
    f.click("field-Spin-remove");
    f.settle();
    CHECK(edit().edit.components.at(0).value.empty());
    CHECK_FALSE(f.shown("field-Spin.radiansPerSecond"));

    f.shell.setAssets(
        {{.guid = {1, 2}, .type = rt::cooked::AssetType::Model, .name = "garden vase"}});
    f.click("add");
    f.type("model");
    f.settle();
    REQUIRE(f.key(p::KeyCode::Enter)); // It needs one; the picker asks for it.
    f.settle();
    CHECK(f.shell.takeActions().empty());
    REQUIRE(f.shown("picker"));
    f.type("vase");
    f.settle();
    REQUIRE(f.key(p::KeyCode::Enter));
    f.settle();
    CHECK(edit().edit.components.at(0).component == rt::kComponentId<rt::Model>);

    f.shell.select({});
    f.settle();
    CHECK(f.text("selection") == "Scene");
    CHECK_FALSE(f.shown("add"));
    f.click("field-Fog.density");
    enter("3");
    CHECK(edit().edit.resources.size() == 1);
}

} // namespace
