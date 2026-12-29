// SPDX-License-Identifier: Apache-2.0
#include "doc_schema.hpp"

#include "clip_options.hpp"
#include "cook_collision.hpp"
#include "cook_font_set.hpp"
#include "cook_material.hpp"
#include "cook_motion_graph.hpp"
#include "cook_procmesh.hpp"
#include "cook_sound_assets.hpp"
#include "cook_timeline.hpp"
#include "ik_options.hpp"
#include "json_text.hpp"
#include "package.hpp"

#include <kagami/core/json.hpp>
#include <kagami/runtime/ui_document.hpp>

#include <algorithm>
#include <format>
#include <ranges>
#include <utility>

namespace kagami::editor {
namespace {

using Kind = DocType::Kind;

/// Asks a reader of the cooker.
template <typename Parse>
[[nodiscard]] JsonDocument::Check parsedBy(Parse parse) {
    return [parse](const std::string& text) -> Result<void> {
        const auto doc = json::read(text);
        if (!doc) {
            return std::unexpected(doc.error());
        }
        return parse(yyjson_doc_get_root(doc->get())).transform([](const auto&) {});
    };
}

[[nodiscard]] Result<void> checkRecipe(const std::string& text) {
    const auto doc = json::read(text);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    const yyjson_val* root = yyjson_doc_get_root(doc->get());
    return cooker::procMesh(root).and_then([&](const auto&) {
        return cooker::procMaterial(yyjson_obj_get(root, "material")).transform([](const auto&) {});
    });
}

[[nodiscard]] Result<void> checkMeta(const std::string& text) {
    const auto doc = json::read(text);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    const yyjson_val* root = yyjson_doc_get_root(doc->get());
    const auto collision = [&] -> Result<void> {
        const yyjson_val* recipe = yyjson_obj_get(root, "collision");
        return recipe == nullptr ? Result<void>{}
                                 : cooker::parseCollision(recipe).transform([](const auto&) {});
    };
    return collision()
        .and_then([&] {
            return cooker::parseClipOptions(yyjson_obj_get(root, "clips"))
                .transform([](const auto&) {});
        })
        .and_then([&] {
            return cooker::parseIkOptions(yyjson_obj_get(root, "ik")).transform([](const auto&) {});
        });
}

[[nodiscard]] const DocField* findField(const DocType& type, std::string_view key) {
    const auto found = std::ranges::find(type.fields, key, &DocField::key);
    return found == type.fields.end() ? nullptr : &*found;
}

/// The ids of a node of a user interface and of all below it.
// NOLINTNEXTLINE(misc-no-recursion): the depth of the document
void addNodes(std::vector<std::string>& out, std::string_view node) {
    if (auto id = fromJsonString(jsonAt(node, "/id").value_or("0"))) {
        out.push_back(std::move(*id));
    }
    const std::string children = jsonAt(node, "/children").value_or("[]");
    for (const std::string& index : namesIn(children)) {
        addNodes(out, jsonAt(children, json_place::within("", index)).value_or("{}"));
    }
}

/// The texts at `key` of all elements of the list at `place`; without a key, the elements.
[[nodiscard]] std::vector<std::string> textsIn(std::string_view text, std::string_view place,
                                               std::string_view key) {
    std::vector<std::string> out;
    const std::string list = jsonAt(text, place).value_or("[]");
    for (const std::string& index : namesIn(list)) {
        const std::string at = json_place::within("", index) + std::string(key);
        if (auto name = fromJsonString(jsonAt(list, at).value_or("0"))) {
            out.push_back(std::move(*name));
        }
    }
    return out;
}

} // namespace

JsonDocument::Check documentCheck(std::string_view kind) {
    if (kind == "material") {
        return parsedBy(cooker::parseMaterialAsset);
    }
    if (kind == "procmesh") {
        return checkRecipe;
    }
    if (kind == "physics_material") {
        return parsedBy(cooker::parsePhysicsMaterial);
    }
    if (kind == "sound_cue") {
        return parsedBy(cooker::parseCue);
    }
    if (kind == "music") {
        return parsedBy(cooker::parseMusicPiece);
    }
    if (kind == "sequence") {
        return parsedBy(cooker::parseTimeline);
    }
    if (kind == "animgraph") {
        return parsedBy(cooker::parseMotionGraph);
    }
    if (kind == "fontset") {
        return parsedBy(cooker::parseFontSet);
    }
    if (kind == "ui") {
        return [](const std::string& text) {
            return runtime::parseUiDocument(text).transform([](const auto&) {});
        };
    }
    if (kind == "game") {
        return [](const std::string& text) {
            return exporter::parseGame(text).transform([](const auto&) {});
        };
    }
    return [](const std::string&) { return Result<void>{}; };
}

JsonDocument::Check metaCheck() {
    return checkMeta;
}

const DocType* typeAt(const DocType& root, std::string_view place) {
    const DocType* type = &root;
    while (type != nullptr && !place.empty()) {
        const std::size_t end = std::min(place.find('/', 1), place.size());
        if (type->kind == Kind::Object) {
            const DocField* field = findField(*type, json_place::nameOf(place.substr(0, end)));
            type = field == nullptr ? nullptr : field->type;
        } else {
            type = type->element; // Null for what has no parts.
        }
        place.remove_prefix(end);
    }
    return type;
}

const DocField* fieldAt(const DocType& root, std::string_view place) {
    const DocType* parent = place.empty() ? nullptr : typeAt(root, json_place::parentOf(place));
    return parent == nullptr || parent->kind != Kind::Object
               ? nullptr
               : findField(*parent, json_place::nameOf(place));
}

bool applies(const DocField& field, std::string_view object) {
    if (field.when.empty()) {
        return true;
    }
    const std::size_t equal = field.when.find('=');
    const std::string value =
        fromJsonString(
            jsonAt(object, json_place::within("", field.when.substr(0, equal))).value_or("0"))
            .value_or("");
    return std::ranges::any_of(field.when.substr(equal + 1) | std::views::split(' '),
                               [&](const auto& word) { return std::string_view(word) == value; });
}

std::string withoutUseless(const DocType& root, std::string text, std::string_view place) {
    const DocType* type = typeAt(root, place);
    if (type == nullptr || type->kind != Kind::Object) {
        return text;
    }
    const std::string object = jsonAt(text, place).value_or("{}");
    for (const DocField& field : type->fields) {
        if (!applies(field, object)) {
            text = without(text, json_place::within(place, field.key)).value_or(std::move(text));
        }
    }
    return text;
}

std::vector<std::string> namesFor(DocType::Names names, std::string_view text) {
    switch (names) {
    case DocType::Names::States:
        return textsIn(text, "/states", "/name");
    case DocType::Names::StatesOrAny: {
        std::vector<std::string> out = textsIn(text, "/states", "/name");
        out.insert(out.begin(), "*");
        return out;
    }
    case DocType::Names::Parameters:
        return textsIn(text, "/parameters", "");
    case DocType::Names::Nodes: {
        std::vector<std::string> out;
        addNodes(out, jsonAt(text, "/root").value_or("{}"));
        return out;
    }
    case DocType::Names::Faces:
        return namesIn(jsonAt(text, "/faces").value_or("{}"));
    }
    std::unreachable();
}

std::string freshElement(const DocType& list, std::string_view text, std::string_view place) {
    std::string fresh(list.fresh);
    const std::size_t mark = fresh.find('@');
    if (mark == std::string::npos) {
        return fresh;
    }
    const std::string key = json_place::nameOf(place);
    // "states" and "state"; the names of nodes are unlike in the whole document.
    const std::string word = key == "children" ? "node" : key.substr(0, key.size() - 1);
    for (std::size_t number = 1;; ++number) {
        const std::string name = std::format("{}{}", word, number);
        if (!text.contains('"' + name + '"')) {
            return fresh.replace(mark, 1, name);
        }
    }
}

} // namespace kagami::editor
