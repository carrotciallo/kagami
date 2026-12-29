// SPDX-License-Identifier: Apache-2.0
#pragma once

// JSON as text that keeps its bytes: an edit changes the pieces that it concerns and leaves the
// spaces, the order and the numbers of everything else as somebody wrote them (RFC 0006 §3.3).

#include <kagami/core/error.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::editor {

/// A member of an object or an element of an array.
struct JsonItem {
    std::string before; ///< Spaces.
    std::string key;    ///< Without its quotes; empty in an array.
    std::string colon;  ///< With the spaces around it; empty in an array.
    std::string value;
    std::string after; ///< Spaces before the comma.

    [[nodiscard]] bool operator==(const JsonItem&) const = default;
};

/// An object or an array.
struct JsonList {
    char open = '{';
    std::vector<JsonItem> items;
    std::string end; ///< Spaces before the bracket that closes it.

    /// The last member with that name, which is the one that a reader takes.
    [[nodiscard]] JsonItem* find(std::string_view key);
    [[nodiscard]] const JsonItem* find(std::string_view key) const;
    /// Sets the value of a member; a new one goes to the end, spaced like those before it.
    void set(std::string_view key, std::string value);
    void erase(std::string_view key);
};

/// `text` is an object or an array of valid JSON without spaces around it.
[[nodiscard]] JsonList split(std::string_view text);
/// The text that split() took apart.
[[nodiscard]] std::string join(const JsonList& list);

/// `text`, valid JSON without spaces, in one line with a space after commas and colons.
[[nodiscard]] std::string spaced(std::string_view text);
/// `members` in one line, or one below the other when the line would pass 100 columns. `indent` are
/// the spaces of the line that it starts in, of which `used` columns are taken.
[[nodiscard]] std::string laidOut(JsonList members, std::string_view indent, std::size_t used);

/// `text` as a JSON string, with its quotes.
[[nodiscard]] std::string toJsonString(std::string_view text);
/// The text of a JSON string, or none if `json` is something else.
[[nodiscard]] std::optional<std::string> fromJsonString(std::string_view json);

/// The bytes of a file.
[[nodiscard]] Result<std::string> readText(const std::filesystem::path& path);

/// The spaces of the last line in `before`, or none if it has no line break.
[[nodiscard]] std::optional<std::string> indentOf(std::string_view before);

} // namespace kagami::editor
