// SPDX-License-Identifier: Apache-2.0
#include "json_text.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/json.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <cstddef>
#include <ranges>
#include <utility>

namespace kagami::editor {
namespace {

constexpr std::string_view kSpaces = " \t\r\n";
constexpr std::size_t kColumns = 100;

/// Walks over valid JSON.
class Scanner {
public:
    explicit Scanner(std::string_view text) : text_(text) {}

    [[nodiscard]] char next() const {
        KAGAMI_ASSERT(at_ < text_.size(), "the JSON text ends early");
        return text_[at_];
    }
    void skip() { ++at_; }
    std::string_view spaces() {
        const std::size_t end = std::min(text_.find_first_not_of(kSpaces, at_), text_.size());
        return take(end);
    }
    /// With its quotes.
    std::string_view string() {
        std::size_t end = at_ + 1;
        while (text_.at(end) != '"') {
            end += text_[end] == '\\' ? 2U : 1U;
        }
        return take(end + 1);
    }
    std::string_view value() {
        if (next() == '"') {
            return string();
        }
        if (next() != '{' && next() != '[') {
            return take(std::min(text_.find_first_of(" \t\r\n,]}", at_), text_.size()));
        }
        const std::size_t start = at_;
        skip();
        for (std::size_t depth = 1; depth != 0;) {
            const char c = next();
            if (c == '"') {
                string();
                continue;
            }
            depth += c == '{' || c == '[' ? 1U : 0U;
            depth -= c == '}' || c == ']' ? 1U : 0U;
            skip();
        }
        return text_.substr(start, at_ - start);
    }

private:
    std::string_view take(std::size_t end) {
        const std::string_view piece = text_.substr(at_, end - at_);
        at_ = end;
        return piece;
    }

    std::string_view text_;
    std::size_t at_ = 0;
};

} // namespace

const JsonItem* JsonList::find(std::string_view key) const {
    const auto reversed = items | std::views::reverse;
    const auto found = std::ranges::find(reversed, key, &JsonItem::key);
    return found == reversed.end() ? nullptr : &*found;
}

JsonItem* JsonList::find(std::string_view key) {
    const auto reversed = items | std::views::reverse;
    const auto found = std::ranges::find(reversed, key, &JsonItem::key);
    return found == reversed.end() ? nullptr : &*found;
}

void JsonList::set(std::string_view key, std::string value) {
    if (JsonItem* present = find(key); present != nullptr) {
        present->value = std::move(value);
        return;
    }
    JsonItem item{.key = std::string(key), .colon = ": ", .value = std::move(value)};
    if (!items.empty()) {
        // The first one of a line has no space before it.
        item.before = items.back().before.empty() ? " " : items.back().before;
        item.colon = items.back().colon;
    }
    items.push_back(std::move(item));
}

void JsonList::erase(std::string_view key) {
    std::erase_if(items, [key](const JsonItem& item) { return item.key == key; });
}

JsonList split(std::string_view text) {
    Scanner in(text);
    JsonList list{.open = in.next()};
    KAGAMI_ASSERT(list.open == '{' || list.open == '[', "only objects and arrays have items");
    in.skip();
    for (;;) {
        std::string before(in.spaces());
        if (in.next() == '}' || in.next() == ']') { // Only of an empty list.
            list.end = std::move(before);
            return list;
        }
        JsonItem& item = list.items.emplace_back(JsonItem{.before = std::move(before)});
        if (list.open == '{') {
            const std::string_view key = in.string();
            item.key = key.substr(1, key.size() - 2);
            item.colon = in.spaces();
            in.skip();
            item.colon += ':';
            item.colon += in.spaces();
        }
        item.value = in.value();
        item.after = in.spaces();
        if (in.next() != ',') {
            list.end = std::exchange(item.after, {});
            return list;
        }
        in.skip();
    }
}

std::string join(const JsonList& list) {
    std::string text(1, list.open);
    for (const JsonItem& item : list.items) {
        text += &item == list.items.data() ? "" : ",";
        text += item.before;
        if (list.open == '{') {
            text += '"' + item.key + '"' + item.colon;
        }
        text += item.value + item.after;
    }
    return text + list.end + (list.open == '{' ? '}' : ']');
}

std::string spaced(std::string_view text) {
    std::string out;
    bool quoted = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        out += c;
        if (quoted && c == '\\') {
            out += text[++i];
        } else if (c == '"') {
            quoted = !quoted;
        } else if (!quoted && (c == ',' || c == ':')) {
            out += ' ';
        }
    }
    return out;
}

std::string laidOut(JsonList members, std::string_view indent, std::size_t used) {
    for (JsonItem& item : members.items) {
        item.before = &item == members.items.data() ? "" : " ";
        item.after.clear();
    }
    members.end.clear();
    std::string line = join(members);
    if (indent.size() + used + line.size() <= kColumns) {
        return line;
    }
    for (JsonItem& item : members.items) {
        item.before = '\n' + std::string(indent) + "  ";
    }
    members.end = '\n' + std::string(indent);
    return join(members);
}

std::string toJsonString(std::string_view text) {
    const json::MutDoc doc(yyjson_mut_doc_new(nullptr));
    yyjson_mut_doc_set_root(doc.get(), yyjson_mut_strncpy(doc.get(), text.data(), text.size()));
    return json::write(doc.get(), YYJSON_WRITE_NOFLAG);
}

std::optional<std::string> fromJsonString(std::string_view json) {
    const auto doc = json::read(json);
    const yyjson_val* root = doc ? yyjson_doc_get_root(doc->get()) : nullptr;
    return yyjson_is_str(root)
               ? std::optional(std::string(yyjson_get_str(root), yyjson_get_len(root)))
               : std::nullopt;
}

std::optional<std::string> indentOf(std::string_view before) {
    const std::size_t line = before.rfind('\n');
    if (line == std::string_view::npos) {
        return std::nullopt;
    }
    return std::string(before.substr(line + 1));
}

Result<std::string> readText(const std::filesystem::path& path) {
    return platform::readFile(path).transform([](const std::vector<std::byte>& bytes) {
        std::string text(bytes.size(), '\0');
        std::ranges::transform(bytes, text.begin(),
                               [](std::byte b) { return std::to_integer<char>(b); });
        return text;
    });
}

} // namespace kagami::editor
