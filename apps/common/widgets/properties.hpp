// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "color.hpp"
#include "fields.hpp"
#include "menu.hpp"

#include <kagami/render_2d/ui.hpp>

#include <cstddef>
#include <cstdint>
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
    bool adaptive = false;
    std::string unit; ///< Of a single number; else it belongs into the label.
    VectorField::Labels labels = VectorField::Labels::Axes; ///< Of more than one.
    friend bool operator==(const Numbers&, const Numbers&) = default;
};
struct Option {
    std::vector<std::string> options;
    std::size_t selected = 0;
    friend bool operator==(const Option&, const Option&) = default;
};
/// The name of something else. A click asks the owner to let the user choose another one.
struct Reference {
    std::string name;
    render_2d::UiIcon icon;
    friend bool operator==(const Reference& a, const Reference& b) { return a.name == b.name; }
};
using PropertyValue = std::variant<bool, Numbers, Option, Color, std::string, Reference>;

struct Property {
    std::string id; ///< Unique in the grid, among the sections too.
    std::string label;
    PropertyValue value;
    bool changed = false; ///< Differs from its default, and shows a button that brings it back.
    bool enabled = true;
    /// It stands for several objects that differ here. Bit i is that of number i, bit 0 that of any
    /// other value. `value` is that of one of them.
    std::uint32_t mixed = 0;
};
struct PropertySection {
    std::string id;
    std::string title; ///< Empty: no header, always open.
    std::vector<Property> properties;
    bool removable = false; ///< Shows a button for it.
};
struct PropertyEdit {
    std::string id;
    /// None: a property goes back to its default, and a section goes away. A Reference is the one
    /// that the user wants to replace.
    std::optional<PropertyValue> value;
    std::size_t part = 0; ///< The one of the Numbers that changed.
    /// The way that a drag took it. None for a number that was typed.
    std::optional<double> moved;
};

/// Whether it is one of a drag, or of typing a color, which belong together in a history.
[[nodiscard]] bool isStep(const render_2d::UiEvent& event, const PropertyEdit& edit);
/// Whether an event that is no edit ends such steps. A hint that closes meanwhile does not.
[[nodiscard]] bool endsSteps(const render_2d::UiEvent& event);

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
    /// Gives the focus to a text property and selects its text, after a layout(). False without
    /// one.
    bool edit(std::string_view id);
    /// Scrolls a section to the top, after a layout() with `scale`; that needs another one.
    void reveal(std::string_view section, float scale);
    /// Of all sections, in pixels, after a layout().
    [[nodiscard]] float height() const;

private:
    struct Toggle {
        render_2d::UiNodeId node;
        render_2d::UiNodeId mixed; ///< Says so, as a toggle has only two places.
    };
    struct Text {
        render_2d::UiNodeId node;
    };
    struct Link {
        render_2d::UiNodeId node;
        render_2d::UiNodeId icon;
        render_2d::UiNodeId name;
    };
    using Editor = std::variant<Toggle, VectorField, Select, ColorField, Text, Link>;
    struct Line {
        std::string id;
        PropertyValue value; ///< Shown.
        std::uint32_t mixed = 0;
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
    void showValue(Line& line, const PropertyValue& value, std::uint32_t mixed);
    [[nodiscard]] std::optional<PropertyEdit> handleLine(Line& line,
                                                         const render_2d::UiEvent& event);
    /// Closes the section, or opens it.
    void fold(const Section& section);
    /// After an event of its editor changed the value.
    [[nodiscard]] std::optional<PropertyEdit> edited(Line& line, const render_2d::UiEvent& event);

    render_2d::UiTree* tree_;
    std::string id_;
    render_2d::UiNodeId list_;
    std::vector<Section> sections_;
    std::unordered_set<std::string> closed_; ///< Sections, also of what is not selected now.
};

} // namespace kagami::widgets
