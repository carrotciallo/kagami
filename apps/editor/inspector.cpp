// SPDX-License-Identifier: Apache-2.0
#include "inspector.hpp"

#include "component_rules.hpp"
#include "entity_edits.hpp"
#include "field_values.hpp"
#include "icons.hpp"
#include "parse_number.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <ranges>

namespace kagami::editor {
namespace {

namespace icons = widgets::icons;
using reflect::FieldInfo;
using reflect::FieldKind;
using reflect::FieldUse;
using runtime::Entity;
using widgets::Numbers;
using widgets::Property;
using widgets::PropertyEdit;
using widgets::PropertySection;
using widgets::PropertyValue;

constexpr std::string_view kNone = "none";
constexpr std::string_view kName = "Name";

[[nodiscard]] std::vector<std::byte> defaultOf(const reflect::TypeOps& type) {
    std::vector<std::byte> bytes(type.info->size);
    type.construct(bytes.data());
    return bytes;
}

[[nodiscard]] bool names(std::string_view kinds, runtime::cooked::AssetType type) {
    for (const auto& kind : runtime::cooked::reflection::kAssetTypeEnum.values) {
        if (kind.value == std::to_underlying(type)) {
            return std::ranges::any_of(kinds | std::views::split('|'), [&](const auto& one) {
                return std::string_view(one.begin(), one.end()) == kind.name;
            });
        }
    }
    return false;
}

} // namespace

Inspector::Target Inspector::target(std::string_view property) {
    std::vector<std::string_view> parts;
    for (const auto part : property | std::views::split('.')) {
        parts.emplace_back(part.begin(), part.end());
    }
    Target out;
    const auto find = [&](const auto& types) {
        for (std::uint32_t id = 0; id < types.size(); ++id) {
            if (types[id].info->name == parts.front()) {
                out.type = id;
                out.ops = &types[id];
            }
        }
        return out.ops != nullptr;
    };
    out.resource = !find(runtime::kComponents);
    const bool known = !out.resource || find(runtime::kResources);
    KAGAMI_ASSERT(known, "a property belongs to a struct of the schema");
    if (parts.size() > 1) {
        for (const FieldInfo& field : out.ops->info->fields) {
            if (field.name == parts[1]) {
                out.field = &field;
            }
        }
        KAGAMI_ASSERT(out.field != nullptr, "a property is a field of its struct");
    }
    if (parts.size() > 2) {
        out.element = app::parseNumber<std::uint32_t>(parts[2]).value_or(0);
    }
    return out;
}

void Inspector::expect(const runtime::EditScene& edit) {
    for (const runtime::ComponentEdit& component : edit.components) {
        components_[{component.entity.packed(), component.component}] = component.value;
    }
    for (const runtime::ResourceEdit& resource : edit.resources) {
        resources_[resource.resource] = resource.value;
    }
}

void Inspector::forget() {
    components_.clear();
    resources_.clear();
}

std::optional<Inspector::Bytes> Inspector::component(Entity entity, std::uint32_t id) const {
    if (const auto known = components_.find({entity.packed(), id}); known != components_.end()) {
        return known->second.empty() ? std::nullopt : std::optional(known->second);
    }
    const auto* stored = static_cast<const std::byte*>(scene_->component(entity, id));
    if (stored == nullptr) {
        return std::nullopt;
    }
    const std::span bytes(stored, runtime::kComponents[id].info->size);
    return Bytes(bytes.begin(), bytes.end());
}

Inspector::Bytes Inspector::resource(std::uint32_t id) const {
    if (const auto known = resources_.find(id); known != resources_.end()) {
        return known->second;
    }
    const auto* stored = static_cast<const std::byte*>(scene_->resource(id));
    const std::span bytes(stored, runtime::kResources[id].info->size);
    return {bytes.begin(), bytes.end()};
}

std::vector<PropertySection> Inspector::sections(Entities entities) const {
    std::vector<PropertySection> out;
    if (entities.empty()) {
        for (std::uint32_t id = 0; id < runtime::kResourceCount; ++id) {
            if (!runtime::derivedResource(id)) {
                out.push_back(section(runtime::kResources[id], std::array{resource(id)}));
            }
        }
        return out;
    }
    for (std::uint32_t id = 0; id < runtime::kComponentCount; ++id) {
        if (runtime::derivedComponent(id)) {
            continue;
        }
        const reflect::TypeOps& type = runtime::kComponents[id];
        const bool name = type.info->name == kName;
        std::vector<Bytes> values;
        for (const Entity entity : entities) {
            auto bytes = component(entity, id);
            if (!bytes && name) { // Every entity can get one.
                bytes = defaultOf(type);
            }
            if (!bytes) {
                break;
            }
            values.push_back(std::move(*bytes));
        }
        if (values.size() == entities.size()) {
            out.push_back(section(type, values));
            out.back().removable = !name;
            if (name) {
                out.back().title.clear();
            }
        }
    }
    return out;
}

PropertySection Inspector::section(const reflect::TypeOps& type,
                                   std::span<const Bytes> values) const {
    PropertySection out{.id = std::string(type.info->name),
                        .title = labelOf(type.info->name, language_)};
    for (const FieldInfo& field : type.info->fields) {
        if (field.hints.use == FieldUse::State || !matters(*type.info, field, values.back())) {
            continue;
        }
        for (std::uint32_t element = 0; element < std::max(field.count, 1U); ++element) {
            if (auto shown = property(type, field, element, values)) {
                out.properties.push_back(std::move(*shown));
            }
        }
    }
    return out;
}

std::optional<Property> Inspector::property(const reflect::TypeOps& type, const FieldInfo& field,
                                            std::uint32_t element,
                                            std::span<const Bytes> values) const {
    const auto at = [&](const Bytes& bytes) {
        return elementOf(field, element, std::span<const std::byte>(bytes));
    };
    const auto last = at(values.back());
    auto value = valueOf(field, last);
    if (!value) {
        return std::nullopt;
    }
    const Bytes standard = defaultOf(type);
    Property out{.id = std::format("{}.{}", type.info->name, field.name),
                 .label = labelOf(field.name, language_)};
    if (field.count != 0) {
        out.id += std::format(".{}", element);
        out.label += std::format(" {}", element + 1);
    }
    const Shape shape = shapeOf(field.kind);
    const auto* shown = std::get_if<Numbers>(&*value);
    if (shown != nullptr && shown->values.size() > 1) {
        const std::string_view unit =
            field.kind == FieldKind::Quat || field.hints.use == FieldUse::Radians
                ? std::string_view("°")
                : field.hints.unit;
        out.label += unit.empty() ? "" : std::format(" {}", unit);
    }
    const bool named = type.info->name == kName; // Its default is no name; nobody wants that back.
    for (const Bytes& bytes : values) {
        const auto other = at(bytes);
        out.changed = out.changed || (!named && !std::ranges::equal(other, at(standard)));
        if (std::ranges::equal(other, last)) {
            continue;
        }
        if (field.kind == FieldKind::Quat) {
            out.mixed |= 0b111U;
        } else if (shown != nullptr) {
            for (std::size_t i = 0; i < shape.count; ++i) {
                const bool same =
                    loadNumber(shape.scalar, other, i) == loadNumber(shape.scalar, last, i);
                out.mixed |= same ? 0U : 1U << i;
            }
        } else {
            out.mixed = 1;
        }
    }
    out.value = std::move(*value);
    return out;
}

std::optional<PropertyValue> Inspector::valueOf(const FieldInfo& field,
                                                std::span<const std::byte> bytes) const {
    const FieldUse use = field.hints.use;
    if (field.kind == FieldKind::Quat || (shapeOf(field.kind).count != 0 && !isColor(use) &&
                                          use != FieldUse::Flag && use != FieldUse::Bits)) {
        return numbers(field, bytes);
    }
    if (use == FieldUse::Flag) {
        return load<std::uint32_t>(bytes) != 0;
    }
    if (use == FieldUse::Bits) {
        return bitsText(load<std::uint32_t>(bytes));
    }
    if (isColor(use)) {
        return toPicker(use, load<Vec3>(bytes));
    }
    if (field.kind == FieldKind::Enum) {
        widgets::Option option{.selected = load<std::uint32_t>(bytes)};
        for (const reflect::EnumValue& value : field.enumInfo->values) {
            option.options.push_back(labelOf(value.name, language_));
        }
        return option;
    }
    if (field.kind == FieldKind::Guid) {
        const auto asset = load<Guid>(bytes);
        return widgets::Reference{.name = nameOf(asset),
                                  .icon = asset.isNull() ? render_2d::UiIcon{} : icons::kModel};
    }
    if (field.kind == FieldKind::Entity) {
        const auto entity = load<Entity>(bytes);
        const bool there = scene_->alive(entity);
        return widgets::Reference{.name = there ? labelOf(*scene_, entity) : nameOf(Guid{}),
                                  .icon = there ? iconOf(*scene_, entity) : render_2d::UiIcon{}};
    }
    if (field.kind == FieldKind::String64) {
        const auto stored = load<std::array<char, 64>>(bytes);
        std::string text(runtime::textOf(stored));
        if (field.hints.asset.empty()) {
            return text;
        }
        const auto asset = parseGuid(text);
        return widgets::Reference{.name = asset || text.empty() ? nameOf(asset.value_or(Guid{}))
                                                                : text};
    }
    return std::nullopt; // Only the simulation has such fields.
}

std::string Inspector::nameOf(const Guid& asset) const {
    if (asset.isNull()) {
        return language_ == Language::Chinese ? "无" : "None";
    }
    const auto known = std::ranges::find(assets_, asset, &AssetName::guid);
    return known != assets_.end() ? known->name : toString(asset);
}

Vec3d Inspector::degreesOf(const Quat& rotation) const {
    if (degrees_) {
        const Quat last = fromDegrees(*degrees_);
        const float along = (last.x * rotation.x) + (last.y * rotation.y) + (last.z * rotation.z) +
                            (last.w * rotation.w);
        if (constexpr float kSame = 1.0F - 1e-6F; std::abs(along) > kSame) {
            return *degrees_;
        }
    }
    return toDegrees(rotation);
}

Numbers Inspector::numbers(const FieldInfo& field, std::span<const std::byte> bytes) const {
    if (field.kind == FieldKind::Quat) {
        const Vec3d turned = degreesOf(load<Quat>(bytes));
        return {.values = {turned.x, turned.y, turned.z}, .step = 0.5, .decimals = 1};
    }
    return numbersOf(field, bytes);
}

void Inspector::writeNumber(const FieldInfo& field, std::span<std::byte> bytes,
                            const Numbers& typed, const PropertyEdit& change) {
    const Numbers now = numbers(field, bytes);
    const std::size_t part = change.part;
    double next = typed.values[part];
    if (change.moved) {
        next = now.values[part] + *change.moved;
        if (!now.adaptive) {
            const double unit = std::pow(10.0, now.decimals);
            next = std::round(next * unit) / unit;
        }
    }
    next = std::clamp(next, now.least, now.most);
    if (field.kind == FieldKind::Quat) {
        Vec3d degrees{now.values[0], now.values[1], now.values[2]};
        *std::array{&degrees.x, &degrees.y, &degrees.z}.at(part) = next;
        degrees_ = degrees;
        store(bytes, fromDegrees(degrees));
        return;
    }
    storeNumber(shapeOf(field.kind).scalar, bytes, part,
                field.hints.use == FieldUse::Radians ? next / kDegrees : next);
}

Result<void> Inspector::write(const FieldInfo& field, std::span<std::byte> bytes,
                              const PropertyValue& value, const PropertyEdit& change) {
    const auto wrong = [&](std::string_view english, std::string_view chinese) {
        return makeError(ErrorCode::InvalidArgument,
                         std::string(language_ == Language::Chinese ? chinese : english));
    };
    if (const auto* typed = std::get_if<Numbers>(&value)) {
        writeNumber(field, bytes, *typed, change);
    } else if (const auto* on = std::get_if<bool>(&value)) {
        store(bytes, *on ? 1U : 0U);
    } else if (const auto* option = std::get_if<widgets::Option>(&value)) {
        store(bytes, static_cast<std::uint32_t>(option->selected));
    } else if (const auto* color = std::get_if<widgets::Color>(&value)) {
        store(bytes, fromPicker(field.hints.use, *color));
    } else if (const auto* text = std::get_if<std::string>(&value)) {
        if (field.hints.use == FieldUse::Bits) {
            const auto bits = parseBits(*text, static_cast<std::uint32_t>(field.hints.most));
            if (!bits) {
                return wrong(std::format("Write a list like 0-3, 7, up to {}", field.hints.most),
                             std::format("请写成 0-3, 7 这样的列表，最大 {}", field.hints.most));
            }
            store(bytes, *bits);
        } else if (!storeText(bytes, *text)) {
            return wrong("The text is too long: at most 63 bytes", "文字太长：最多 63 字节");
        }
    }
    return {};
}

std::string Inspector::titleOf(Entities entities, std::string_view what) const {
    std::string where = language_ == Language::Chinese ? "场景" : "Scene";
    if (!entities.empty()) {
        where = labelOf(*scene_, entities.back());
        if (entities.size() > 1) {
            where += std::format(" +{}", entities.size() - 1);
        }
    }
    return std::format("{} ({})", what, where);
}

Result<SceneEdit>
Inspector::change(Entities entities, const Target& target,
                  const std::function<Result<void>(std::span<std::byte>)>& set) const {
    SceneEdit out{.info = {.name = titleOf(entities, labelOf(target.field->name, language_))},
                  .edit = {}};
    const std::size_t size = reflect::elementSize(*target.field);
    if (target.resource) {
        Bytes bytes = resource(target.type);
        if (auto done = set(std::span(bytes).subspan(target.offset(), size)); !done) {
            return std::unexpected(done.error());
        }
        settleResource(target.type, bytes, target.field->name);
        out.edit.resources.push_back({.resource = target.type, .value = std::move(bytes)});
        return out;
    }
    for (const Entity entity : entities) {
        Bytes bytes = component(entity, target.type).value_or(defaultOf(*target.ops));
        if (auto done = set(std::span(bytes).subspan(target.offset(), size)); !done) {
            return std::unexpected(done.error());
        }
        settleComponent(target.type, bytes, target.field->name);
        if (target.type == runtime::kComponentId<runtime::Name> && bytes.front() == std::byte{}) {
            bytes.clear(); // An empty name is none.
        }
        out.edit.components.push_back(
            {.entity = entity, .component = target.type, .value = std::move(bytes)});
    }
    return out;
}

Result<SceneEdit> Inspector::edit(Entities entities, const PropertyEdit& change) {
    const Target what = target(change.id);
    if (what.field == nullptr) {
        const std::string name = (language_ == Language::Chinese ? "移除" : "Remove ") +
                                 labelOf(what.ops->info->name, language_);
        SceneEdit out{.info = {.name = titleOf(entities, name)}, .edit = {}};
        for (const Entity entity : entities) {
            out.edit.components.push_back({.entity = entity, .component = what.type, .value = {}});
        }
        return out;
    }
    if (!change.value) {
        const Bytes standard = defaultOf(*what.ops);
        return this->change(entities, what, [&](std::span<std::byte> bytes) -> Result<void> {
            std::ranges::copy(std::span(standard).subspan(what.offset(), bytes.size()),
                              bytes.begin());
            return {};
        });
    }
    const PropertyValue& value = *change.value;
    return this->change(entities, what, [&](std::span<std::byte> bytes) {
        return write(*what.field, bytes, value, change);
    });
}

std::vector<widgets::MenuItem> Inspector::choices(std::string_view property) const {
    const FieldInfo& field = *target(property).field;
    std::vector<widgets::MenuItem> out{{.id = std::string(kNone), .title = nameOf(Guid{})}};
    if (field.kind == FieldKind::Entity) {
        for (const Entity entity : scene_->entities()) {
            out.push_back({.id = std::to_string(entity.packed()),
                           .title = labelOf(*scene_, entity),
                           .icon = iconOf(*scene_, entity)});
        }
        return out;
    }
    for (const AssetName& asset : assets_) {
        if (names(field.hints.asset, asset.type)) {
            out.push_back({.id = toString(asset.guid), .title = asset.name});
        }
    }
    std::ranges::sort(out | std::views::drop(1), {}, &widgets::MenuItem::title);
    return out;
}

SceneEdit Inspector::choose(Entities entities, std::string_view property, std::string_view choice) {
    const Target what = target(property);
    const auto set = [&](std::span<std::byte> bytes) -> Result<void> {
        if (what.field->kind == FieldKind::Entity) {
            const auto packed = app::parseNumber<std::uint64_t>(choice);
            store(bytes, packed ? runtime::entityFromPacked(*packed) : Entity{});
        } else if (what.field->kind == FieldKind::Guid) {
            store(bytes, parseGuid(choice).value_or(Guid{}));
        } else {
            (void)storeText(bytes, choice == kNone ? "" : choice); // A GUID has 36 bytes.
        }
        return {};
    };
    return *change(entities, what, set); // set() does not fail.
}

std::vector<widgets::MenuItem> Inspector::components() const {
    std::vector<widgets::MenuItem> out;
    for (std::uint32_t id = 0; id < runtime::kComponentCount; ++id) {
        const std::string_view name = runtime::kComponents[id].info->name;
        if (!runtime::derivedComponent(id) && name != kName) {
            const auto other =
                language_ == Language::Chinese ? Language::English : Language::Chinese;
            out.push_back({.id = std::string(name),
                           .title = labelOf(name, language_),
                           .also = labelOf(name, other)});
        }
    }
    return out;
}

bool Inspector::canAdd(Entities entities, std::string_view component) const {
    const std::uint32_t id = target(component).type;
    return std::ranges::any_of(
        entities, [&](Entity entity) { return !this->component(entity, id).has_value(); });
}

std::optional<std::string> Inspector::neededBy(std::string_view component) {
    constexpr std::array<std::string_view, 5> kNeeding{"Model", "Script", "Flurry",
                                                       "AnimationGraph", "Sequence"};
    if (!std::ranges::contains(kNeeding, component)) {
        return std::nullopt;
    }
    const auto& fields = target(component).ops->info->fields;
    const auto named = std::ranges::find_if(
        fields, [](const FieldInfo& field) { return !field.hints.asset.empty(); });
    return std::format("{}.{}", component, named->name);
}

SceneEdit Inspector::add(Entities entities, std::string_view component,
                         std::string_view choice) const {
    const std::string name =
        (language_ == Language::Chinese ? "添加" : "Add ") + labelOf(component, language_);
    return {.info = {.name = titleOf(entities, name)},
            .edit = addComponent(*scene_, entities, target(component).type,
                                 parseGuid(choice).value_or(Guid{}))};
}

} // namespace kagami::editor
