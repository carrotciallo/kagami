// SPDX-License-Identifier: Apache-2.0
#include "json_document.hpp"

#include "json_text.hpp"
#include "parse_number.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/json.hpp>

#include <algorithm>
#include <format>
#include <iterator>
#include <utility>

namespace kagami::editor {
namespace json_place {
namespace {

[[nodiscard]] std::string replaced(std::string text, std::string_view from, std::string_view to) {
    for (std::size_t at = text.find(from); at != std::string::npos;
         at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
    return text;
}

} // namespace

std::string within(std::string_view parent, std::string_view name) {
    return std::format("{}/{}", parent,
                       replaced(replaced(std::string(name), "~", "~0"), "/", "~1"));
}

std::string within(std::string_view parent, std::size_t index) {
    return std::format("{}/{}", parent, index);
}

std::string_view parentOf(std::string_view place) {
    return place.substr(0, std::min(place.rfind('/'), place.size()));
}

std::string nameOf(std::string_view place) {
    const std::string name(place.substr(std::min(place.rfind('/') + 1, place.size())));
    return replaced(replaced(name, "~1", "/"), "~0", "~");
}

} // namespace json_place

namespace {

[[nodiscard]] bool isObject(std::string_view json) {
    return json.starts_with('{');
}

[[nodiscard]] bool hasItems(std::string_view json) {
    return isObject(json) || json.starts_with('[');
}

[[nodiscard]] std::unexpected<Error> nothingAt(std::string_view place) {
    return makeError(ErrorCode::NotFound, std::format("the document has nothing at '{}'", place));
}

/// The first name of a place, as it stands there, and the rest.
struct Step {
    std::string_view first;
    std::string_view rest;
};
[[nodiscard]] Step stepOf(std::string_view place) {
    const std::size_t end = std::min(place.find('/', 1), place.size());
    return {.first = place.substr(0, end), .rest = place.substr(end)};
}

/// Of the item that a step leads to, or the number of the items.
[[nodiscard]] std::size_t indexOf(const JsonList& list, std::string_view step) {
    const std::string name = json_place::nameOf(step);
    if (list.open == '[') {
        const auto index = app::parseNumber<std::size_t>(name);
        return std::min(index.value_or(list.items.size()), list.items.size());
    }
    const std::string key = toJsonString(name);
    const auto same = [&](const JsonItem& item) {
        return item.key == std::string_view(key).substr(1, key.size() - 2);
    };
    return static_cast<std::size_t>(std::ranges::find_if(list.items, same) - list.items.begin());
}

/// Spaced like the items beside it.
void addItem(JsonList& list, std::size_t index, JsonItem item) {
    if (list.items.empty()) {
        list.end.clear();
    } else if (index == 0) {
        // The first one takes the place of the one that it pushes on.
        item.before = list.items.front().before;
        const bool lines = item.before.contains('\n');
        if (!lines) {
            list.items.front().before = " ";
        }
    } else {
        const std::string& beside = list.items[std::min(index, list.items.size() - 1)].before;
        item.before = beside.empty() ? " " : beside;
    }
    list.items.insert(list.items.begin() + static_cast<std::ptrdiff_t>(index), std::move(item));
}

void removeItem(JsonList& list, std::size_t index) {
    std::string before = std::move(list.items[index].before);
    list.items.erase(list.items.begin() + static_cast<std::ptrdiff_t>(index));
    if (list.items.empty()) {
        list.end.clear();
    } else if (index == 0) {
        list.items.front().before = std::move(before);
    }
}

using Change = std::function<Result<std::string>(std::string_view)>;

/// Changes the value at `place` within `json`. `make`: objects on the way that are not there.
// NOLINTNEXTLINE(misc-no-recursion): once for each part of the place
[[nodiscard]] Result<std::string> changed(std::string_view json, std::string_view place, bool make,
                                          const Change& change) {
    if (place.empty()) {
        return change(json);
    }
    if (!hasItems(json)) {
        return nothingAt(place);
    }
    JsonList list = split(json);
    const Step step = stepOf(place);
    const std::size_t index = indexOf(list, step.first);
    if (index == list.items.size()) {
        if (!make || list.open != '{') {
            return nothingAt(place);
        }
        const auto value = changed("{}", step.rest, make, change);
        if (!value) {
            return value;
        }
        const std::string key = toJsonString(json_place::nameOf(step.first));
        const std::string colon = list.items.empty() ? ": " : list.items.back().colon;
        addItem(list, index,
                {.key = key.substr(1, key.size() - 2), .colon = colon, .value = *value});
        return join(list);
    }
    return changed(list.items[index].value, step.rest, make, change)
        .transform([&](std::string value) {
            list.items[index].value = std::move(value);
            return join(list);
        });
}

/// The same for a text with spaces around it.
[[nodiscard]] Result<std::string> changedText(const std::string& text, std::string_view place,
                                              bool make, const Change& change) {
    constexpr std::string_view kSpaces = " \t\r\n";
    const std::size_t begin = std::min(text.find_first_not_of(kSpaces), text.size());
    const std::size_t end = text.find_last_not_of(kSpaces) + 1;
    return changed(std::string_view(text).substr(begin, end - begin), place, make, change)
        .transform([&](const std::string& value) {
            return text.substr(0, begin) + value + text.substr(end);
        });
}

/// The same for the items of an object or a list.
[[nodiscard]] Result<std::string>
changedList(const std::string& text, std::string_view place, bool make,
            const std::function<Result<void>(JsonList&)>& change) {
    return changedText(text, place, make, [&](std::string_view json) -> Result<std::string> {
        if (!hasItems(json)) {
            return nothingAt(place);
        }
        JsonList list = split(json);
        return change(list).transform([&] { return join(list); });
    });
}

} // namespace

// NOLINTNEXTLINE(misc-no-recursion): once for each part of the place
std::optional<std::string> jsonAt(std::string_view text, std::string_view place) {
    if (place.empty()) {
        return std::string(text);
    }
    if (!hasItems(text)) {
        return std::nullopt;
    }
    const JsonList list = split(text);
    const Step step = stepOf(place);
    const std::size_t index = indexOf(list, step.first);
    return index == list.items.size() ? std::nullopt : jsonAt(list.items[index].value, step.rest);
}

std::vector<std::string> namesIn(std::string_view json) {
    std::vector<std::string> names;
    if (!hasItems(json)) {
        return names;
    }
    const JsonList list = split(json);
    names.reserve(list.items.size());
    for (const JsonItem& item : list.items) {
        names.push_back(list.open == '[' ? std::to_string(names.size())
                                         : fromJsonString('"' + item.key + '"').value_or(item.key));
    }
    return names;
}

Result<std::string> withValue(const std::string& text, std::string_view place,
                              const std::string& value) {
    return changedText(text, place, true,
                       [&](std::string_view) { return Result<std::string>(value); });
}

Result<std::string> without(const std::string& text, std::string_view place) {
    return changedList(text, json_place::parentOf(place), false,
                       [&](JsonList& list) -> Result<void> {
                           const std::size_t index =
                               indexOf(list, place.substr(json_place::parentOf(place).size()));
                           if (index == list.items.size()) {
                               return nothingAt(place);
                           }
                           removeItem(list, index);
                           return {};
                       });
}

Result<std::string> withElement(const std::string& text, std::string_view list, std::size_t index,
                                const std::string& value) {
    return changedText(text, list, true, [&](std::string_view json) -> Result<std::string> {
        // What was made on the way is an object.
        JsonList items = split(json == "{}" ? "[]" : json);
        if (items.open != '[') {
            return nothingAt(list);
        }
        addItem(items, std::min(index, items.items.size()), {.value = value});
        return join(items);
    });
}

Result<std::string> withMoved(const std::string& text, std::string_view list, std::size_t from,
                              std::size_t to) {
    return changedList(text, list, false, [&](JsonList& items) -> Result<void> {
        if (from >= items.items.size() || to >= items.items.size()) {
            return nothingAt(json_place::within(list, std::max(from, to)));
        }
        // The values change places, and the spaces stay.
        const auto value = [&](std::size_t index) -> std::string& {
            return items.items[index].value;
        };
        for (std::size_t at = from; at < to; ++at) {
            std::swap(value(at), value(at + 1));
        }
        for (std::size_t at = from; at > to; --at) {
            std::swap(value(at), value(at - 1));
        }
        return {};
    });
}

Result<std::string> withName(const std::string& text, std::string_view place,
                             std::string_view name) {
    const std::string_view parent = json_place::parentOf(place);
    return changedList(text, parent, false, [&](JsonList& list) -> Result<void> {
        const std::size_t index = indexOf(list, place.substr(parent.size()));
        if (index == list.items.size() || list.open != '{') {
            return nothingAt(place);
        }
        if (indexOf(list, json_place::within("", name)) != list.items.size()) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("there is a '{}' already", name));
        }
        const std::string key = toJsonString(name);
        list.items[index].key = key.substr(1, key.size() - 2);
        return {};
    });
}

JsonDocument::JsonDocument(std::string text, Check check) : check_(std::move(check)), saved_(text) {
    states_.push_back({.text = std::move(text), .made = {}});
    examine();
}

Result<JsonDocument> JsonDocument::open(std::string text, Check check) {
    const auto doc = json::read(text);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    if (!yyjson_is_obj(yyjson_doc_get_root(doc->get()))) {
        return makeError(ErrorCode::InvalidArgument, "the document is not a JSON object");
    }
    return JsonDocument(std::move(text), std::move(check));
}

void JsonDocument::examine() {
    const auto checked = check_(text());
    problem_ = checked ? std::string{} : checked.error().message;
}

void JsonDocument::change(const EditInfo& info, std::string text) {
    if (text == this->text()) {
        return;
    }
    KAGAMI_ASSERT(json::read(text).has_value(), "an edit has broken the JSON of a document");
    states_.erase(states_.begin() + static_cast<std::ptrdiff_t>(at_) + 1, states_.end());
    if (at_ != 0 && info.group != 0 && states_[at_].made.group == info.group) {
        states_[at_].text = std::move(text);
    } else {
        states_.push_back({.text = std::move(text), .made = info});
        ++at_;
    }
    examine();
}

void JsonDocument::undo() {
    if (canUndo()) {
        --at_;
        examine();
    }
}

void JsonDocument::redo() {
    if (canRedo()) {
        ++at_;
        examine();
    }
}

} // namespace kagami::editor
