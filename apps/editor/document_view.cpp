// SPDX-License-Identifier: Apache-2.0
#include "document_view.hpp"

#include "assets_panel.hpp"
#include "field_values.hpp"
#include "json_text.hpp"
#include "parse_number.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <format>
#include <memory>
#include <optional>
#include <ranges>
#include <utility>

namespace kagami::editor {
namespace {

using Kind = DocType::Kind;
using widgets::Numbers;
using widgets::Property;
using widgets::PropertySection;

/// Whether it has rows of its own, and is no row of the property grid.
[[nodiscard]] bool isPart(const DocType& type) {
    return type.kind == Kind::Object || type.kind == Kind::List || type.kind == Kind::Map;
}

/// Whether an object has lists or maps, so that it needs a row to have them under it.
[[nodiscard]] bool hasLists(const DocType& object) {
    return std::ranges::any_of(object.fields, [](const DocField& field) {
        return field.type->kind == Kind::List || field.type->kind == Kind::Map;
    });
}

/// Of the objects that hold more of their own kind, as the nodes of a user interface.
[[nodiscard]] bool isOwn(const DocType& object, const DocField& field) {
    return field.type->kind == Kind::List && field.type->element == &object;
}

[[nodiscard]] double numberIn(std::string_view json) {
    return app::parseNumber<double>(json).value_or(0.0);
}

/// Short, and close enough for the floats that the engine reads.
[[nodiscard]] std::string numberText(double value) {
    return std::format("{:.9g}", value == 0.0 ? 0.0 : value); // Not "-0".
}

[[nodiscard]] double factorOf(const DocType& type) {
    return type.unit == "rad" ? kDegrees : 1.0;
}

[[nodiscard]] std::string listText(std::span<const double> values) {
    std::string out = "[";
    for (const double value : values) {
        out += out.size() == 1 ? "" : ", ";
        out += numberText(value);
    }
    return out + "]";
}

/// The elements of a list of numbers.
[[nodiscard]] std::vector<double> numbersIn(std::string_view json) {
    std::vector<double> out;
    for (const std::string& index : namesIn(json)) {
        out.push_back(numberIn(jsonAt(json, "/" + index).value_or("0")));
    }
    return out;
}

[[nodiscard]] Numbers numbersOf(const DocType& type, std::string_view json) {
    const double factor = factorOf(type);
    Numbers out{.least = type.least * factor, .most = type.most * factor};
    out.values = type.kind == Kind::Number ? std::vector{numberIn(json)} : numbersIn(json);
    if (type.kind == Kind::Rotation) {
        out.values.resize(4);
        const auto part = [&](std::size_t i) { return static_cast<float>(out.values[i]); };
        const Vec3d turned = toDegrees(Quat{part(0), part(1), part(2), part(3)});
        out.values = {turned.x, turned.y, turned.z};
    } else {
        out.values.resize(type.count);
        for (double& value : out.values) {
            value *= factor;
        }
    }
    constexpr double kNarrow = 20.0;
    if (type.whole) {
        out.step = 0.05;
        out.decimals = 0;
    } else if (type.unit == "rad" || type.kind == Kind::Rotation) {
        out.step = 0.25;
        out.decimals = 2;
    } else if (type.unit == "s") {
        out.step = 0.01;
    } else if (const double span = out.most - out.least; span <= kNarrow) {
        out.step = span / 300.0;
    } else if (out.least >= 0.0 && type.count == 1) {
        out.step = 0.005;
        out.relative = true;
        out.adaptive = true;
    }
    if (type.count == 1 && type.kind == Kind::Number) {
        out.unit = type.unit == "rad" ? "°" : std::string(type.unit);
    }
    if (type.unit == "nit") {
        out.labels = widgets::VectorField::Labels::Color;
    } else if (type.count == 4 || (type.count == 2 && type.unit.empty())) {
        out.labels = widgets::VectorField::Labels::None; // Edges and ranges have no axes.
    }
    return out;
}

[[nodiscard]] widgets::Color colorIn(const DocType& type, std::string_view json) {
    if (type.kind == Kind::HexColor) {
        const std::string text = fromJsonString(json).value_or("");
        return widgets::fromHex(std::string_view(text).substr(0, 7)).value_or(widgets::Color{});
    }
    widgets::Color out{};
    std::ranges::copy(numbersIn(json) | std::views::take(out.size()), out.begin());
    return out;
}

/// None if the color has none.
[[nodiscard]] std::optional<double> opacityIn(const DocType& type, std::string_view json) {
    if (type.kind == Kind::HexColor) {
        const std::string text = fromJsonString(json).value_or("");
        const std::string alpha = text.size() == 9 ? text.substr(7) : "FF";
        std::uint32_t byte = 0;
        const auto read = std::from_chars(alpha.data(), std::to_address(alpha.end()), byte, 16);
        KAGAMI_ASSERT(read.ec != std::errc::result_out_of_range, "two digits fit");
        return byte / 255.0;
    }
    const auto numbers = numbersIn(json);
    return type.count == 4 && numbers.size() == 4 ? std::optional(numbers[3]) : std::nullopt;
}

[[nodiscard]] std::string colorText(const DocType& type, const widgets::Color& color,
                                    std::optional<double> opacity) {
    if (type.kind == Kind::HexColor) {
        const double alpha = opacity.value_or(1.0);
        return toJsonString(widgets::toHex(color) +
                            (alpha < 1.0 ? std::format("{:02X}", std::lround(alpha * 255.0)) : ""));
    }
    std::vector<double> parts(color.begin(), color.end());
    if (opacity) {
        parts.push_back(*opacity);
    }
    for (double& part : parts) {
        part = std::round(part * 1e5) / 1e5; // A picker has no finer steps.
    }
    return listText(parts);
}

} // namespace

std::string DocumentView::assetName(std::string_view guid) const {
    const auto id = parseGuid(guid);
    const auto found = id ? std::ranges::find(sources_, *id, &SourceAsset::guid) : sources_.end();
    return found == sources_.end() ? std::string(guid) : found->relativePath;
}

std::string DocumentView::labelOf(std::string_view place) const {
    if (place.ends_with(kOpacity) && typeAt(*root_, place) == nullptr) {
        return say(language_, "Opacity", "不透明度");
    }
    const DocField* field = fieldAt(*root_, place);
    if (field == nullptr) {
        return json_place::nameOf(place);
    }
    return language_ == Language::Chinese && !field->chinese.empty()
               ? std::string(field->chinese)
               : editor::labelOf(field->key, language_);
}

std::string DocumentView::titleOf(const DocType& type, std::string_view json,
                                  std::string_view name) const {
    if (type.kind != Kind::Object) {
        return std::string(name);
    }
    const auto textOf = [&](std::string_view key) {
        return fromJsonString(jsonAt(json, json_place::within("", key)).value_or("0")).value_or("");
    };
    std::string title;
    for (const std::string_view key :
         {"name", "id", "entity", "camera", "from", "node", "sound", "state", "clip"}) {
        title = key == "sound" ? assetName(textOf(key)) : textOf(key);
        if (!title.empty()) {
            break;
        }
    }
    if (const std::string to = textOf("to"); !to.empty()) {
        title += " → " + to;
    }
    if (const auto time = jsonAt(json, "/time")) {
        title = std::format("{:.2f} s  {}", numberIn(*time), title);
    }
    if (const std::string kind = textOf("kind"); !textOf("id").empty() && !kind.empty()) {
        title += "  " + editor::labelOf(kind, language_);
    }
    return title.empty() ? std::string(name) : title;
}

// NOLINTNEXTLINE(misc-no-recursion): the depth of the document
void DocumentView::addElements(std::vector<DocumentRow>& rows, const DocType& list,
                               std::string_view json, const std::string& place,
                               std::uint8_t level) const {
    const DocType& element = *list.element;
    if (!isPart(element)) {
        return; // They are properties of the list.
    }
    const auto below = static_cast<std::uint8_t>(level + 1);
    for (const std::string& name : namesIn(json)) {
        const std::string value = jsonAt(json, json_place::within("", name)).value_or("{}");
        const std::string at = json_place::within(place, name);
        rows.push_back({.place = at,
                        .title = list.kind == Kind::Map ? name : titleOf(element, value, name),
                        .level = level});
        if (element.kind == Kind::Object) {
            addObject(rows, element, value, at, below);
        } else {
            addElements(rows, element, value, at, below);
        }
    }
}

// NOLINTNEXTLINE(misc-no-recursion): the depth of the document
void DocumentView::addObject(std::vector<DocumentRow>& rows, const DocType& type,
                             std::string_view json, const std::string& place,
                             std::uint8_t level) const {
    const auto below = static_cast<std::uint8_t>(level + 1);
    for (const DocField& field : type.fields) {
        const bool list = field.type->kind == Kind::List || field.type->kind == Kind::Map;
        if (!applies(field, json) ||
            (!list && (field.type->kind != Kind::Object || !hasLists(*field.type)))) {
            continue;
        }
        const std::string at = json_place::within(place, field.key);
        const std::string value = jsonAt(json, json_place::within("", field.key)).value_or("{}");
        if (isOwn(type, field)) {
            addElements(rows, *field.type, value, at, level);
            continue;
        }
        const std::size_t count = list ? namesIn(value).size() : 0;
        rows.push_back({.place = at,
                        .title = labelOf(at) + (count != 0 ? std::format(" ({})", count) : ""),
                        .level = level});
        if (list) {
            addElements(rows, *field.type, value, at, below);
        } else {
            addObject(rows, *field.type, value, at, below);
        }
    }
}

std::vector<DocumentRow> DocumentView::rows(std::string title) const {
    std::vector<DocumentRow> out{{.title = std::move(title)}};
    addObject(out, *root_, *text_, "", 1);
    return out;
}

std::vector<std::string> DocumentView::optionsOf(const DocType& type,
                                                 const std::string& now) const {
    if (type.kind == Kind::Choice) {
        return {type.options.begin(), type.options.end()};
    }
    std::vector<std::string> names = namesFor(type.names, *text_);
    if (!std::ranges::contains(names, now)) {
        names.insert(names.begin(), now); // It names nothing, which the problem says.
    }
    return names;
}

widgets::PropertyValue DocumentView::valueOf(const DocType& type, std::string_view json) const {
    switch (type.kind) {
    case Kind::Toggle:
        return json == "true";
    case Kind::Text:
        return fromJsonString(json).value_or("");
    case Kind::Choice:
    case Kind::Name: {
        const std::string now = fromJsonString(json).value_or("");
        widgets::Option out{.options = optionsOf(type, now)};
        out.selected = static_cast<std::size_t>(
            std::ranges::distance(out.options.begin(), std::ranges::find(out.options, now)));
        out.selected = out.selected == out.options.size() ? 0 : out.selected;
        for (std::string& option : out.options) {
            if (option.empty()) {
                option = "-";
            } else if (type.kind == Kind::Choice) {
                option = editor::labelOf(option, language_);
            }
        }
        return out;
    }
    case Kind::Color:
    case Kind::HexColor:
        return colorIn(type, json);
    case Kind::Asset: {
        const std::string guid = fromJsonString(json).value_or("");
        const std::string_view first = type.assets.substr(0, type.assets.find(' '));
        return widgets::Reference{.name =
                                      guid.empty() ? say(language_, "None", "无") : assetName(guid),
                                  .icon = iconOfKind(first)};
    }
    case Kind::Number:
    case Kind::Vector:
    case Kind::Rotation:
        return numbersOf(type, json);
    case Kind::Object:
    case Kind::List:
    case Kind::Map:
        return false; // Not there; the toggle makes it.
    }
    std::unreachable();
}

void DocumentView::addProperty(std::vector<Property>& out, const DocType& type, const Named& named,
                               const std::optional<std::string>& json) const {
    if (!json && (named.initial == "null" || isPart(type))) {
        out.push_back({.id = named.place, .label = named.label, .value = false});
        return;
    }
    const std::string value =
        json.value_or(named.initial.empty() ? freshValue(type) : std::string(named.initial));
    out.push_back({.id = named.place,
                   .label = named.label,
                   .value = valueOf(type, value),
                   .changed = json && (named.element || !named.initial.empty()),
                   .enabled = named.enabled});
    if (type.kind != Kind::Color && type.kind != Kind::HexColor) {
        return;
    }
    if (const auto opacity = opacityIn(type, value)) {
        out.push_back({.id = named.place + std::string(kOpacity),
                       .label = labelOf(kOpacity),
                       .value = Numbers{.values = {*opacity}, .least = 0.0, .most = 1.0},
                       .enabled = named.enabled});
    }
}

// NOLINTNEXTLINE(misc-no-recursion): the depth of the types
void DocumentView::addFields(std::vector<PropertySection>& sections, const DocType& type,
                             std::string_view json, const std::string& place) const {
    const std::size_t own = sections.size() - 1;
    for (const DocField& field : type.fields) {
        const std::string at = json_place::within(place, field.key);
        const auto value = jsonAt(json, json_place::within("", field.key));
        if (!applies(field, json) || (isPart(*field.type) && field.type->kind != Kind::Object)) {
            continue;
        }
        if (field.type->kind != Kind::Object) {
            // Who an asset is does not change, as everything names it so.
            const bool fixed = place.empty() && (field.key == "guid" || field.key == "source") &&
                               root_->fields.front().key == "guid";
            addProperty(
                sections[own].properties, *field.type,
                {.place = at, .label = labelOf(at), .initial = field.initial, .enabled = !fixed},
                value);
            continue;
        }
        if (hasLists(*field.type)) {
            continue; // It has a row.
        }
        const bool there = value || field.initial == "{}";
        sections.push_back(
            {.id = "section" + at, .title = labelOf(at), .removable = value.has_value()});
        if (there) {
            addFields(sections, *field.type, value.value_or("{}"), at);
        } else {
            addProperty(sections.back().properties, *field.type,
                        {.place = at, .label = say(language_, "In use", "启用")}, value);
        }
    }
}

std::vector<PropertySection> DocumentView::sections(std::string_view place) const {
    std::vector<PropertySection> out{{.id = "section"}};
    const DocType* type = typeAt(*root_, place);
    if (type == nullptr) {
        return out;
    }
    const std::string at(place);
    const auto json = jsonAt(*text_, place);
    if (type->kind == Kind::Object) {
        if (json) {
            addFields(out, *type, *json, at);
        } else {
            addProperty(out.front().properties, *type,
                        {.place = at, .label = say(language_, "In use", "启用")}, json);
        }
        return out;
    }
    if (!isPart(*type) || isPart(*type->element)) {
        return out;
    }
    const std::string list = json.value_or("[]");
    for (const std::string& name : namesIn(list)) {
        addProperty(out.front().properties, *type->element,
                    {.place = json_place::within(place, name), .label = name, .element = true},
                    jsonAt(list, json_place::within("", name)));
    }
    return out;
}

// NOLINTNEXTLINE(misc-no-recursion): the depth of the types
std::string DocumentView::freshValue(const DocType& type) const {
    switch (type.kind) {
    case Kind::Toggle:
        return "true";
    case Kind::Number:
        return numberText(std::clamp(1.0, type.least, type.most));
    case Kind::Text:
    case Kind::Asset:
        return "\"\"";
    case Kind::Choice:
        return toJsonString(type.options.front());
    case Kind::Name: {
        const auto names = namesFor(type.names, *text_);
        return toJsonString(names.empty() ? "" : names.front());
    }
    case Kind::Color:
        return listText(std::vector<double>(type.count, 1.0));
    case Kind::HexColor:
        return "\"#FFFFFF\"";
    case Kind::Vector:
        return listText(std::vector<double>(type.count, std::clamp(0.0, type.least, type.most)));
    case Kind::Rotation:
        return "[0, 0, 0, 1]";
    case Kind::Object: {
        std::string out = "{";
        for (const DocField& field : type.fields) {
            if (field.initial.empty() && !isPart(*field.type)) {
                out += out.size() == 1 ? "" : ", ";
                out += toJsonString(field.key) + ": " + freshValue(*field.type);
            }
        }
        return out + "}";
    }
    case Kind::List:
        return "[]";
    case Kind::Map:
        return "{}";
    }
    std::unreachable();
}

Result<std::string> DocumentView::written(const DocType& type, const std::string& before,
                                          const widgets::PropertyValue& value,
                                          std::size_t part) const {
    if (const auto* text = std::get_if<std::string>(&value)) {
        return toJsonString(*text);
    }
    if (const auto* on = std::get_if<bool>(&value)) {
        return std::string(*on ? "true" : "false");
    }
    if (const auto* option = std::get_if<widgets::Option>(&value)) {
        const std::string now = fromJsonString(before).value_or("");
        return toJsonString(optionsOf(type, now).at(option->selected));
    }
    if (const auto* color = std::get_if<widgets::Color>(&value)) {
        return colorText(type, *color, opacityIn(type, before));
    }
    const auto* numbers = std::get_if<Numbers>(&value);
    if (numbers == nullptr) {
        return makeError(ErrorCode::InvalidArgument, "a reference is chosen from a list");
    }
    if (type.kind == Kind::Rotation) {
        const auto& turned = numbers->values;
        const Quat q = fromDegrees({turned.at(0), turned.at(1), turned.at(2)});
        const auto digits = [](float at) {
            return std::round(static_cast<double>(at) * 1e6) / 1e6;
        };
        return listText(std::array{digits(q.x), digits(q.y), digits(q.z), digits(q.w)});
    }
    const std::string changed = numberText(numbers->values.at(part) / factorOf(type));
    return type.kind == Kind::Number ? changed
                                     : withValue(before, json_place::within("", part), changed);
}

Result<std::string> DocumentView::edited(const widgets::PropertyEdit& change) const {
    constexpr std::string_view kSection = "section";
    const std::string_view id = change.id;
    if (!change.value) { // The end of a member; that of a section has the id of its place.
        return without(*text_, id.starts_with(kSection) ? id.substr(kSection.size()) : id);
    }
    const bool opacity = id.ends_with(kOpacity) && typeAt(*root_, id) == nullptr;
    const std::string_view place = opacity ? id.substr(0, id.size() - kOpacity.size()) : id;
    const DocType* type = typeAt(*root_, place);
    if (type == nullptr) {
        return makeError(ErrorCode::NotFound, "the document has no " + change.id);
    }
    const DocField* field = fieldAt(*root_, place);
    const auto json = jsonAt(*text_, place);
    const bool unset = field == nullptr || field->initial.empty() || field->initial == "null";
    const std::string before =
        json.value_or(unset ? freshValue(*type) : std::string(field->initial));
    if (!json && type->kind != Kind::Toggle && std::holds_alternative<bool>(*change.value)) {
        return withValue(*text_, place, before);
    }
    const auto after =
        opacity ? Result<std::string>(colorText(*type, colorIn(*type, before),
                                                std::get<Numbers>(*change.value).values.front()))
                : written(*type, before, *change.value, change.part);
    return after.and_then([&](const std::string& value) { return withValue(*text_, place, value); })
        .transform([&](std::string text) {
            return type->kind == Kind::Choice
                       ? withoutUseless(*root_, std::move(text), json_place::parentOf(place))
                       : text;
        });
}

std::vector<widgets::MenuItem> DocumentView::choices(std::string_view place) const {
    std::vector<widgets::MenuItem> out;
    const DocType* type = typeAt(*root_, place);
    if (type == nullptr) {
        return out;
    }
    const DocField* field = fieldAt(*root_, place);
    if (field != nullptr && !field->initial.empty()) {
        out.push_back({.id = "none", .title = say(language_, "None", "无")});
    }
    for (const SourceAsset& source : sources_) {
        const bool fits =
            std::ranges::any_of(type->assets | std::views::split(' '), [&](const auto& kind) {
                return std::string_view(kind) == source.kind;
            });
        if (fits && !source.guid.isNull()) {
            out.push_back({.id = toString(source.guid),
                           .title = source.relativePath,
                           .icon = iconOfKind(source.kind)});
        }
    }
    return out;
}

Result<std::string> DocumentView::chosen(std::string_view place, std::string_view choice) const {
    return choice == "none" ? without(*text_, place)
                            : withValue(*text_, place, toJsonString(choice));
}

} // namespace kagami::editor
