// SPDX-License-Identifier: Apache-2.0
#pragma once

// What the JSON sources of the engine can hold, for the editors of documents (RFC 0006 §4 ED5 and
// ED6). The readers of the cooker stay the authority: documentCheck() asks them.

#include "json_document.hpp"

#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::editor {

struct DocField;

struct DocType {
    enum class Kind : std::uint8_t {
        Toggle,
        Number,
        Text,
        Choice,   ///< One of `options`.
        Name,     ///< Of something else in the document; see `names`.
        Color,    ///< `count` linear numbers, the fourth one is the opacity.
        HexColor, ///< "#RRGGBB" or "#RRGGBBAA", sRGB.
        Vector,   ///< A list of `count` numbers.
        Rotation, ///< A quaternion [x, y, z, w].
        Asset,    ///< A GUID; see `assets`.
        Object,   ///< `fields`.
        List,     ///< Of `element`.
        Map       ///< The same, by names that the user gives.
    } kind = Kind::Text;
    double least = std::numeric_limits<double>::lowest();
    double most = std::numeric_limits<double>::max();
    bool whole = false;    ///< The numbers have no fraction.
    std::string_view unit; ///< "rad" shows as degrees.
    std::uint8_t count = 1;
    std::span<const std::string_view> options;
    enum class Names : std::uint8_t {
        States,
        StatesOrAny, ///< "*" too.
        Parameters,
        Nodes, ///< Of a user interface.
        Faces  ///< Of a font set.
    } names = Names::States;
    std::string_view assets; ///< A kind of assetKindOf().
    std::span<const DocField> fields;
    const DocType* element = nullptr;
    std::string_view fresh; ///< JSON of a new element; "@" stands for a name that no other has.
};

struct DocField {
    std::string_view key;
    std::string_view chinese; ///< Empty: labelOf() knows it.
    const DocType* type = nullptr;
    /// JSON of what holds without the member. Empty: the member has to be there, or there is no
    /// such value.
    std::string_view initial;
    /// "shape=rock arch": it counts only beside a member with one of these values.
    std::string_view when;
};

/// Of a kind of assetKindOf() or "game"; null if the editor has none for it.
[[nodiscard]] const DocType* documentType(std::string_view kind);
/// Of the meta beside a source of this kind.
[[nodiscard]] const DocType& metaType(std::string_view kind);
[[nodiscard]] JsonDocument::Check documentCheck(std::string_view kind);
/// Of the meta. Errors that need the source itself come with the next cook.
[[nodiscard]] JsonDocument::Check metaCheck();

/// What is at `place` of a document of type `root`; null if its type knows no such place.
[[nodiscard]] const DocType* typeAt(const DocType& root, std::string_view place);
/// The member of an object that has it; null for elements.
[[nodiscard]] const DocField* fieldAt(const DocType& root, std::string_view place);
/// Whether a field counts in `object`, which is JSON.
[[nodiscard]] bool applies(const DocField& field, std::string_view object);
/// `text` without the members of the object at `place` that do not count any more.
[[nodiscard]] std::string withoutUseless(const DocType& root, std::string text,
                                         std::string_view place);
/// What a Name can be.
[[nodiscard]] std::vector<std::string> namesFor(DocType::Names names, std::string_view text);
/// JSON of a new element for the list or map at `place`.
[[nodiscard]] std::string freshElement(const DocType& list, std::string_view text,
                                       std::string_view place);

} // namespace kagami::editor
