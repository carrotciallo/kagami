// SPDX-License-Identifier: Apache-2.0
#pragma once

// The fields of what is selected as properties, made from the reflection of the schema, and the
// edits that a change of them means. The panel is in shell_inspector.cpp.

#include "labels.hpp"
#include "menu.hpp"
#include "properties.hpp"
#include "scene_document.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/math.hpp>
#include <kagami/core/reflection.hpp>
#include <kagami/runtime/cooked.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/world.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::editor {

struct SceneEdit {
    EditInfo info;
    runtime::EditScene edit;
};

/// An asset that a field can name.
struct AssetName {
    Guid guid;
    runtime::cooked::AssetType type{};
    std::string name;
};

/// Works on entities or, without any, on the resources of the scene. The ids of its properties are
/// "Light.intensity", or "ScriptState.values.3" for one of an array; a section is "Light".
class Inspector {
public:
    using Entities = std::span<const runtime::Entity>;

    Inspector(const runtime::Registry& scene, Language language)
        : scene_(&scene), language_(language) {}

    void setScene(const runtime::Registry& scene) {
        scene_ = &scene;
        forget();
    }
    void setAssets(std::vector<AssetName> assets) { assets_ = std::move(assets); }
    /// Of an asset; its GUID if there is none with it.
    [[nodiscard]] std::string nameOf(const Guid& asset) const;
    /// An edit that the world has not taken yet; it counts as done.
    void expect(const runtime::EditScene& edit);
    /// The world has taken them.
    void forget();

    /// What all of the entities have. The values are those of the last one.
    [[nodiscard]] std::vector<widgets::PropertySection> sections(Entities entities) const;
    /// Fails if the text of a field cannot be read. Not for a Reference that was clicked.
    [[nodiscard]] Result<SceneEdit> edit(Entities entities, const widgets::PropertyEdit& change);

    /// What a Reference can name; "none" is one of them.
    [[nodiscard]] std::vector<widgets::MenuItem> choices(std::string_view property) const;
    /// Makes the property name one of its choices.
    [[nodiscard]] SceneEdit choose(Entities entities, std::string_view property,
                                   std::string_view choice);

    /// The components for a new one, by their names in the schema.
    [[nodiscard]] std::vector<widgets::MenuItem> components() const;
    /// Whether one of the entities lacks it.
    [[nodiscard]] bool canAdd(Entities entities, std::string_view component) const;
    /// The property to choose first, as the component does nothing without it.
    [[nodiscard]] static std::optional<std::string> neededBy(std::string_view component);
    /// `choice` is one for neededBy().
    [[nodiscard]] SceneEdit add(Entities entities, std::string_view component,
                                std::string_view choice = {}) const;

private:
    using Bytes = std::vector<std::byte>;
    using Key = std::pair<std::uint64_t, std::uint32_t>; ///< Entity and component.
    /// What the id of a property or a section names.
    struct Target {
        bool resource = false;
        std::uint32_t type = 0;
        const reflect::TypeOps* ops = nullptr;
        const reflect::FieldInfo* field = nullptr; ///< None: the section.
        std::uint32_t element = 0;                 ///< Of an array.
        [[nodiscard]] std::size_t offset() const {
            return field->offset + (std::size_t{element} * reflect::elementSize(*field));
        }
    };
    [[nodiscard]] static Target target(std::string_view property);
    /// None if the entity has no such component.
    [[nodiscard]] std::optional<Bytes> component(runtime::Entity entity, std::uint32_t id) const;
    [[nodiscard]] Bytes resource(std::uint32_t id) const;

    [[nodiscard]] widgets::PropertySection section(const reflect::TypeOps& type,
                                                   std::span<const Bytes> values) const;
    [[nodiscard]] std::optional<widgets::Property> property(const reflect::TypeOps& type,
                                                            const reflect::FieldInfo& field,
                                                            std::uint32_t element,
                                                            std::span<const Bytes> values) const;
    [[nodiscard]] std::optional<widgets::PropertyValue>
    valueOf(const reflect::FieldInfo& field, std::span<const std::byte> bytes) const;
    [[nodiscard]] widgets::Numbers numbers(const reflect::FieldInfo& field,
                                           std::span<const std::byte> bytes) const;
    /// Degrees about X, Y and Z. A rotation has many; those that the user set last win.
    [[nodiscard]] Vec3d degreesOf(const Quat& rotation) const;

    /// Puts the changed value into the bytes of a field.
    [[nodiscard]] Result<void> write(const reflect::FieldInfo& field, std::span<std::byte> bytes,
                                     const widgets::PropertyValue& value,
                                     const widgets::PropertyEdit& change);
    void writeNumber(const reflect::FieldInfo& field, std::span<std::byte> bytes,
                     const widgets::Numbers& typed, const widgets::PropertyEdit& change);
    /// Changes the field in each of the entities, or in the resource.
    [[nodiscard]] Result<SceneEdit>
    change(Entities entities, const Target& target,
           const std::function<Result<void>(std::span<std::byte>)>& set) const;
    [[nodiscard]] std::string titleOf(Entities entities, std::string_view what) const;

    const runtime::Registry* scene_;
    Language language_;
    std::vector<AssetName> assets_;
    std::map<Key, Bytes> components_; ///< Of expect(); empty for one that goes.
    std::map<std::uint32_t, Bytes> resources_;
    std::optional<Vec3d> degrees_; ///< The last ones that the user set.
};

} // namespace kagami::editor
