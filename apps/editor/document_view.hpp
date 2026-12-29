// SPDX-License-Identifier: Apache-2.0
#pragma once

// A JSON document as the rows and the properties of the document panel, and what a change of a
// property makes of its text. Ids of properties are places in the document.

#include "asset_browser.hpp"
#include "doc_schema.hpp"
#include "labels.hpp"
#include "menu.hpp"
#include "properties.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::editor {

struct DocumentRow {
    std::string place;
    std::string title;
    std::uint8_t level = 0;
};

/// Looks at one state of a document.
class DocumentView {
public:
    /// All of them outlive the view. `sources` are what assets can be.
    DocumentView(const DocType& root, const std::string& text, std::span<const SourceAsset> sources,
                 Language language)
        : root_(&root), text_(&text), sources_(sources), language_(language) {}

    /// The objects and lists that have parts of their own, each before those within it.
    [[nodiscard]] std::vector<DocumentRow> rows(std::string title) const;
    /// What a row holds besides the rows within it.
    [[nodiscard]] std::vector<widgets::PropertySection> sections(std::string_view place) const;
    /// The whole text after a change. Not for a Reference that was clicked.
    [[nodiscard]] Result<std::string> edited(const widgets::PropertyEdit& change) const;
    /// For the undo of a change of this place.
    [[nodiscard]] std::string labelOf(std::string_view place) const;

    /// What a Reference can name; "none" is one of them if it need not name any.
    [[nodiscard]] std::vector<widgets::MenuItem> choices(std::string_view place) const;
    [[nodiscard]] Result<std::string> chosen(std::string_view place, std::string_view choice) const;

    /// Of the asset with this GUID; the GUID itself if there is none.
    [[nodiscard]] std::string assetName(std::string_view guid) const;

private:
    void addObject(std::vector<DocumentRow>& rows, const DocType& type, std::string_view json,
                   const std::string& place, std::uint8_t level) const;
    void addElements(std::vector<DocumentRow>& rows, const DocType& list, std::string_view json,
                     const std::string& place, std::uint8_t level) const;
    [[nodiscard]] std::string titleOf(const DocType& type, std::string_view json,
                                      std::string_view name) const;
    /// Fills the last one with the fields of an object, and adds one for each object within it.
    void addFields(std::vector<widgets::PropertySection>& sections, const DocType& type,
                   std::string_view json, const std::string& place) const;
    struct Named {
        std::string place;
        std::string label;
        /// As in DocField.
        std::string_view initial;
        bool element = false; ///< Of a list or map, which can lose it.
        bool enabled = true;
    };
    /// Without `json` it is not there.
    void addProperty(std::vector<widgets::Property>& out, const DocType& type, const Named& named,
                     const std::optional<std::string>& json) const;
    [[nodiscard]] widgets::PropertyValue valueOf(const DocType& type, std::string_view json) const;
    /// JSON of a property that the user has set. `before` is what was there.
    [[nodiscard]] Result<std::string> written(const DocType& type, const std::string& before,
                                              const widgets::PropertyValue& value,
                                              std::size_t part) const;
    /// The names that a Name can have, with the one that it has.
    [[nodiscard]] std::vector<std::string> optionsOf(const DocType& type,
                                                     const std::string& now) const;
    /// JSON for a member that the user switches on.
    [[nodiscard]] std::string freshValue(const DocType& type) const;

    const DocType* root_;
    const std::string* text_;
    std::span<const SourceAsset> sources_;
    Language language_;
};

/// The property for the opacity of a color with one is this below the place of the color.
inline constexpr std::string_view kOpacity = "/opacity";

} // namespace kagami::editor
