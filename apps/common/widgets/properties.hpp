// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "color.hpp"
#include "fields.hpp"
#include "menu.hpp"

#include <kagami/render_2d/ui.hpp>

#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <variant>
#include <vector>

namespace kagami::widgets {

/// One to four numbers in one row.
struct Numbers {
    std::vector<double> values;
    double step = 0.01; ///< As those of NumberField::Desc.
    int decimals = 3;
    double least = std::numeric_limits<double>::lowest();
    double most = std::numeric_limits<double>::max();
    bool relative = false;
    bool axes = true; ///< More than one are along X, Y, Z and W, and say so.
    friend bool operator==(const Numbers&, const Numbers&) = default;
};
struct Option {
    std::vector<std::string> options;
    std::size_t selected = 0;
    friend bool operator==(const Option&, const Option&) = default;
};
using PropertyValue = std::variant<bool, Numbers, Option, Color, std::string>;

struct Property {
    std::string id; ///< Unique in the grid, among the sections too.
    std::string label;
    PropertyValue value;
    bool changed = false; ///< Differs from its default, and shows a button that brings it back.
    bool enabled = true;
};
struct PropertySection {
    std::string id;
    std::string title;
    std::vector<Property> properties;
};
struct PropertyEdit {
    std::string id;
    std::optional<PropertyValue> value; ///< None: back to the default.
};

/// Sections of labelled fields, which follow the properties of whatever is selected.
class PropertyGrid {
public:
    /// Fills `parent`, which is a column with a height of its own.
    PropertyGrid(render_2d::UiTree& tree, render_2d::UiNodeId parent, std::string id);

    /// What to show from now on. A property that was there already keeps its nodes, and so its
    /// focus, a drag and the text that is being typed.
    void show(const std::vector<PropertySection>& sections);
    /// What the user changed. The grid shows it already; show() puts back what was refused.
    [[nodiscard]] std::optional<PropertyEdit> handle(const render_2d::UiEvent& event);
    /// Ends typing in a number without a change. False if nobody typed.
    bool cancel();

private:
    /// The node of a toggle or a text field.
    struct Toggle {
        render_2d::UiNodeId node;
    };
    struct Text {
        render_2d::UiNodeId node;
    };
    using Editor = std::variant<Toggle, VectorField, Select, ColorField, Text>;
    struct Line {
        std::string id;
        PropertyValue value; ///< Shown.
        render_2d::UiNodeId node;
        render_2d::UiNodeId label;
        render_2d::UiNodeId revert;
        Editor editor;
    };
    struct Section {
        std::string id;
        render_2d::UiNodeId node;
        render_2d::UiNodeId body;
        std::vector<Line> lines;
    };
    [[nodiscard]] std::string nodeId(std::string_view id) const;
    [[nodiscard]] Section addSection(const std::string& id);
    void fillSection(Section& section, const PropertySection& from);
    [[nodiscard]] Line addLine(render_2d::UiNodeId body, const Property& property);
    [[nodiscard]] Editor addEditor(render_2d::UiNodeId parent, const std::string& id,
                                   const PropertyValue& value);
    void removeLine(Line& line);
    void showValue(Line& line, const PropertyValue& value);
    /// The value after an event of its editor changed it.
    [[nodiscard]] std::optional<PropertyValue> edited(Line& line, const render_2d::UiEvent& event);

    render_2d::UiTree* tree_;
    std::string id_;
    render_2d::UiNodeId list_;
    std::vector<Section> sections_;
    std::unordered_set<std::string> closed_; ///< Sections, also of what is not selected now.
};

} // namespace kagami::widgets
